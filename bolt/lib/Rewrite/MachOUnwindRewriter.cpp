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
#include "MachORewriteInternal.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Core/LSDATable.h"
#include "bolt/Core/Linker.h"
#include "bolt/Passes/FarStubSafety.h"
#include "bolt/Utils/CommandLineOpts.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/DebugInfo/DWARF/DWARFDataExtractor.h"
#include "llvm/DebugInfo/DWARF/DWARFDebugFrame.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/Errc.h"
#include <memory>
#include <optional>
#include <set>

namespace llvm {
namespace bolt {

MachOUnwindRewriter::MachOUnwindRewriter() = default;
MachOUnwindRewriter::~MachOUnwindRewriter() = default;

namespace {

/// Pairs of registers that a compact encoding can describe as saved in the
/// frame of a function, by their DWARF numbers, in the order they are saved
/// below the frame record.
const struct {
  uint32_t Reg1;
  uint32_t Reg2;
  uint32_t Flag;
} UnwindARM64SavedPairs[] = {
    {19, 20, 0x001}, {21, 22, 0x002}, {23, 24, 0x004},
    {25, 26, 0x008}, {27, 28, 0x010}, {72, 73, 0x100},
    {74, 75, 0x200}, {76, 77, 0x400}, {78, 79, 0x800},
};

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

/// Return true if the reader of DWARF CFI reads an address with the encoding
/// \p Encoding as the unwinder does. It does not follow a pointer, knows
/// two bases, and leaves an address that it cannot read at 0.
static bool isReadableAddressEncoding(uint32_t Encoding) {
  if (Encoding & dwarf::DW_EH_PE_indirect)
    return false;
  switch (Encoding & 0x70) {
  case dwarf::DW_EH_PE_absptr:
  case dwarf::DW_EH_PE_pcrel:
    break;
  default:
    return false;
  }
  switch (Encoding & 0x0f) {
  case dwarf::DW_EH_PE_absptr:
  case dwarf::DW_EH_PE_uleb128:
  case dwarf::DW_EH_PE_udata2:
  case dwarf::DW_EH_PE_udata4:
  case dwarf::DW_EH_PE_udata8:
  case dwarf::DW_EH_PE_sleb128:
  case dwarf::DW_EH_PE_sdata2:
  case dwarf::DW_EH_PE_sdata4:
  case dwarf::DW_EH_PE_sdata8:
    return true;
  default:
    return false;
  }
}

bool MachOUnwindRewriter::readFDEs(
    const DWARFDebugFrame &EHFrame, std::map<uint64_t, uint64_t> &Ranges,
    DenseMap<uint64_t, const dwarf::FDE *> &FDEs) {
  Ranges.clear();
  FDEs.clear();
  for (const dwarf::FrameEntry &Entry : EHFrame.entries()) {
    if (const auto *CIE = dyn_cast<dwarf::CIE>(&Entry)) {
      // The entry without a length that ends the section.
      if (!CIE->getLength())
        continue;
      // The unwinder skips the FDEs of a CIE of another version. The reader
      // of DWARF CFI takes the size of an address from a CIE of version 4,
      // also for the entries that follow it.
      const bool IsReadVersion =
          CIE->getVersion() == 1 || CIE->getVersion() == 3;
      if (!IsReadVersion ||
          !isReadableAddressEncoding(CIE->getFDEPointerEncoding())) {
        Ranges.clear();
        FDEs.clear();
        return false;
      }
      continue;
    }
    const auto *FDE = cast<dwarf::FDE>(&Entry);
    const uint64_t Start = FDE->getInitialLocation();
    // Which of two FDEs for one address the unwinder uses is not known.
    if (!FDEs.try_emplace(Start, FDE).second)
      FDEs[Start] = nullptr;
    uint64_t &End = Ranges[Start];
    End = std::max({End, Start + 1, Start + FDE->getAddressRange()});
  }
  for (auto It = Ranges.begin(); It != Ranges.end();) {
    auto Next = std::next(It);
    if (Next != Ranges.end() && Next->first < It->second) {
      It->second = std::max(It->second, Next->second);
      Ranges.erase(Next);
    } else {
      ++It;
    }
  }
  return true;
}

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

