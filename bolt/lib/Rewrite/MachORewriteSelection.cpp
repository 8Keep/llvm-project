//===- bolt/Rewrite/MachORewriteSelection.cpp - MachO function selection --===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file implements the MachORewriteInstance member functions that decide
// which functions of the input get new code: they collect the evidence that the
// code and the data of the image give about the addresses in its code sections,
// and skip a function if a check of its bytes or of its unwind information
// fails.
//
//===----------------------------------------------------------------------===//

#include "FunctionSelection.h"
#include "MachORewriteInternal.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Core/MCPlusBuilder.h"
#include "bolt/Passes/MoveSafety.h"
#include "bolt/Rewrite/MachORewriteInstance.h"
#include "bolt/Utils/CommandLineOpts.h"
#include "llvm/BinaryFormat/MachO.h"
#include "llvm/Object/MachO.h"
#include "llvm/Support/Endian.h"
#include <optional>

namespace opts {

using namespace llvm;

cl::opt<MachONoUnwindFunctionsType> MachONoUnwindFunctions(
    "macho-no-unwind-functions",
    cl::desc("functions of a Mach-O input file without unwind information "
             "that BOLT emits"),
    cl::init(NUF_CALLED),
    cl::values(
        clEnumValN(NUF_NONE, "none", "none"),
        clEnumValN(NUF_CALLED, "called",
                   "the entry point of the program and functions that are "
                   "called directly, from a function that is not skipped when "
                   "BOLT examines the calls or from a function found this way. "
                   "A later check can still skip the caller"),
        clEnumValN(NUF_ALL, "all",
                   "all that have a symbol. This asserts that the symbols in "
                   "the code sections of the file are functions and not data "
                   "that the program reads")),
    cl::cat(BoltOptCategory));

} // namespace opts

