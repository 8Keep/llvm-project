//===- bolt/Rewrite/MachOUnwindRewriter.cpp - MachO unwind information ----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file implements the MachOUnwindRewriter class.
//
//===----------------------------------------------------------------------===//

#include "bolt/Rewrite/MachOUnwindRewriter.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Core/LSDATable.h"
#include "bolt/Core/Linker.h"
#include "bolt/Utils/CommandLineOpts.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/Errc.h"

namespace llvm {
namespace bolt {

MachOUnwindRewriter::MachOUnwindRewriter() = default;
MachOUnwindRewriter::~MachOUnwindRewriter() = default;

namespace {

/// Return true if the code of \p Entry is unwound like the code of \p Previous
/// and nothing depends on where it starts: one entry of the unwind table can
/// describe both, as a linker does it. A range that has an exception table has
/// to start where its entry starts, and a personality routine can get the start
/// of the code that an entry describes from the unwinder.
bool canShareEntry(const CompactUnwindEntry &Previous,
                   const CompactUnwindEntry &Entry) {
  return !Entry.LSDA && !Previous.LSDA && !Entry.Personality &&
         !Previous.Personality && Previous.Encoding == Entry.Encoding;
}

} // anonymous namespace

Error MachOUnwindRewriter::read(BinaryContext &Context, uint64_t Base) {
  BC = &Context;
  ImageBase = Base;

  // The personality routines of Darwin are not known to read a base of the
  // landing pads other than the start of the range of the table. A range
  // with the personality routine of its function and without a table would
  // let an exception pass that the table of the function stops.
  ExceptionTableConstraints Constraints;
  Constraints.LandingPadsInOwnFragment = true;
  Constraints.TableForEveryFragment = true;
  BC->setExceptionTableConstraints(Constraints);

  ErrorOr<BinarySection &> Section =
      BC->getUniqueSectionByName("__TEXT,__unwind_info");
  if (Section) {
    HasUnwindInfoSection = true;
    if (Error E = UnwindInfo.parse(Section->getContents(), ImageBase))
      return createStringError(errc::invalid_argument,
                               "cannot read the unwind table: " +
                                   toString(std::move(E)));
  }
  return Error::success();
}

bool MachOUnwindRewriter::isCxxExceptionTable(uint64_t Address,
                                              uint64_t FunctionSize,
                                              bool &HasLandingPad) const {
  ErrorOr<BinarySection &> Section = BC->getSectionForAddress(Address);
  if (!Section || Section->isVirtual())
    return false;
  DWARFDataExtractor Data(Section->getContents(), /*IsLittleEndian=*/true,
                          /*AddressSize=*/8);
  // The landing pads are read as offsets from the start of the function.
  Expected<LSDATable> Table = LSDATable::parse(
      Data, Address - Section->getAddress(), Section->getAddress(),
      /*FunctionAddress=*/0);
  if (!Table) {
    consumeError(Table.takeError());
    return false;
  }
  if (Error E = Table->checkCallSites()) {
    consumeError(std::move(E));
    return false;
  }

  if (Table->getLPStartEncoding() != dwarf::DW_EH_PE_omit)
    return false;
  if (Table->getCallSiteEncoding() != dwarf::DW_EH_PE_uleb128 &&
      Table->getCallSiteEncoding() != dwarf::DW_EH_PE_udata4)
    return false;
  for (const LSDATable::CallSite &CS : Table->getCallSites()) {
    if (CS.Length > FunctionSize || CS.Start > FunctionSize - CS.Length ||
        CS.LandingPad >= FunctionSize)
      return false;
    HasLandingPad |= CS.LandingPad != 0;
  }
  return true;
}

bool MachOUnwindRewriter::isLSDASupported(
    const BinaryFunction &Function,
    SmallVectorImpl<uint64_t> &CodeOffsets) const {
  const uint64_t LSDAAddress = Function.getLSDAAddress();
  if (!LSDAAddress)
    return true;

  ErrorOr<BinarySection &> Section = BC->getSectionForAddress(LSDAAddress);
  if (!Section || Section->isVirtual())
    return false;
  DWARFDataExtractor Data(Section->getContents(), /*IsLittleEndian=*/true,
                          /*AddressSize=*/8);
  // The landing pads are read as offsets from the start of the function.
  Expected<LSDATable> Table = LSDATable::parse(
      Data, LSDAAddress - Section->getAddress(), Section->getAddress(),
      /*FunctionAddress=*/0);
  if (!Table) {
    consumeError(Table.takeError());
    return false;
  }
  uint64_t MaxTypeIndex = 0;
  if (Error E = Table->checkWellFormed(&MaxTypeIndex)) {
    consumeError(std::move(E));
    return false;
  }

  // Landing pads are relative to the start of the function.
  if (Table->getLPStartEncoding() != dwarf::DW_EH_PE_omit)
    return false;

  // The types: entries of 4 or 8 bytes relative to themselves, which a
  // read-only section of an image that can load at any address needs.
  const uint8_t TTypeEncoding = Table->getTTypeEncoding();
  if (TTypeEncoding != dwarf::DW_EH_PE_omit) {
    if ((TTypeEncoding & 0x70) != dwarf::DW_EH_PE_pcrel)
      return false;
    switch (TTypeEncoding & 0x0f) {
    // The table of the new code is after what it refers to: an offset of 4
    // bytes has to be one that the runtime reads as a signed value.
    case dwarf::DW_EH_PE_sdata4:
    case dwarf::DW_EH_PE_absptr:
    case dwarf::DW_EH_PE_udata8:
    case dwarf::DW_EH_PE_sdata8:
      break;
    default:
      return false;
    }
  }

  const uint8_t CallSiteEncoding = Table->getCallSiteEncoding();
  if (CallSiteEncoding != dwarf::DW_EH_PE_uleb128 &&
      CallSiteEncoding != dwarf::DW_EH_PE_udata2 &&
      CallSiteEncoding != dwarf::DW_EH_PE_udata4 &&
      CallSiteEncoding != dwarf::DW_EH_PE_udata8)
    return false;

  // The call sites: ranges of instructions of the function.
  const uint64_t Size = Function.getSize();
  for (const LSDATable::CallSite &CS : Table->getCallSites()) {
    // The runtime looks for the byte before a return address, while
    // BOLT gives the landing pad of a range to the calls that start in it:
    // the two agree for the ranges of whole instructions.
    if (CS.Start % 4 || CS.Start >= Size || !CS.Length || CS.Length % 4 ||
        CS.Length > Size - CS.Start)
      return false;
    if (CS.LandingPad % 4 || CS.LandingPad >= Size)
      return false;
    CodeOffsets.push_back(CS.Start);
    if (CS.LandingPad)
      CodeOffsets.push_back(CS.LandingPad);
  }

  // An indirect type is a pointer in a section of the image, which is read
  // from the file.
  if (!(TTypeEncoding & dwarf::DW_EH_PE_indirect))
    return true;
  for (uint64_t Index = 1; Index <= MaxTypeIndex; ++Index) {
    const std::optional<uint64_t> Pointer = Table->getTypeEntry(Index);
    if (!Pointer)
      return false;
    if (!*Pointer)
      continue;
    ErrorOr<BinarySection &> Target = BC->getSectionForAddress(*Pointer);
    if (!Target || Target->isVirtual() ||
        *Pointer + 8 > Target->getEndAddress())
      return false;
  }
  return true;
}

uint64_t MachOUnwindRewriter::estimateUnwindInfoSize(
    ArrayRef<std::pair<const BinaryFunction *, UnwindRange>> Ranges,
    function_ref<bool(const BinaryFunction &)> IsEmitted,
    uint64_t NewSegmentAddress) const {
  std::vector<UnwindRange> EmittedRanges;
  uint64_t Address = std::max(NewSegmentAddress, UnwindInfo.getEndAddress());
  const uint64_t StartAddress = Address;
  for (const auto &[Function, Range] : Ranges) {
    if (!IsEmitted(*Function))
      continue;
    const uint64_t Size = Range.EndAddress - Range.Address;
    CompactUnwindEntry Entry = Range.Entry;
    Entry.LSDA = Entry.LSDA ? Address : 0;
    EmittedRanges.push_back({Address, Address + Size, Entry});
    Address += Size;
  }

  Expected<std::string> Table = buildUnwindInfo(std::move(EmittedRanges));
  if (!Table) {
    consumeError(Table.takeError());
    return UINT64_MAX;
  }
  // The sizes of the code can differ from the estimates, which can add a
  // page to the table for every piece of code that a page can describe.
  return Table->size() + 16 * ((Address - StartAddress) >> 24);
}

Expected<std::string>
MachOUnwindRewriter::buildUnwindInfo(std::vector<UnwindRange> Ranges) const {
  std::vector<CompactUnwindEntry> Entries(UnwindInfo.entries());
  const uint64_t InputEnd = std::max(ImageBase, UnwindInfo.getEndAddress());
  uint64_t LastEndAddress = InputEnd;

  llvm::sort(Ranges, [](const UnwindRange &A, const UnwindRange &B) {
    return A.Address < B.Address;
  });
  for (const UnwindRange &Range : Ranges) {
    if (Range.Address < LastEndAddress) {
      if (Range.Address < InputEnd)
        return createStringError(
            errc::invalid_argument,
            "output unwind range starts before the input unwind boundary");
      return createStringError(
          errc::invalid_argument,
          "internal error: overlapping output unwind ranges");
    }
    if (Range.Address - LastEndAddress >= opts::AlignFunctions &&
        (Entries.empty() || Entries.back().Encoding != 0 ||
         Entries.back().Address < UnwindInfo.getEndAddress()))
      Entries.push_back({LastEndAddress, 0, 0, 0});
    LastEndAddress = Range.EndAddress;
    CompactUnwindEntry Entry = Range.Entry;
    Entry.Address = Range.Address;
    if (!Entries.empty() && canShareEntry(Entries.back(), Entry) &&
        Entries.back().Address >= UnwindInfo.getEndAddress())
      continue;
    Entries.push_back(Entry);
  }

  return MachOUnwindInfo::build(Entries, LastEndAddress, ImageBase);
}

DenseSet<uint64_t> MachOUnwindRewriter::getPersonalitiesWithTables() const {
  DenseSet<uint64_t> Pointers;
  for (const auto &[Function, Entry] : FunctionUnwindInfo)
    if (Entry.LSDA && Entry.Personality)
      Pointers.insert(Entry.Personality);
  return Pointers;
}

DenseSet<uint64_t> MachOUnwindRewriter::findUnknownPersonalities(
    const DenseMap<uint64_t, StringRef> &Names) const {
  // The pointers to the personality routines of functions with an exception
  // table.
  DenseMap<uint64_t, bool> IsKnown;
  for (const uint64_t Pointer : getPersonalitiesWithTables()) {
    // The routines of the language runtimes, which are in other images.
    const StringRef Name = Names.lookup(Pointer);
    IsKnown[Pointer] =
        Name == "___gxx_personality_v0" || Name == "___objc_personality_v0" ||
        Name == "___gcc_personality_v0" || Name == "_rust_eh_personality";
  }

  // Another routine, like the one that a Rust program has a copy of, is assumed
  // to read the format of the C++ runtime if the exception tables of all the
  // functions that BOLT found with it are in that format and one of them has a
  // landing pad in its function.
  DenseMap<uint64_t, std::pair<bool, bool>> Formats;
  for (const auto &[Function, Entry] : FunctionUnwindInfo) {
    if (!Entry.LSDA || !Entry.Personality || IsKnown.lookup(Entry.Personality))
      continue;
    auto [It, IsNew] =
        Formats.try_emplace(Entry.Personality, std::make_pair(true, false));
    bool HasLandingPad = false;
    if (!isCxxExceptionTable(Entry.LSDA, Function->getMaxSize(), HasLandingPad))
      It->second.first = false;
    It->second.second |= HasLandingPad;
  }
  for (const auto &[Personality, Format] : Formats)
    if (Format.first && Format.second)
      IsKnown[Personality] = true;

  DenseSet<uint64_t> Unknown;
  for (const auto &[Personality, Known] : IsKnown)
    if (!Known)
      Unknown.insert(Personality);
  return Unknown;
}

MachOUnwindRewriter::TableBudget::TableBudget(const MachOUnwindRewriter &Unwind,
                                              uint64_t NewSegmentAddress)
    : Unwind(Unwind), NewSegmentAddress(NewSegmentAddress) {
  // The new code of a function without unwind information can do without an
  // entry of the table. The other functions are candidates for being
  // skipped, starting with the ones that execute least.
  for (const BinaryFunction *Function : Unwind.BC->getOutputBinaryFunctions()) {
    auto It = Unwind.FunctionUnwindInfo.find(Function);
    if (Unwind.BC->shouldEmit(*Function) &&
        It != Unwind.FunctionUnwindInfo.end() && It->second.Encoding != 0)
      Functions.push_back(Function);
  }
  llvm::stable_sort(
      Functions, [](const BinaryFunction *A, const BinaryFunction *B) {
        return A->getKnownExecutionCount() > B->getKnownExecutionCount();
      });
  for (size_t I = 0; I < Functions.size(); ++I)
    Ranks[Functions[I]] = I;

  // The code is emitted in this order: the first fragments of the functions,
  // then the other ones. The size of the code of the input stands for the
  // size of each fragment, which is all the new code that the entries of a
  // page of the table can be apart.
  for (const bool IsMain : {true, false}) {
    for (const BinaryFunction *Function :
         Unwind.BC->getOutputBinaryFunctions()) {
      auto It = Unwind.FunctionUnwindInfo.find(Function);
      if (!Unwind.BC->shouldEmit(*Function) ||
          It == Unwind.FunctionUnwindInfo.end())
        continue;
      for (const FunctionFragment &FF : Function->getLayout().fragments())
        if (FF.isMainFragment() == IsMain && !FF.empty())
          Ranges.push_back({Function, {0, Function->getSize(), It->second}});
    }
  }
}

uint64_t MachOUnwindRewriter::TableBudget::getSize(size_t NumFunctions) const {
  return Unwind.estimateUnwindInfoSize(
      Ranges,
      [&](const BinaryFunction &Function) {
        auto It = Ranks.find(&Function);
        return It == Ranks.end() || It->second < NumFunctions;
      },
      NewSegmentAddress);
}

size_t MachOUnwindRewriter::TableBudget::fit(uint64_t Capacity) {
  auto getNumFit = [&]() {
    size_t Fit = 0, TooMany = Functions.size();
    while (Fit + 1 < TooMany) {
      const size_t Num = Fit + (TooMany - Fit) / 2;
      if (getSize(Num) <= Capacity)
        Fit = Num;
      else
        TooMany = Num;
    }
    return Fit;
  };
  size_t NumFit = getNumFit();

  // Break profile ties either in output order or in input address order.
  // The latter can keep families with the same encoding together. Score
  // both subsets in the *same* final fragment order, not their rank order.
  auto HotThenAddress = [](const BinaryFunction *A, const BinaryFunction *B) {
    if (A->getKnownExecutionCount() != B->getKnownExecutionCount())
      return A->getKnownExecutionCount() > B->getKnownExecutionCount();
    return A->getAddress() < B->getAddress();
  };
  if (NumFit + 1 < Functions.size() &&
      !llvm::is_sorted(Functions, HotThenAddress)) {
    auto InputOrder = Functions;
    llvm::sort(InputOrder, HotThenAddress);
    for (size_t I = 0; I < InputOrder.size(); ++I)
      Ranks[InputOrder[I]] = I;
    const size_t InputFit = getNumFit();
    if (InputFit > NumFit) {
      NumFit = InputFit;
      Functions = std::move(InputOrder);
    } else {
      // The ranks are those of the order of the functions.
      for (size_t I = 0; I < Functions.size(); ++I)
        Ranks[Functions[I]] = I;
    }
  }
  return NumFit;
}

Expected<std::string>
MachOUnwindRewriter::buildLinkedUnwindInfo(const BOLTLinker &Linker) const {
  std::vector<UnwindRange> Ranges;
  for (const auto &[Function, FunctionEntry] : FunctionUnwindInfo) {
    if (!Function->isEmitted())
      continue;
    // The encoding describes where the registers that the function saved are
    // relative to its frame. It holds for all of its code, wherever it is.
    BinaryFunction &BF = const_cast<BinaryFunction &>(*Function);
    for (const FunctionFragment &FF : BF.getLayout().fragments()) {
      const uint64_t Address =
          FF.isMainFragment() ? BF.getOutputAddress() : FF.getAddress();
      const uint64_t Size =
          FF.isMainFragment() ? BF.getOutputSize() : FF.getImageSize();
      if (!Size)
        continue;
      // The unwinder calls the personality routine of a function even for code
      // that has no exception table.
      CompactUnwindEntry Entry = FunctionEntry;
      Entry.LSDA = 0;
      // Every fragment has its own exception table.
      if (const MCSymbol *LSDASymbol = BF.getLSDASymbol(FF.getFragmentNum())) {
        const auto LSDAInfo = Linker.lookupSymbolInfo(LSDASymbol->getName());
        if (!LSDAInfo)
          return createStringError(
              errc::invalid_argument,
              "internal error: the linked code has no exception table " +
                  LSDASymbol->getName() + " for the fragment " +
                  Twine(FF.getFragmentNum().get()) + " of " +
                  BF.getPrintName());
        Entry.LSDA = LSDAInfo->Address;
      }
      Ranges.push_back({Address, Address + Size, Entry});
    }
  }
  return buildUnwindInfo(std::move(Ranges));
}

} // namespace bolt
} // namespace llvm