  const auto EHFrameSections = BC->getSectionByName("__TEXT,__eh_frame");
  if (EHFrameSections.begin() == EHFrameSections.end())
    return Error::success();
  // The unwinder reads one section of this name.
  if (std::next(EHFrameSections.begin()) != EHFrameSections.end())
    return createStringError(errc::invalid_argument,
                             "cannot read __eh_frame: more than one section "
                             "has the name __TEXT,__eh_frame");
  const BinarySection &EHFrameSection = *EHFrameSections.begin()->second;
  EHFrame = std::make_unique<DWARFDebugFrame>(Triple::aarch64, /*IsEH=*/true,
                                              EHFrameSection.getAddress());
  DWARFDataExtractor Data(EHFrameSection.getContents(),
                          /*IsLittleEndian=*/true, /*AddressSize=*/8);
  // Which code a section that cannot be read describes is not known.
  if (Error E = EHFrame->parse(Data))
    return createStringError(errc::invalid_argument,
                             "cannot read __eh_frame: " +
                                 toString(std::move(E)));
  if (!readFDEs(*EHFrame, FDERanges, FDEs))
    return createStringError(errc::invalid_argument,
                             "cannot read __eh_frame: unsupported version "
                             "of a CIE or encoding of the address of the "
                             "code");
  // For code before the first entry of the table and after its end the unwinder
  // looks for DWARF unwind information. The table that BOLT writes extends to
  // the new code and cannot express this. An image without a table gets none.
  if (!HasUnwindInfoSection)
    return Error::success();
  for (const auto &[Start, End] : FDERanges) {
    const bool HasStart = UnwindInfo.getEntryFor(Start);
    if (HasStart && UnwindInfo.getEntryFor(End - 1))
      continue;
    return createStringError(
        errc::invalid_argument,
        "cannot read the unwind table: the table does not cover the code at "
        "0x" +
            Twine::utohexstr(HasStart ? End - 1 : Start) +
            ", which has DWARF unwind information");
  }
  return Error::success();
}

std::optional<CompactUnwindEntry>
MachOUnwindRewriter::convertDwarfUnwindInfo(const BinaryFunction &Function,
                                            uint32_t InputEncoding) const {
  auto It = FDEs.find(Function.getAddress());
  if (It == FDEs.end() || !It->second)
    return std::nullopt;
  const dwarf::FDE &FDE = *It->second;
  // The encoding has the offset of an FDE in __eh_frame, where the unwinder
  // starts to look for the FDE of the function.
  if ((InputEncoding & UnwindARM64DwarfSectionOffset) != FDE.getOffset())
    return std::nullopt;
  const dwarf::CIE *CIE = FDE.getLinkedCIE();
  if (!CIE || FDE.getAddressRange() > Function.getMaxSize() ||
      FDE.getAddressRange() < Function.getSize())
    return std::nullopt;

  // What a compact encoding implies: the return address is in the link
  // register, the frame is not the frame of a signal handler, and the CIE has
  // no augmentation other than the size of its data, the personality routine,
  // and the encodings of the address of the exception table and of the
  // addresses of the FDE ("zPLR").
  if (CIE->getReturnAddressRegister() != 30)
    return std::nullopt;
  // The address of the exception table is read as what the FDE has.
  if (CIE->getLSDAPointerEncoding() != dwarf::DW_EH_PE_omit &&
      (CIE->getLSDAPointerEncoding() & dwarf::DW_EH_PE_indirect))
    return std::nullopt;
  for (const char C : CIE->getAugmentationString())
    if (!StringRef("zPLR").contains(C))
      return std::nullopt;
  // DW_CFA_set_loc is not one of the instructions: the unwinder reads its
  // operand in the encoding that the CIE has for addresses, and the reader of
  // DWARF CFI interprets the bytes of the operand as the address.
  auto isSupported = [](const dwarf::CFIProgram &Program) {
    for (const dwarf::CFIProgram::Instruction &Inst : Program) {
      switch (Inst.Opcode) {
      case dwarf::DW_CFA_nop:
      case dwarf::DW_CFA_advance_loc:
      case dwarf::DW_CFA_advance_loc1:
      case dwarf::DW_CFA_advance_loc2:
      case dwarf::DW_CFA_advance_loc4:
      case dwarf::DW_CFA_def_cfa:
      case dwarf::DW_CFA_def_cfa_sf:
      case dwarf::DW_CFA_def_cfa_offset:
      case dwarf::DW_CFA_def_cfa_offset_sf:
      case dwarf::DW_CFA_def_cfa_register:
      case dwarf::DW_CFA_offset:
      case dwarf::DW_CFA_offset_extended:
      case dwarf::DW_CFA_offset_extended_sf:
      case dwarf::DW_CFA_restore:
      case dwarf::DW_CFA_restore_extended:
      case dwarf::DW_CFA_same_value:
      case dwarf::DW_CFA_remember_state:
      case dwarf::DW_CFA_restore_state:
        continue;
      default:
        return false;
      }
    }
    return true;
  };
  if (!isSupported(CIE->cfis()) || !isSupported(FDE.cfis()))
    return std::nullopt;

  Expected<dwarf::UnwindTable> Rows = dwarf::createUnwindTable(&FDE);
  if (!Rows) {
    consumeError(Rows.takeError());
    return std::nullopt;
  }

  // A compact encoding describes the frame of a function at its calls, which
  // is where the function is unwound from when an exception is thrown. Find
  // the rule that the CFI has for the calls of the function.
  ErrorOr<ArrayRef<uint8_t>> Data = Function.getData();
  if (!Data)
    return std::nullopt;
  const dwarf::UnwindRow *FrameRow = nullptr;
  const RawCodeHandler &RawCode =
      Function.getBinaryContext().getRawCodeHandler();
  for (uint64_t Offset = 0; Offset + 4 <= Function.getSize(); Offset += 4) {
    const uint32_t Insn = support::endian::read32le(Data->data() + Offset);
    // BL, and BLR with and without the authentication of the address.
    if (!RawCode.classify(Insn).isCall())
      continue;
    const uint64_t Address = Function.getAddress() + Offset;
    const dwarf::UnwindRow *Row = nullptr;
    for (const dwarf::UnwindRow &R : *Rows) {
      if (!R.hasAddress() || R.getAddress() > Address)
        break;
      Row = &R;
    }
    if (!Row)
      return std::nullopt;
    if (FrameRow &&
        !(Row->getCFAValue() == FrameRow->getCFAValue() &&
          Row->getRegisterLocations() == FrameRow->getRegisterLocations()))
      return std::nullopt;
    FrameRow = Row;
  }
  if (!FrameRow)
    return std::nullopt;

  // The frame the encoding can describe: the frame pointer and the return
  // address are saved in a frame record that the frame pointer register
  // refers to, followed by pairs of callee-saved registers.
  const dwarf::UnwindLocation &CFA = FrameRow->getCFAValue();
  if (CFA.getLocation() != dwarf::UnwindLocation::RegPlusOffset ||
      CFA.getRegister() != 29 || CFA.getOffset() != 16 || CFA.getDereference())
    return std::nullopt;
  const dwarf::RegisterLocations &Locations = FrameRow->getRegisterLocations();
  auto isSavedAt = [&](uint32_t Reg, int32_t Offset) {
    std::optional<dwarf::UnwindLocation> Location =
        Locations.getRegisterLocation(Reg);
    return Location &&
           Location->getLocation() == dwarf::UnwindLocation::CFAPlusOffset &&
           Location->getDereference() && Location->getOffset() == Offset;
  };
  if (!isSavedAt(29, -16) || !isSavedAt(30, -8))
    return std::nullopt;
  uint32_t Encoding = UnwindARM64ModeFrame;
  size_t NumSaved = 2;
  int32_t Offset = -24;
  for (const auto &Pair : UnwindARM64SavedPairs) {
    if (!Locations.getRegisterLocation(Pair.Reg1) &&
        !Locations.getRegisterLocation(Pair.Reg2))
      continue;
    if (!isSavedAt(Pair.Reg1, Offset) || !isSavedAt(Pair.Reg2, Offset - 8))
      return std::nullopt;
    Encoding |= Pair.Flag;
    NumSaved += 2;
    Offset -= 16;
  }
  if (Locations.size() != NumSaved)
    return std::nullopt;

  CompactUnwindEntry Entry;
  Entry.Address = Function.getAddress();
  Entry.Encoding = Encoding;
  // An FDE without an exception table has a null pointer, which the parser
  // returns as the address of the pointer.
  if (std::optional<uint64_t> LSDA = FDE.getLSDAAddress())
    if (!BC->getSectionForAddress(*LSDA) ||
        BC->getSectionForAddress(*LSDA)->getName() != "__TEXT,__eh_frame")
      Entry.LSDA = *LSDA;
  if (!CIE->getPersonalityAddress())
    return Entry.LSDA ? std::nullopt : std::optional(Entry);

  // The unwind table refers to a personality routine by the address of a
  // pointer to it.
  if (!(CIE->getPersonalityEncoding().value_or(0) & dwarf::DW_EH_PE_indirect))
    return std::nullopt;
  Entry.Personality = *CIE->getPersonalityAddress();
  ErrorOr<BinarySection &> Section =
      BC->getSectionForAddress(Entry.Personality);
  if (!Section || Section->isText())
    return std::nullopt;
  return Entry;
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
    uint64_t NewSegmentAddress, size_t NumExitStubs,
    const std::vector<CompactUnwindEntry> *LiveInputEntries) const {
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

  Expected<std::string> Table =
      buildUnwindInfo(std::move(EmittedRanges), NewSegmentAddress, {},
                      LiveInputEntries, /*IsEstimate=*/true);
  if (!Table) {
    consumeError(Table.takeError());
    return UINT64_MAX;
  }
  // The sizes of the code can differ from the estimates, which can add a
  // page to the table for every piece of code that a page can describe: an
  // entry of the index. A table that is built for its size has its pages
  // for sizes that the code does not exceed. Its pages can still end at
  // other entries, which can repeat the encodings of a page in the next
  // one: allow for the header of a page and its entry of the index, once
  // and for every such piece of code. Allow for the startup hook and each
  // exit wrapper's five unwind rows; the placement check after linking uses
  // their exact encodings and sizes.
  const uint64_t HookAllowance = 64 * (1 + NumExitStubs);
  const uint64_t NumPieces = (Address - StartAddress) >> 24;
  const uint64_t PageAllowance =
      LiveInputEntries ? 24 * (1 + NumPieces) : 16 * NumPieces;
  return Table->size() + HookAllowance + PageAllowance;
}

MachOUnwindRewriter::EntryFunctions
MachOUnwindRewriter::getEntryFunctions() const {
  EntryFunctions Result;
  const ArrayRef<CompactUnwindEntry> Entries = UnwindInfo.entries();
  const auto &Functions = BC->getBinaryFunctions();
  auto First = Functions.begin();
  for (size_t I = 0; I < Entries.size(); ++I) {
    const uint64_t Address = Entries[I].Address;
    const uint64_t EndAddress = I + 1 < Entries.size()
                                    ? Entries[I + 1].Address
                                    : UnwindInfo.getEndAddress();
    while (First != Functions.end() &&
           First->first + First->second.getMaxSize() <= Address)
      ++First;
    // The code of the functions, with the padding after it, has to be all
    // that the entry describes.
    const uint32_t FirstIndex = Result.Functions.size();
    uint64_t CoveredAddress = Address;
    for (auto It = First;
         It != Functions.end() && It->first <= CoveredAddress &&
         CoveredAddress < EndAddress;
         ++It) {
      Result.Functions.push_back(&It->second);
      CoveredAddress =
          std::max(CoveredAddress, It->first + It->second.getMaxSize());
    }
    if (CoveredAddress < EndAddress)
      Result.Functions.resize(FirstIndex);
    Result.Ranges.emplace_back(FirstIndex, Result.Functions.size());
  }
  return Result;
}

bool MachOUnwindRewriter::forEachInputLandingPad(
    function_ref<void(uint64_t, uint64_t)> Callback,
    DenseSet<uint64_t> &Personalities) const {
  // The tables that the unwind table names, and those of the FDEs.
  std::vector<std::pair<uint64_t, uint64_t>> Tables;
  for (const CompactUnwindEntry &Entry : UnwindInfo.entries()) {
    if (!Entry.LSDA)
      continue;
    Tables.emplace_back(Entry.Address, Entry.LSDA);
    if (Entry.Personality)
      Personalities.insert(Entry.Personality);
  }
  if (EHFrame) {
    const auto EHFrameSections = BC->getSectionByName("__TEXT,__eh_frame");
    DWARFDataExtractor EHFrameData(
        EHFrameSections.begin()->second->getContents(),
        /*IsLittleEndian=*/true, /*AddressSize=*/8);
    for (const dwarf::FrameEntry &Entry : EHFrame->entries()) {
      const auto *FDE = dyn_cast<dwarf::FDE>(&Entry);
      if (!FDE)
        continue;
      const std::optional<uint64_t> LSDA = FDE->getLSDAAddress();
      if (!LSDA)
        continue;
      // A pointer to the table or to the routine that the parser does not
      // read as the unwinder does.
      const dwarf::CIE *CIE = FDE->getLinkedCIE();
      if (!CIE || !isReadableAddressEncoding(CIE->getLSDAPointerEncoding()))
        return false;
      // An FDE without an exception table has a pointer of 0, which the
      // parser returns as an address like any other pointer. The pointer
      // is after the length of the FDE, the 4 bytes that lead to its CIE,
      // the address and the size of the code, and the size of what follows.
      uint64_t Offset = FDE->getOffset();
      EHFrameData.getInitialLength(&Offset);
      Offset += 4;
      EHFrameData.getEncodedPointer(&Offset, CIE->getFDEPointerEncoding(), 0);
      EHFrameData.getEncodedPointer(&Offset, CIE->getFDEPointerEncoding(), 0);
      EHFrameData.getULEB128(&Offset);
      if (!EHFrameData
               .getEncodedPointer(&Offset, CIE->getLSDAPointerEncoding() & 0x0f,
                                  0)
               .value_or(0))
        continue;
      if (CIE->getPersonalityAddress()) {
        if (!(CIE->getPersonalityEncoding().value_or(0) &
              dwarf::DW_EH_PE_indirect))
          return false;
        Personalities.insert(*CIE->getPersonalityAddress());
      }
      Tables.emplace_back(FDE->getInitialLocation(), *LSDA);
    }
  }

  for (const auto &[Address, LSDA] : Tables) {
    ErrorOr<BinarySection &> Section = BC->getSectionForAddress(LSDA);
    if (!Section || Section->isVirtual())
      return false;
    DWARFDataExtractor Data(Section->getContents(), /*IsLittleEndian=*/true,
                            /*AddressSize=*/8);
    Expected<LSDATable> Table = LSDATable::parse(
        Data, LSDA - Section->getAddress(), Section->getAddress(), Address);
    if (!Table) {
      consumeError(Table.takeError());
      return false;
    }
    if (Error E = Table->checkCallSites()) {
      consumeError(std::move(E));
      return false;
    }
    // The encodings that the reader reads the way the runtime does: landing
    // pads relative to the start of the function, and call sites that are
    // numbers.
    const uint8_t CallSiteEncoding = Table->getCallSiteEncoding();
    if (Table->getLPStartEncoding() != dwarf::DW_EH_PE_omit ||
        (CallSiteEncoding != dwarf::DW_EH_PE_uleb128 &&
         CallSiteEncoding != dwarf::DW_EH_PE_udata2 &&
         CallSiteEncoding != dwarf::DW_EH_PE_udata4 &&
         CallSiteEncoding != dwarf::DW_EH_PE_udata8))
      return false;
    for (const LSDATable::CallSite &CS : Table->getCallSites())
      if (CS.LandingPad)
        Callback(Address, CS.LandingPad);
  }
  return true;
}

std::vector<CompactUnwindEntry> MachOUnwindRewriter::getLiveInputEntries(
    const EntryFunctions &Functions,
    function_ref<bool(const BinaryFunction &)> IsDead) const {
  const ArrayRef<CompactUnwindEntry> Entries = UnwindInfo.entries();
  assert(Functions.Ranges.size() == Entries.size() &&
         "functions of another table");
  std::vector<CompactUnwindEntry> Live;
  for (size_t I = 0; I < Entries.size(); ++I) {
    const auto [First, Last] = Functions.Ranges[I];
    const bool IsEntryDead =
        First != Last &&
        llvm::all_of(
            ArrayRef(Functions.Functions).slice(First, Last - First),
            [&](const BinaryFunction *Function) { return IsDead(*Function); });
    if (IsEntryDead) {
      // The preceding entry covers the dead code from now on. The table has
      // to start where it started, and an entry that names an FDE cannot
      // describe other code than that of the FDE.
      if (Live.empty() || MachOUnwindInfo::isDwarfEncoding(Live.back().Encoding,
                                                           /*IsAArch64=*/true))
        Live.push_back({Entries[I].Address, 0, 0, 0});
      continue;
    }
    if (Live.empty() || !canShareEntry(Live.back(), Entries[I]))
      Live.push_back(Entries[I]);
  }
  return Live;
}

Expected<std::string> MachOUnwindRewriter::buildUnwindInfo(
    std::vector<UnwindRange> Ranges, uint64_t NewSegmentAddress,
    BankRanges Banks, const std::vector<CompactUnwindEntry> *LiveInputEntries,
    bool IsEstimate) const {
  std::vector<CompactUnwindEntry> Entries =
      LiveInputEntries ? *LiveInputEntries
                       : std::vector<CompactUnwindEntry>(UnwindInfo.entries());
  const uint64_t InputEnd = std::max(ImageBase, UnwindInfo.getEndAddress());
  uint64_t LastEndAddress = InputEnd;

  // The code of a bank makes no calls. Its compact encoding describes the last
  // three instructions of a branch island and the first one of a landing: no
  // frame, a stack of the bytes that a branch island subtracts from sp, in
  // units of 16 bytes, and the return address in x30. An asynchronous sample
  // can see the other state at a branch island's initial STP or at the B after
  // a landing's LDP.
  uint32_t BankEncoding = 0;
  if (!Banks.empty()) {
    const uint64_t StackAdjustment =
        BC->getRawCodeHandler().getRedirectLayout().StackAdjustment;
    assert(StackAdjustment % 16 == 0 && StackAdjustment / 16 < 0x1000 &&
           "the stack adjustment of a branch island has no compact encoding");
    BankEncoding = UnwindARM64ModeFrameless |
                   static_cast<uint32_t>(StackAdjustment / 16) << 12;
  }
  for (auto [Begin, End] : Banks) {
    if (Begin >= End)
      return createStringError(errc::invalid_argument,
                               "internal error: empty or reversed bank range");
    if (Begin >= NewSegmentAddress) {
      Ranges.push_back({Begin, End, {Begin, BankEncoding, 0, 0}, true});
      continue;
    }
    if (End > NewSegmentAddress ||
        (!Entries.empty() && End > Entries.front().Address))
      return createStringError(
          errc::invalid_argument,
          "internal error: the bank of branch islands in the header padding "
          "overlaps the original unwind ranges");
    if (Entries.empty() || End < Entries.front().Address)
      Entries.insert(Entries.begin(), {End, 0, 0, 0});
    Entries.insert(Entries.begin(), {Begin, BankEncoding, 0, 0});
    LastEndAddress = std::max(LastEndAddress, End);
  }

  bool LastWasBank = false;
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
    // A bank must end at its actual end, even before a small alignment gap.
    // Ordinary padding and explicit no-unwind rows follow the input rules.
    if ((LastWasBank && Range.Address > LastEndAddress) ||
        (Range.Address - LastEndAddress >= opts::AlignFunctions &&
         (Entries.empty() || Entries.back().Encoding != 0 ||
          Entries.back().Address < UnwindInfo.getEndAddress())))
      Entries.push_back({LastEndAddress, 0, 0, 0});
    LastEndAddress = Range.EndAddress;
    const bool CanMerge = !Range.IsBank && !LastWasBank;
    LastWasBank = Range.IsBank;
    CompactUnwindEntry Entry = Range.Entry;
    Entry.Address = Range.Address;
    if (CanMerge && !Entries.empty() && canShareEntry(Entries.back(), Entry) &&
        Entries.back().Address >= UnwindInfo.getEndAddress())
      continue;
    Entries.push_back(Entry);
  }