namespace llvm {
namespace bolt {

/// Return the reason that is reported to the user for a function whose bytes
/// have \p Obstacle.
static SkipReason getSkipReason(MoveObstacle Obstacle) {
  switch (Obstacle) {
  case MoveObstacle::NoInstructions:
    return SkipReason::NoInstructions;
  case MoveObstacle::NotInstructions:
    return SkipReason::NoUnwindInfoNotInstructions;
  case MoveObstacle::UnsupportedInstruction:
    return SkipReason::UnsupportedInstruction;
  case MoveObstacle::DebuggerTrap:
    return SkipReason::DebuggerTrap;
  case MoveObstacle::InternalCall:
    return SkipReason::InternalCall;
  case MoveObstacle::PCRelativeAddressWithoutDestination:
    return SkipReason::PCRelativeAddressWithoutDestination;
  case MoveObstacle::PCRelativeLoadWithoutDestination:
    return SkipReason::PCRelativeLoadWithoutDestination;
  case MoveObstacle::PCRelativeLoadOfVariable:
    return SkipReason::PCRelativeLoadOfVariable;
  case MoveObstacle::PCRelativeLoadInLargeFunction:
    return SkipReason::PCRelativeLoadInLargeFunction;
  case MoveObstacle::BranchToPadding:
    return SkipReason::BranchToPadding;
  case MoveObstacle::BranchToNoCode:
    return SkipReason::BranchToNoCode;
  }
  llvm_unreachable("unknown obstacle");
}

void MachORewriteInstance::skipFunction(BinaryFunction &Function,
                                        SkipReason Reason) {
  Skipped.add(Function, Reason);
  Unwind.forgetFunction(Function);
  UnconfirmedFunctions.erase(&Function);
}

void MachORewriteInstance::removeSkippedFromOutput() {
  BinaryFunctionListType OutputFunctions = BC->getOutputBinaryFunctions();
  llvm::erase_if(OutputFunctions, [&](const BinaryFunction *Function) {
    return !BC->shouldEmit(*Function);
  });
  BC->updateOutputBinaryFunctions(std::move(OutputFunctions));
}

Error MachORewriteInstance::collectCodeReferences() {
  // A function is evidently code if the unwind table describes it. The compiler
  // describes a function with one entry and the linker places it at the start
  // of the function, hence an entry that describes code and starts between two
  // addresses shows that they belong to different functions.
  std::vector<CodeEvidence::Range> Ranges;
  const MachOUnwindInfo &UnwindInfo = Unwind.getInputTable();
  for (const CompactUnwindEntry &Entry : UnwindInfo.entries()) {
    if (!Ranges.empty() && Entry.Address < Ranges.back().Address)
      return createRejection("compact unwind entries are not in address order");
    const bool IsCode = Entry.Encoding != 0;
    Ranges.push_back({Entry.Address, IsCode, IsCode});
  }
  BC->getCodeEvidence().setRanges(std::move(Ranges),
                                  UnwindInfo.getEndAddress());

  auto isCode = [&](uint64_t Address) {
    ErrorOr<BinarySection &> Section = BC->getSectionForAddress(Address);
    return Section && Section->isText();
  };
  auto isCodeEnd = [&](uint64_t Address) {
    ErrorOr<BinarySection &> Section = BC->getSectionForAddress(Address - 1);
    return Section && Section->isText() && Section->getEndAddress() == Address;
  };

  LoadedCode.scan(*BC);

  // Pointers in data to addresses inside functions, like the addresses of
  // labels and the addresses that calls return to, and to the end of a code
  // section, like the one that the linker provides to a program that requests
  // the bounds of a section. A pointer that is stored with a tag has the tag in
  // its high byte.
  auto addPointer = [&](uint64_t Value) {
    Value &= (1ULL << 56) - 1;
    if (isCode(Value))
      BC->getCodeEvidence().addPointerIntoCode(Value);
    if (isCodeEnd(Value))
      BC->getCodeEvidence().addPointerToCodeEnd(Value);
  };
  // A pointer to a symbol that another image can replace is bound by name, even
  // if the image defines the symbol: weak definitions, and the symbols of an
  // image that is linked for interposing. dyld finds the symbol in the exported
  // symbols of the image. A symbol that is not exported counts as well: that
  // causes more functions to be skipped.
  ArrayRef<uint8_t> Exports = InputFile->getDyldExportsTrie();
  if (Exports.empty())
    Exports = InputFile->getDyldInfoExportsTrie();
  StringMap<uint64_t> DefinedSymbols;
  bool HasDefinedSymbols = false;
  auto addBoundPointer = [&](StringRef Name, int64_t Addend) {
    if (const auto Symbol = MachODyldInfo::lookupExport(Exports, Name)) {
      // dyld calls a function of the image to get the address of such a
      // symbol.
      if (Symbol->Flags & MachO::EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER)
        return;
      // The value of an absolute symbol is not an offset in the image.
      if ((Symbol->Flags & MachO::EXPORT_SYMBOL_FLAGS_KIND_MASK) !=
          MachO::EXPORT_SYMBOL_FLAGS_KIND_ABSOLUTE)
        addPointer(ImageBase + Symbol->Offset + Addend);
      return;
    }
    if (!HasDefinedSymbols) {
      HasDefinedSymbols = true;
      for (const object::SymbolRef &Symbol : InputFile->symbols()) {
        const MachO::nlist_64 Entry =
            InputFile->getSymbol64TableEntry(Symbol.getRawDataRefImpl());
        if ((Entry.n_type & MachO::N_STAB) ||
            (Entry.n_type & MachO::N_TYPE) != MachO::N_SECT)
          continue;
        Expected<StringRef> SymbolName = Symbol.getName();
        if (!SymbolName) {
          consumeError(SymbolName.takeError());
          continue;
        }
        DefinedSymbols.try_emplace(*SymbolName, Entry.n_value);
      }
    }
    auto It = DefinedSymbols.find(Name);
    if (It != DefinedSymbols.end())
      addPointer(It->second + Addend);
  };
  std::vector<object::ChainedFixupTarget> ChainedTargets;
  if (auto Targets = InputFile->getDyldChainedFixupTargets())
    ChainedTargets = std::move(*Targets);
  else
    consumeError(Targets.takeError());
  Error Err = Error::success();
  for (const object::MachOChainedFixupEntry &Fixup :
       InputFile->fixupTable(Err)) {
    if (Fixup.isRebase()) {
      addPointer(Fixup.pointerValue());
    } else if (Fixup.isBind()) {
      // dyld adds the addend of the pointer to that of the import.
      int64_t Addend = Fixup.addend();
      const uint64_t Raw = Fixup.rawValue();
      const uint32_t Ordinal = Raw & 0xffffff;
      if (Ordinal < ChainedTargets.size())
        Addend = int64_t((Raw >> 24) & 0xff) + ChainedTargets[Ordinal].addend();
      addBoundPointer(Fixup.symbolName(), Addend);
    }
  }
  // The first error ends the reading of the pointers.
  for (const MachODyldInfo::FixupStream Kind :
       {MachODyldInfo::FixupStream::Bind, MachODyldInfo::FixupStream::WeakBind,
        MachODyldInfo::FixupStream::LazyBind}) {
    if (Err)
      break;
    Err = DyldInfo.forEachFixup(Kind, [&](const MachODyldInfo::Fixup &Bind) {
      addBoundPointer(Bind.Name, Bind.Addend);
      return Error::success();
    });
  }
  // The pointer is read from the file: it does not have to be in a section.
  const StringRef File = InputFile->getData();
  const auto SegmentFileRanges = DyldInfo.getSegmentFileRanges();
  auto addRebasedPointer = [&](const MachODyldInfo::Fixup &Rebase) {
    const uint64_t FileOffset = SegmentFileRanges[Rebase.Segment].first;
    addPointer(
        support::endian::read64le(File.data() + FileOffset + Rebase.Offset));
    return Error::success();
  };
  if (!Err)
    Err = DyldInfo.forEachFixup(MachODyldInfo::FixupStream::Rebase,
                                addRebasedPointer);
  if (Err)
    return createRejection(
        "cannot read the pointers in the data of the image: " +
        toString(std::move(Err)));
  FunctionsWithInteriorPointers = findFunctionsWithInteriorPointers(*BC);
  return Error::success();
}

std::optional<SkipReason> MachORewriteInstance::checkFunctionWithoutUnwindInfo(
    const BinaryFunction &Function) {
  if (opts::MachONoUnwindFunctions == opts::NUF_NONE)
    return SkipReason::NoUnwindInfo;

  // Nothing in the file says that a symbol in a code section is a function and
  // not data that the program reads. An entry of the unwind table is the
  // evidence that the compiler or the author of the code created a function.
  // Without it, a function is known to be one if code that is known to be code
  // calls it, which is determined once that code is disassembled.
  if (Function.getOneName().starts_with("__BOLT_FUNCat"))
    return SkipReason::NoUnwindInfoNoSymbol;
  const uint64_t Address = Function.getAddress();
  if (LoadedCode.isLoaded(Address, Address + Function.getMaxSize()))
    return SkipReason::NoUnwindInfoLoadOfBytes;
  if (opts::MachONoUnwindFunctions == opts::NUF_CALLED &&
      (!BC->StartFunctionAddress || *BC->StartFunctionAddress != Address))
    UnconfirmedFunctions.insert(&Function);
  return std::nullopt;
}

void MachORewriteInstance::confirmFunctionsWithoutUnwindInfo() {
  if (UnconfirmedFunctions.empty())
    return;

  // Calls in the code that execution can reach from the entry of a function
  // that is known to be one. Bytes after such code that are not code are not
  // mistaken for calls this way.
  std::vector<const BinaryFunction *> Worklist;
  for (const auto &BFI : BC->getBinaryFunctions())
    if (!BFI.second.isIgnored() && !UnconfirmedFunctions.count(&BFI.second))
      Worklist.push_back(&BFI.second);

  SmallVector<const BinaryBasicBlock *, 32> Stack;
  DenseSet<const BinaryBasicBlock *> Visited;
  while (!Worklist.empty()) {
    const BinaryFunction *Function = Worklist.back();
    Worklist.pop_back();
    Visited.clear();
    for (const BinaryBasicBlock &BB : *Function)
      if (BB.isEntryPoint() && Visited.insert(&BB).second)
        Stack.push_back(&BB);
    while (!Stack.empty()) {
      const BinaryBasicBlock *BB = Stack.pop_back_val();
      for (const MCInst &Inst : *BB) {
        if (!BC->MIB->isCall(Inst))
          continue;
        const MCSymbol *Target = BC->MIB->getTargetSymbol(Inst);
        if (!Target)
          continue;
        uint64_t EntryID = 0;
        const BinaryFunction *Callee =
            BC->getFunctionForSymbol(Target, &EntryID);
        if (Callee && !EntryID && UnconfirmedFunctions.erase(Callee))
          Worklist.push_back(Callee);
      }
      for (const BinaryBasicBlock *Successor : BB->successors())
        if (Visited.insert(Successor).second)
          Stack.push_back(Successor);
      for (const BinaryBasicBlock *LandingPad : BB->landing_pads())
        if (Visited.insert(LandingPad).second)
          Stack.push_back(LandingPad);
    }
  }

  // Skip in address order for the sake of the output.
  for (auto &BFI : BC->getBinaryFunctions())
    if (UnconfirmedFunctions.count(&BFI.second))
      skipFunction(BFI.second, SkipReason::NoUnwindInfoNoCall);
  UnconfirmedFunctions.clear();
}

void MachORewriteInstance::checkSectionBounds() {
  // A program can request the bounds of a section from the linker and expect
  // the functions of the section between them: for the address that a function
  // returns to, for example. The new code of a function is in another segment.
  // Where the image has the address of the end of a section, the functions of
  // the section are skipped. This is not done for __TEXT,__text, which normally
  // has most of the code of an image.
  ErrorOr<BinarySection &> MainSection =
      BC->getUniqueSectionByName("__TEXT,__text");
  const DenseSet<const BinarySection *> Sections =
      findSectionsWithAddressOfEnd(*BC, MainSection ? &*MainSection : nullptr);
  if (Sections.empty())
    return;
  for (auto &BFI : BC->getBinaryFunctions()) {
    BinaryFunction &Function = BFI.second;
    if (!Function.isIgnored() && Sections.count(Function.getOriginSection()))
      skipFunction(Function, SkipReason::AddressOfSectionEnd);
  }
}

std::optional<SkipReason>
MachORewriteInstance::findMoveObstacle(BinaryFunction &Function,
                                       CompactUnwindEntry &FunctionEntry) {
  const ArrayRef<CompactUnwindEntry> Entries = Unwind.getInputTable().entries();
  // A program that has code in a segment of its own can rely on where the code
  // is and on the protections of the segment: it can take the bounds of the
  // segment from the linker, for example. The new code is in another segment. A
  // function in a code section outside of __TEXT is skipped, and its code is
  // read like the code of any function that is skipped.
  const BinarySection *Section = Function.getOriginSection();
  if (Section && Section->hasSectionRef() &&
      InputFile->getSectionFinalSegmentName(
          Section->getSectionRef().getRawDataRefImpl()) != "__TEXT")
    return SkipReason::CodeOutsideOfTextSegment;

  const uint64_t Address = Function.getAddress();
  const uint64_t EndAddress = Address + Function.getSize();

  // The program can compare such a pointer with the address that a call
  // in the function returns to, or branch to it.
  if (FunctionsWithInteriorPointers.count(&Function))
    return SkipReason::InteriorPointer;

  // The first instruction of the original code becomes a branch to the
  // new code.
  if (LoadedCode.isLoaded(Address, Address + 4))
    return SkipReason::LoadOfFirstInstruction;

  // BOLT emits a copy of the function and overwrites its first instruction.
  // Nothing in the file says that a symbol in a code section is a function and
  // not data that some code reads. An entry of the unwind table is the evidence
  // that the compiler created a function at this address, and it describes how
  // to unwind the copy.
  const CompactUnwindEntry *Entry = Unwind.getInputTable().getEntryFor(Address);
  const bool HasUnwindInfo = Entry && Entry->Encoding != 0;
  const CompactUnwindEntry NoUnwindInfo{Address, 0, 0, 0};
  // For code that the unwind table does not cover the unwinder looks for DWARF
  // unwind information, which new code would not have.
  if (!Entry) {
    const std::map<uint64_t, uint64_t> &FDERanges = Unwind.getFDERanges();
    auto FDE = FDERanges.lower_bound(Address);
    bool HasFDE =
        FDE != FDERanges.end() && FDE->first < Address + Function.getMaxSize();
    if (!HasFDE && FDE != FDERanges.begin())
      HasFDE = std::prev(FDE)->second > Address;
    if (HasFDE)
      return SkipReason::DwarfUnwindInfoWithoutTableEntry;
  }
  if (!HasUnwindInfo) {
    if (const std::optional<SkipReason> Reason =
            checkFunctionWithoutUnwindInfo(Function))
      return *Reason;
    // The new code has no unwind information either.
    Entry = &NoUnwindInfo;
  }
  // Entries with the same contents are merged, except if they have an exception
  // table. A personality routine can get the start of the code that an entry
  // describes from the unwinder.
  if (Entry->Address != Address && (Entry->LSDA || Entry->Personality))
    return SkipReason::UnwindInfoOfOtherFunction;
  const uint32_t Mode = Entry->Encoding & UnwindARM64ModeMask;
  if (HasUnwindInfo && Mode != UnwindARM64ModeFrame &&
      Mode != UnwindARM64ModeFrameless && Mode != UnwindARM64ModeDwarf)
    return SkipReason::UnsupportedUnwindInfo;
  // The unwinder looks for DWARF CFI in a section of the input, which has
  // no room for the CFI of new code. Compilers also use CFI for frames
  // that have a compact encoding, if the function has a personality
  // routine other than those of C++ and Objective-C.
  std::optional<CompactUnwindEntry> ConvertedEntry;
  if (Mode == UnwindARM64ModeDwarf) {
    ConvertedEntry = Unwind.convertDwarfUnwindInfo(Function, Entry->Encoding);
    if (!ConvertedEntry)
      return SkipReason::DwarfUnwindInfoNotCompact;
    Entry = &*ConvertedEntry;
  }
  const auto NextEntry = llvm::upper_bound(
      Entries, Address, [](uint64_t Address, const CompactUnwindEntry &Entry) {
        return Address < Entry.Address;
      });
  if (NextEntry != Entries.end() && NextEntry->Address < EndAddress)
    return SkipReason::SeveralUnwindEntries;

  if (BC->getCodeEvidence().hasDataInCode(Address, EndAddress))
    return SkipReason::DataInCode;

  if (const std::optional<MoveObstacle> Obstacle =
          checkFunctionBytes(Function, HasUnwindInfo))
    return getSkipReason(*Obstacle);

  FunctionEntry = *Entry;
  FunctionEntry.Address = Address;
  return std::nullopt;
}

Error MachORewriteInstance::selectFunctionsToProcess() {
  const FunctionSelection Selection =
      FunctionSelection::fromCommandLine(*BC, ProfileReader.get());
  Selection.selectPrimaryFunctions(*BC);

  // Data in code, as recorded by the linker.
  std::vector<std::pair<uint64_t, uint64_t>> DataInCode;
  for (auto I = InputFile->begin_dices(), E = InputFile->end_dices(); I != E;
       ++I) {
    uint32_t Offset;
    uint16_t Length;
    I->getOffset(Offset);
    I->getLength(Length);
    DataInCode.emplace_back(ImageBase + Offset, ImageBase + Offset + Length);
  }
  llvm::sort(DataInCode);
  BC->getCodeEvidence().setDataInCode(std::move(DataInCode));

  for (auto &BFI : BC->getBinaryFunctions()) {
    BinaryFunction &Function = BFI.second;
    if (&Function == ManualDumpFunction) {
      // Calls from relocated code must keep going to the original entry, too.
      // Emitting an ordinary copy here would let direct calls bypass the dump.
      skipFunction(Function, SkipReason::ReplacedByProfileDumpFunction);
      continue;
    }
    if (Function.isIgnored()) {
      if (!Function.isPseudo())
        UnselectedFunctions.insert(&Function);
      skipFunction(Function, ProfileReader ? SkipReason::NotInProfileOrExcluded
                                           : SkipReason::Excluded);
      continue;
    }

    CompactUnwindEntry FunctionEntry{};
    if (std::optional<SkipReason> Obstacle =
            findMoveObstacle(Function, FunctionEntry)) {
      skipFunction(Function, *Obstacle);
      continue;
    }

    Unwind.setFunctionEntry(Function, FunctionEntry);
    if (FunctionEntry.LSDA)
      Function.setLSDAAddress(FunctionEntry.LSDA);
    // Functions that are unwound differently are not identical.
    Function.setUnwindInfoKey(
        (uint64_t(FunctionEntry.Encoding) << 32) |
        uint32_t(FunctionEntry.Personality
                     ? FunctionEntry.Personality - ImageBase
                     : 0));
  }

  if (Error E = checkPersonalities())
    return E;
  limitPersonalities();
  return Error::success();
}

} // namespace bolt
} // namespace llvm