  // A table that leaves out entries of the input is one that has no room
  // to spare. The pages of the estimate are pages that the smallest table
  // can have as well, with ranges that are closer together.
  using PageChoice = MachOUnwindInfo::PageChoice;
  const PageChoice Pages = !LiveInputEntries ? PageChoice::MostEntries
                           : IsEstimate ? PageChoice::FewestBytesOfFullPages
                                        : PageChoice::FewestBytes;
  return MachOUnwindInfo::build(Entries, LastEndAddress, ImageBase, Pages);
}

DenseSet<uint64_t> MachOUnwindRewriter::getPersonalitiesWithTables() const {
  DenseSet<uint64_t> Pointers;
  for (const auto &[Function, Entry] : FunctionUnwindInfo)
    if (Entry.LSDA && Entry.Personality)
      Pointers.insert(Entry.Personality);
  return Pointers;
}

bool MachOUnwindRewriter::canBoundNewCode(const BinaryContext &BC) {
  return !opts::HotFunctionsAtEnd && !BC.AlignBlocks &&
         !BC.PreserveBlocksAlignment;
}

bool MachOUnwindRewriter::isCxxPersonalityName(StringRef Name) {
  return Name == "___gxx_personality_v0" || Name == "___objc_personality_v0" ||
         Name == "___gcc_personality_v0" || Name == "_rust_eh_personality";
}

DenseSet<uint64_t> MachOUnwindRewriter::findUnknownPersonalities(
    const DenseMap<uint64_t, StringRef> &Names) const {
  // The pointers to the personality routines of functions with an exception
  // table.
  DenseMap<uint64_t, bool> IsKnown;
  for (const uint64_t Pointer : getPersonalitiesWithTables()) {
    // The routines of the language runtimes, which are in other images.
    IsKnown[Pointer] = isCxxPersonalityName(Names.lookup(Pointer));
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

SmallVector<uint64_t, MachOUnwindRewriter::MaxPersonalities>
MachOUnwindRewriter::selectPersonalities() const {
  SmallVector<uint64_t, MaxPersonalities> Personalities;
  for (const CompactUnwindEntry &Entry : UnwindInfo.entries())
    if (Entry.Personality && !is_contained(Personalities, Entry.Personality))
      Personalities.push_back(Entry.Personality);

  // Personality routines that the unwind table of the input does not name:
  // those of functions with DWARF CFI.
  MapVector<uint64_t, uint64_t> NumFunctions;
  for (auto &BFI : BC->getBinaryFunctions()) {
    auto It = FunctionUnwindInfo.find(&BFI.second);
    if (It == FunctionUnwindInfo.end() || !It->second.Personality ||
        is_contained(Personalities, It->second.Personality))
      continue;
    ++NumFunctions[It->second.Personality];
  }
  std::vector<std::pair<uint64_t, uint64_t>> Added(NumFunctions.begin(),
                                                   NumFunctions.end());
  llvm::stable_sort(Added, [](const auto &LHS, const auto &RHS) {
    return LHS.second > RHS.second;
  });
  for (const auto &[Personality, Count] : Added)
    if (Personalities.size() < MaxPersonalities)
      Personalities.push_back(Personality);
  return Personalities;
}

MachOUnwindRewriter::TableBudget::TableBudget(const MachOUnwindRewriter &Unwind,
                                              uint64_t NewSegmentAddress,
                                              size_t NumExitStubs,
                                              const DeadCode *Dead)
    : Unwind(Unwind), NewCodeAddress(NewSegmentAddress),
      NumExitStubs(NumExitStubs) {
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

  if (!Dead)
    return;
  ReusesEntries = true;
  InputFunctions = Unwind.getEntryFunctions();
  // The code of the input of a function is dead if the function is emitted
  // and a branch at its entry reaches the new code. The new code of the
  // functions starts the new segment, after what is before all of it,
  // in the order of the functions: the sizes of the new code of the
  // functions before a function bound the address of its new code.
  // The bound of the size has no room for the padding of blocks that are
  // aligned.
  NewCodeAddress = alignTo(NewSegmentAddress + Dead->MaxFrontBytes, 4);
  uint64_t Address = NewCodeAddress;
  const BinaryContext &BC = *Unwind.BC;
  const bool IsNewCodeBounded = canBoundNewCode(BC);
  DenseMap<const BinaryFunction *, uint64_t> MaxSizes;
  uint64_t MaxSizeWithoutRange = 0;
  const BinaryFunction *LastWithRange = nullptr;
  for (const BinaryFunction *Function : BC.getOutputBinaryFunctions()) {
    if (!BC.shouldEmit(*Function))
      continue;
    const bool HasUnwindInfo = Unwind.FunctionUnwindInfo.count(Function);
    if (IsNewCodeBounded && HasUnwindInfo &&
        !Dead->EnteredInside.count(Function) &&
        Function->getCodeSectionName() == BC.getMainCodeSectionName() &&
        Function->getAddress() < NewSegmentAddress &&
        BC.getRawCodeHandler().encodeBranch(Function->getAddress(), Address))
      DeadIfEmitted.insert(Function);
    const uint64_t MaxSize =
        alignTo(FarStubSafety::getMaxNewCodeSize(*Function), 4);
    Address += MaxSize;
    // The code of a function that the table has no range for is between
    // the ranges of other functions.
    if (HasUnwindInfo) {
      MaxSizes[Function] = MaxSize;
      LastWithRange = Function;
    } else if (LastWithRange) {
      MaxSizes[LastWithRange] += MaxSize;
    } else {
      MaxSizeWithoutRange += MaxSize;
    }
  }
  NewCodeAddress += MaxSizeWithoutRange;

  // The pages of a table that has no room to spare depend on how far the
  // entries of the new code are apart. No fragment is larger than the bound
  // of the size of its function: entries that are a page with these sizes
  // are one with the sizes of the code that is emitted.
  for (auto &[Function, Range] : Ranges)
    Range.EndAddress = MaxSizes.lookup(Function);
}

uint64_t MachOUnwindRewriter::TableBudget::getSize(size_t NumFunctions) const {
  auto isEmitted = [&](const BinaryFunction &Function) {
    auto It = Ranks.find(&Function);
    return It == Ranks.end() || It->second < NumFunctions;
  };
  if (!ReusesEntries)
    return Unwind.estimateUnwindInfoSize(Ranges, isEmitted, NewCodeAddress,
                                         NumExitStubs);
  const std::vector<CompactUnwindEntry> LiveEntries =
      Unwind.getLiveInputEntries(
          InputFunctions, [&](const BinaryFunction &Function) {
            return DeadIfEmitted.count(&Function) && isEmitted(Function);
          });
  return Unwind.estimateUnwindInfoSize(Ranges, isEmitted, NewCodeAddress,
                                       NumExitStubs, &LiveEntries);
}

std::pair<uint64_t, uint64_t>
MachOUnwindRewriter::TableBudget::getGain(size_t NumFunctions) const {
  uint64_t Count = 0, Size = 0;
  for (const BinaryFunction *Function :
       getFunctions().take_front(NumFunctions)) {
    Count = SaturatingAdd(Count, Function->getKnownExecutionCount());
    Size = SaturatingAdd(Size, Function->getSize());
  }
  return {Count, Size};
}

size_t
MachOUnwindRewriter::TableBudget::getNumReused(size_t NumFunctions) const {
  // A function can have code that several entries describe.
  DenseSet<const BinaryFunction *> Reused;
  for (const auto &[First, Last] : InputFunctions.Ranges) {
    const ArrayRef<const BinaryFunction *> EntryFunctions =
        ArrayRef(InputFunctions.Functions).slice(First, Last - First);
    if (llvm::all_of(EntryFunctions, [&](const BinaryFunction *Function) {
          auto It = Ranks.find(Function);
          return DeadIfEmitted.count(Function) &&
                 (It == Ranks.end() || It->second < NumFunctions);
        }))
      Reused.insert(EntryFunctions.begin(), EntryFunctions.end());
  }
  return Reused.size();
}

size_t MachOUnwindRewriter::TableBudget::getNumFit(uint64_t Capacity,
                                                   size_t Fit,
                                                   size_t TooMany) const {
  while (Fit + 1 < TooMany) {
    const size_t Num = Fit + (TooMany - Fit) / 2;
    if (getSize(Num) <= Capacity)
      Fit = Num;
    else
      TooMany = Num;
  }
  return Fit;
}

size_t
MachOUnwindRewriter::TableBudget::orderForReuse(bool SharedEntriesNeedRoom) {
  // The size of the table is not monotone in the set of functions: the new
  // code of a function adds entries, and its dead code in the input takes
  // entries away. Start with all functions and go from the one that executes
  // least to the one that executes most, as often as a function leaves the
  // set: it does if that makes the table smaller. The functions that are
  // left need no room. What follows counts the entries of the table and its
  // exception tables: it gives the order, the sizes are those of getSize().
  constexpr uint32_t None = UINT32_MAX;

  // The ranges of the new code of the functions of the set, in their order.
  // A range needs an entry unless it shares that of the preceding range.
  const uint32_t NumRanges = Ranges.size();
  std::vector<uint32_t> Prev(NumRanges), Next(NumRanges);
  DenseMap<const BinaryFunction *, SmallVector<uint32_t, 2>> RangesOf;
  for (uint32_t I = 0; I < NumRanges; ++I) {
    Prev[I] = I ? I - 1 : None;
    Next[I] = I + 1 < NumRanges ? I + 1 : None;
    RangesOf[Ranges[I].first].push_back(I);
  }
  auto needsEntry = [&](uint32_t Previous, uint32_t Range) -> int64_t {
    return Previous == None || !canShareEntry(Ranges[Previous].second.Entry,
                                              Ranges[Range].second.Entry);
  };

  // The entries of the input that describe code which can run with the
  // functions of the set emitted, and for each entry the number of its
  // functions that keep its code alive.
  const ArrayRef<CompactUnwindEntry> Entries = Unwind.UnwindInfo.entries();
  const uint32_t NumEntries = Entries.size();
  std::vector<uint32_t> NumLive(NumEntries);
  std::set<uint32_t> LiveEntries;
  for (uint32_t I = 0; I < NumEntries; ++I) {
    const auto [First, Last] = InputFunctions.Ranges[I];
    NumLive[I] = First == Last;
    for (uint32_t J = First; J < Last; ++J)
      NumLive[I] += !DeadIfEmitted.count(InputFunctions.Functions[J]);
    if (NumLive[I])
      LiveEntries.insert(LiveEntries.end(), I);
  }
  // Return the number of entries that getLiveInputEntries() has from the
  // live entry Before to the live entry After. The entries in between are
  // dead, except Entry if IsLive is set.
  auto countEntries = [&](uint32_t Before, uint32_t Entry, uint32_t After,
                          bool IsLive) {
    static const CompactUnwindEntry NoUnwindInfo{0, 0, 0, 0};
    int64_t Count = 0;
    const CompactUnwindEntry *Last =
        Before == None ? nullptr : &Entries[Before];
    auto addDeadCode = [&]() {
      if (Last && !MachOUnwindInfo::isDwarfEncoding(Last->Encoding,
                                                    /*IsAArch64=*/true))
        return;
      ++Count;
      Last = &NoUnwindInfo;
    };
    const uint32_t FirstDead = Before == None ? 0 : Before + 1;
    const uint32_t EndDead = After == None ? NumEntries : After;
    if (!IsLive) {
      addDeadCode();
    } else {
      if (FirstDead < Entry)
        addDeadCode();
      if (!Last || !canShareEntry(*Last, Entries[Entry])) {
        ++Count;
        Last = &Entries[Entry];
      }
      if (Entry + 1 < EndDead)
        addDeadCode();
    }
    if (After != None && !canShareEntry(*Last, Entries[After]))
      ++Count;
    return Count;
  };
  auto getEntryOf = [&](const BinaryFunction &Function) {
    auto It = llvm::upper_bound(
        Entries, Function.getAddress(),
        [](uint64_t Address, const CompactUnwindEntry &Entry) {
          return Address < Entry.Address;
        });
    return It == Entries.begin() ? None : uint32_t(It - Entries.begin() - 1);
  };

  std::vector<bool> IsRemoved(Functions.size());
  auto remove = [&](size_t I) {
    IsRemoved[I] = true;
    const uint32_t Entry = getEntryOf(*Functions[I]);
    if (Entry != None && !NumLive[Entry]++)
      LiveEntries.insert(Entry);
  };
  auto unlink = [&](uint32_t Range) {
    if (Prev[Range] != None)
      Next[Prev[Range]] = Next[Range];
    if (Next[Range] != None)
      Prev[Next[Range]] = Prev[Range];
  };
  for (bool HasChanged = true; HasChanged;) {
    HasChanged = false;
    for (size_t I = Functions.size(); I-- > 0;) {
      if (IsRemoved[I])
        continue;
      const BinaryFunction *Function = Functions[I];
      int64_t Delta = 0;

      // Without the new code of the function.
      const SmallVector<uint32_t, 2> &Own = RangesOf[Function];
      for (const uint32_t Range : Own) {
        const uint32_t Previous = Prev[Range];
        const uint32_t Following = Next[Range];
        Delta -= 4 * needsEntry(Previous, Range);
        if (Following != None)
          Delta += 4 * (needsEntry(Previous, Following) -
                        needsEntry(Range, Following));
        if (Ranges[Range].second.Entry.LSDA)
          Delta -= 8;
        unlink(Range);
      }

      // With the code of the function in the input alive again, which makes
      // its entry a live one unless another function does already, or the
      // function itself: code that is not dead when the function is emitted.
      const uint32_t Entry = getEntryOf(*Function);
      if (Entry != None && !NumLive[Entry]) {
        auto After = LiveEntries.lower_bound(Entry);
        const uint32_t AfterEntry = After == LiveEntries.end() ? None : *After;
        const uint32_t BeforeEntry =
            After == LiveEntries.begin() ? None : *std::prev(After);
        Delta += 4 * (countEntries(BeforeEntry, Entry, AfterEntry, true) -
                      countEntries(BeforeEntry, Entry, AfterEntry, false));
        if (Entries[Entry].LSDA)
          Delta += 8;
      }

      if (Delta < 0) {
        remove(I);
        HasChanged = true;
        continue;
      }
      for (const uint32_t Range : llvm::reverse(Own)) {
        if (Prev[Range] != None)
          Next[Prev[Range]] = Range;
        if (Next[Range] != None)
          Prev[Next[Range]] = Range;
      }
    }

    // Ranges of new code that follow each other and share an entry: none of
    // their functions makes the table smaller by leaving the set alone. The
    // entry still needs room unless the dead code of one of the functions makes
    // it. If none does, all of them leave the set. So does a function that has
    // an entry to itself, which left above already.
    if (!SharedEntriesNeedRoom)
      continue;
    std::vector<size_t> Run, Unpaid;
    bool IsPaid = false;
    auto endRun = [&]() {
      if (!IsPaid)
        llvm::append_range(Unpaid, Run);
      Run.clear();
      IsPaid = false;
    };
    for (uint32_t Range = 0, Previous = None; Range < NumRanges; ++Range) {
      const BinaryFunction *Function = Ranges[Range].first;
      const auto Rank = Ranks.find(Function);
      if (Rank != Ranks.end() && IsRemoved[Rank->second])
        continue;
      if (needsEntry(Previous, Range))
        endRun();
      Previous = Range;
      const uint32_t Entry = getEntryOf(*Function);
      IsPaid |= Entry != None && !NumLive[Entry];
      if (Rank != Ranks.end())
        Run.push_back(Rank->second);
    }
    endRun();
    for (const size_t I : Unpaid) {
      if (IsRemoved[I])
        continue;
      for (const uint32_t Range : RangesOf[Functions[I]])
        unlink(Range);
      remove(I);
      HasChanged = true;
    }
  }

  // The functions that need no room, then the others: the ones that execute
  // most first in both groups.
  std::vector<const BinaryFunction *> Order;
  Order.reserve(Functions.size());
  for (size_t I = 0; I < Functions.size(); ++I)
    if (!IsRemoved[I])
      Order.push_back(Functions[I]);
  const size_t NumFree = Order.size();
  for (size_t I = 0; I < Functions.size(); ++I)
    if (IsRemoved[I])
      Order.push_back(Functions[I]);
  Functions = std::move(Order);
  for (size_t I = 0; I < Functions.size(); ++I)
    Ranks[Functions[I]] = I;
  return NumFree;
}

size_t MachOUnwindRewriter::TableBudget::fit(uint64_t Capacity) {
  if (ReusesEntries) {
    // All the functions that need no room, and of the others the ones that
    // execute most as far as the table has room for them. If the table is
    // larger than the count of its entries says and has no room for the
    // first ones, those of them that execute most.
    //
    // This is a greedy choice in each order, not the largest set of
    // functions that fits: getNumFit() halves the range, and the sizes do
    // not grow with every function, so a larger number of functions of the
    // same order can fit as well.
    //
    // An entry that new code of several functions shares takes 4 bytes for
    // all of them. Functions that need no other room are in the first group
    // in one order and in the second group in the other one, which is the
    // better order if there are many such entries. Take the order that has
    // more of the profile in the functions that fit, or more code.
    const std::vector<const BinaryFunction *> Hottest = Functions;
    std::vector<const BinaryFunction *> BestOrder;
    size_t BestNumFit = 0;
    std::pair<uint64_t, uint64_t> BestGain;
    for (const bool SharedEntriesNeedRoom : {false, true}) {
      Functions = Hottest;
      for (size_t I = 0; I < Functions.size(); ++I)
        Ranks[Functions[I]] = I;
      const size_t NumFree = orderForReuse(SharedEntriesNeedRoom);
      const size_t NumFit = getSize(NumFree) <= Capacity
                                ? getNumFit(Capacity, NumFree, Functions.size())
                                : getNumFit(Capacity, 0, NumFree);
      const std::pair<uint64_t, uint64_t> Gain = getGain(NumFit);
      if (BestOrder.empty() || Gain > BestGain) {
        BestOrder = Functions;
        BestNumFit = NumFit;
        BestGain = Gain;
      }
    }
    Functions = std::move(BestOrder);
    for (size_t I = 0; I < Functions.size(); ++I)
      Ranks[Functions[I]] = I;
    return BestNumFit;
  }

  auto getNumFit = [&]() {
    return this->getNumFit(Capacity, 0, Functions.size());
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

Expected<std::string> MachOUnwindRewriter::buildLinkedUnwindInfo(
    const BOLTLinker &Linker, ArrayRef<UnwindRange> Hooks,
    uint64_t NewSegmentAddress, BankRanges Banks) const {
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
  llvm::append_range(Ranges, Hooks);
  if (!ReusedDeadCode)
    return buildUnwindInfo(std::move(Ranges), NewSegmentAddress, Banks);
  const std::vector<CompactUnwindEntry> LiveEntries = getLiveInputEntries(
      getEntryFunctions(), [&](const BinaryFunction &Function) {
        return isInputCodeDead(Function);
      });
  return buildUnwindInfo(std::move(Ranges), NewSegmentAddress, Banks,
                         &LiveEntries);
}

bool MachOUnwindRewriter::isInputCodeDead(
    const BinaryFunction &Function) const {
  // The code is dead for the sizes that had room for the new code. A branch
  // that does not reach the new code after all leaves it alive.
  return ReusedDeadCode && ReusedDeadCode->count(&Function) &&
         Function.isEmitted() && FunctionUnwindInfo.count(&Function) &&
         BC->getRawCodeHandler().encodeBranch(Function.getAddress(),
                                              Function.getOutputAddress());
}

uint64_t MachOUnwindRewriter::countLiveCodeWithoutEntry() const {
  if (!ReusedDeadCode)
    return 0;
  // The table was planned without an entry of the input if the code of all
  // functions of the entry was to be dead.
  auto wasToBeDead = [&](const BinaryFunction *Function) {
    return ReusedDeadCode->count(Function) && Function->isEmitted() &&
           FunctionUnwindInfo.count(Function);
  };
  const EntryFunctions Input = getEntryFunctions();
  DenseSet<const BinaryFunction *> Live;
  for (const auto &[First, Last] : Input.Ranges) {
    const ArrayRef<const BinaryFunction *> Functions =
        ArrayRef(Input.Functions).slice(First, Last - First);
    if (Functions.empty() || !llvm::all_of(Functions, wasToBeDead))
      continue;
    for (const BinaryFunction *Function : Functions)
      if (!isInputCodeDead(*Function))
        Live.insert(Function);
  }
  return Live.size();
}

} // namespace bolt
} // namespace llvm
