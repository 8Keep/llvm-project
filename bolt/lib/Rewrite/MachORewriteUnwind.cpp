//===- bolt/Rewrite/MachORewriteUnwind.cpp - MachO unwind information -----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file implements the MachORewriteInstance member functions that deal with
// unwind information: they read the unwind table and the DWARF CFI of the
// input, check the exception tables and the personality routines of the
// functions, and build the unwind table of the output.
//
//===----------------------------------------------------------------------===//

#include "MachOInstrumentationHooks.h"
#include "MachORewriteInternal.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Core/NoReturnAnalysis.h"
#include "bolt/Core/RawCodeHandler.h"
#include "bolt/Rewrite/MachORewriteInstance.h"
#include "llvm/Object/MachO.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/LEB128.h"
#include <optional>
#include <string>
#include <utility>

namespace llvm {
namespace bolt {

Error MachORewriteInstance::readUnwindInfo() {
  if (Error E = Unwind.read(*BC, ImageBase))
    return createRejection(toString(std::move(E)));
  return Error::success();
}

Error MachORewriteInstance::checkPersonalities() {
  const auto &FunctionUnwindInfo = Unwind.getFunctionEntries();
  const DenseSet<uint64_t> Pointers = Unwind.getPersonalitiesWithTables();
  if (Pointers.empty())
    return Error::success();

  // The symbols of other images that the image binds the pointers to.
  Expected<DenseMap<uint64_t, StringRef>> Names =
      DyldInfo.getBoundNames(Pointers);
  if (!Names)
    return createRejection(
        "cannot read the pointers in the data of the image: " +
        toString(Names.takeError()));

  // BOLT writes exception tables in the format of the C++ runtime.
  const DenseSet<uint64_t> Unknown = Unwind.findUnknownPersonalities(*Names);
  for (auto &BFI : BC->getBinaryFunctions()) {
    auto It = FunctionUnwindInfo.find(&BFI.second);
    if (It != FunctionUnwindInfo.end() && It->second.LSDA &&
        It->second.Personality && Unknown.count(It->second.Personality))
      skipFunction(BFI.second, SkipReason::UnknownPersonality);
  }
  return Error::success();
}

void MachORewriteInstance::limitPersonalities() {
  const auto &FunctionUnwindInfo = Unwind.getFunctionEntries();
  const SmallVector<uint64_t, MachOUnwindRewriter::MaxPersonalities>
      Personalities = Unwind.selectPersonalities();
  for (auto &BFI : BC->getBinaryFunctions()) {
    auto It = FunctionUnwindInfo.find(&BFI.second);
    if (It != FunctionUnwindInfo.end() && It->second.Personality &&
        !is_contained(Personalities, It->second.Personality))
      skipFunction(BFI.second, SkipReason::TooManyPersonalities);
  }
}

DenseSet<const BinaryFunction *>
MachORewriteInstance::findFunctionsWithUnreachedCode() const {
  DenseSet<const BinaryFunction *> Functions;
  for (const auto &BFI : BC->getBinaryFunctions()) {
    const BinaryFunction &Function = BFI.second;
    if (!Function.hasCFG() || Function.empty())
      continue;
    // The blocks that are reached, with the end of the execution of the
    // ones that it ends in.
    const NoReturnAnalysis::ReachedBlocksTy Reached =
        BC->getNoReturnAnalysis().findReachedBlocks(Function);
    // A trap that follows a call that does not return is not code that
    // something enters.
    auto isCode = [&](const MCInst &Inst) {
      return !BC->MIB->isPseudo(Inst) && !BC->MIB->isNoop(Inst) &&
             !BC->MIB->isBreakpoint(Inst);
    };
    for (const BinaryBasicBlock &BB : Function) {
      auto It = Reached.find(&BB);
      const BinaryBasicBlock::const_iterator Begin =
          It == Reached.end() ? BB.begin() : It->second.value_or(BB.end());
      if (std::none_of(Begin, BB.end(), isCode))
        continue;
      Functions.insert(&Function);
      break;
    }
  }
  return Functions;
}

/// Return true if the table of function starts of \p File has a start. The
/// table is read in the size that its load command gives: a reader that
/// continues to its end mark finds a start in what follows a table without
/// bytes.
static bool hasFunctionStarts(const object::MachOObjectFile &File) {
  for (const object::MachOObjectFile::LoadCommandInfo &LC :
       File.load_commands()) {
    if (LC.C.cmd != MachO::LC_FUNCTION_STARTS)
      continue;
    const MachO::linkedit_data_command Command =
        File.getLinkeditDataLoadCommand(LC);
    const StringRef Data = File.getData();
    if (Command.dataoff > Data.size() ||
        Command.datasize > Data.size() - Command.dataoff)
      return false;
    // The offset of the first function. The number 0 ends the table.
    const StringRef Table = Data.substr(Command.dataoff, Command.datasize);
    const char *Err = nullptr;
    const uint64_t First = decodeULEB128(Table.bytes_begin(), /*n=*/nullptr,
                                         Table.bytes_end(), &Err);
    return !Err && First;
  }
  return false;
}

DenseSet<const BinaryFunction *>
MachORewriteInstance::findFunctionsEnteredInside() const {
  DenseSet<const BinaryFunction *> Functions;
  auto addAll = [&]() {
    for (const auto &BFI : BC->getBinaryFunctions())
      Functions.insert(&BFI.second);
    return Functions;
  };
  auto getFunction = [&](uint64_t Address) {
    return BC->getBinaryFunctionContainingAddress(
        Address, /*CheckPastEnd=*/false, /*UseMaxSize=*/true);
  };
  auto addAddress = [&](uint64_t Address) {
    const BinaryFunction *Function = getFunction(Address);
    if (Function && Function->getAddress() != Address)
      Functions.insert(Function);
  };
  // Any address from \p Begin up to, but not including, \p End that is in a
  // function and is not its start.
  auto addRange = [&](uint64_t Begin, uint64_t End) {
    const auto &All = BC->getBinaryFunctions();
    auto It = All.upper_bound(Begin);
    if (It != All.begin())
      --It;
    for (; It != All.end() && It->first < End; ++It) {
      const BinaryFunction &Function = It->second;
      if (std::max(Function.getAddress() + 1, Begin) <
          std::min(Function.getAddress() + Function.getMaxSize(), End))
        Functions.insert(&Function);
    }
  };

  // An image without function starts does not show where its functions are. A
  // function without a symbol whose entry of the unwind table the linker merged
  // with the one before it is then code of the function before it.
  if (!hasFunctionStarts(*InputFile))
    return addAll();

  // The symbols at addresses in the code: other code of the image, another
  // image or the loader can enter the code there.
  for (const object::SymbolRef &Symbol : InputFile->symbols()) {
    const MachO::nlist_64 Entry =
        InputFile->getSymbol64TableEntry(Symbol.getRawDataRefImpl());
    if (!(Entry.n_type & MachO::N_STAB) &&
        (Entry.n_type & MachO::N_TYPE) == MachO::N_SECT)
      addAddress(Entry.n_value);
  }
  Error Err = Error::success();
  for (const object::ExportEntry &Export : InputFile->exports(Err)) {
    if (Export.flags() & MachO::EXPORT_SYMBOL_FLAGS_REEXPORT)
      continue;
    addAddress(ImageBase + Export.address());
    if (Export.flags() & MachO::EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER)
      addAddress(ImageBase + Export.other());
  }
  // The exported symbols were read before.
  consumeError(std::move(Err));
  if (BC->StartFunctionAddress)
    addAddress(*BC->StartFunctionAddress);

  for (const BinarySection &Section : BC->sections()) {
    if (!Section.hasSectionRef() || Section.isVirtual())
      continue;
    const StringRef Contents = Section.getContents();
    // The initializers that the loader calls, as offsets from the header.
    if ((InputFile->getSectionType(Section.getSectionRef()) &
         MachO::SECTION_TYPE) == MachO::S_INIT_FUNC_OFFSETS) {
      for (uint64_t Offset = 0; Offset + 4 <= Contents.size(); Offset += 4)
        addAddress(ImageBase +
                   support::endian::read32le(Contents.data() + Offset));
      continue;
    }
    // The sections with instructions: the ones that have nothing else, and
    // those of assembly sources that have data as well.
    if (!Section.canHaveInstructions())
      continue;
    // The evidence in the words of the code sections, whether they are in a
    // function or not. A word of data that decodes as one of these instructions
    // counts as one.
    const RawCodeHandler &RawCode = BC->getRawCodeHandler();
    const BinaryFunction *Current = nullptr;
    // Return true if \p Address is in the function of the word at \p PC.
    auto isInFunctionOf = [&](uint64_t PC, uint64_t Address) {
      if (!Current || PC < Current->getAddress() ||
          PC - Current->getAddress() >= Current->getMaxSize())
        Current = getFunction(PC);
      return Current && Address >= Current->getAddress() &&
             Address - Current->getAddress() < Current->getMaxSize();
    };
    // Instructions are at addresses that are multiples of 4, wherever the
    // section starts.
    for (uint64_t Offset =
             alignTo(Section.getAddress(), 4) - Section.getAddress();
         Offset + 4 <= Contents.size(); Offset += 4) {
      const uint64_t PC = Section.getAddress() + Offset;
      const uint32_t Word = support::endian::read32le(Contents.data() + Offset);

      // An address that the code forms: that of an instruction that has
      // it, that of an instruction that has its page and the addition
      // that follows it and replaces its register, and all of the page of
      // any other such instruction.
      if (const std::optional<RawCodeHandler::AddressInfo> Set =
              RawCode.matchAddress(Word, PC)) {
        if (!Set->isPage()) {
          addAddress(Set->Value);
          continue;
        }
        const std::optional<RawCodeHandler::AddImmediate> Add =
            Offset + 8 <= Contents.size()
                ? RawCode.matchAddImmediate(
                      support::endian::read32le(Contents.data() + Offset + 4))
                : std::nullopt;
        if (Add && Add->Rn == Set->Reg) {
          const uint64_t Address = Set->Value + Add->Imm;
          if (!Add->IsShifted && Add->Rd == Set->Reg) {
            addAddress(Address);
            continue;
          }
          // The page of an address that is computed from this one.
          const uint64_t Page = Address & ~(Set->Size - 1);
          addRange(Page, Page + Set->Size);
        }
        addRange(Set->Value, Set->Value + Set->Size);
        continue;
      }

      // Branches and calls from other code. The handler does not give the
      // destination of a branch that compares two registers or a register
      // and a number, which BOLT does not emit: it is the instruction that
      // is as many instructions away as the 9 bits from bit 5 on say.
      const RawCodeHandler::InstInfo Info = RawCode.classify(Word);
      std::optional<uint64_t> Target = Info.getDirectTarget(PC);
      if (Info.Kind == RawCodeHandler::InstKind::CompareAndBranch)
        Target = PC + SignExtend64<11>(uint64_t((Word >> 5) & 0x1ff) << 2);
      if (Target && !isInFunctionOf(PC, *Target))
        addAddress(*Target);
    }
  }

  // A landing pad in the code of another function than the one that the
  // exception table is for. The landing pads of a table that cannot be read
  // can be anywhere.
  DenseSet<uint64_t> Personalities;
  const bool AreTablesRead = Unwind.forEachInputLandingPad(
      [&](uint64_t Address, uint64_t LandingPad) {
        const BinaryFunction *Function = getFunction(LandingPad);
        if (Function && Function != getFunction(Address) &&
            Function->getAddress() != LandingPad)
          Functions.insert(Function);
      },
      Personalities);
  if (!AreTablesRead)
    return addAll();
  // The tables are in the format of the C++ runtime if their personality
  // routines read it. The routines of the functions that still have their
  // unwind information do, see checkPersonalities(). The others have to
  // be routines of the language runtimes.
  const DenseSet<uint64_t> Checked = Unwind.getPersonalitiesWithTables();
  DenseSet<uint64_t> Others;
  for (const uint64_t Pointer : Personalities)
    if (!Checked.count(Pointer))
      Others.insert(Pointer);
  if (!Others.empty()) {
    Expected<DenseMap<uint64_t, StringRef>> Names =
        DyldInfo.getBoundNames(Others);
    if (!Names) {
      consumeError(Names.takeError());
      return addAll();
    }
    for (const uint64_t Pointer : Others)
      if (!MachOUnwindRewriter::isCxxPersonalityName(Names->lookup(Pointer)))
        return addAll();
  }

  for (const auto &BFI : BC->getBinaryFunctions()) {
    const BinaryFunction &Function = BFI.second;
    if (Function.isMultiEntry() ||
        FunctionsWithInteriorPointers.count(&Function) ||
        FunctionsWithUnreachedCode.count(&Function)) {
      Functions.insert(&Function);
      continue;
    }
    // Words after the instructions of the function that are not padding.
    ErrorOr<BinarySection &> Section =
        BC->getSectionForAddress(Function.getAddress());
    if (!Section || Function.getMaxSize() <= Function.getSize())
      continue;
    const StringRef Contents = Section->getContents();
    const uint64_t Begin =
        alignTo(Function.getAddress() + Function.getSize(), 4) -
        Section->getAddress();
    const uint64_t End = std::min<uint64_t>(
        Function.getAddress() - Section->getAddress() + Function.getMaxSize(),
        Contents.size());
    if (Begin >= End)
      continue;
    // The whole words after the instructions.
    const ArrayRef<uint8_t> Rest(
        reinterpret_cast<const uint8_t *>(Contents.data()) + Begin,
        alignDown(End - Begin, 4));
    if (BC->getRawCodeHandler().getTrailingPadding(Rest).Size != Rest.size())
      Functions.insert(&Function);
  }
  return Functions;
}

Error MachORewriteInstance::limitUnwindInfo() {
  // An input without an unwind section still needs a legal segment layout.
  // It has no table capacity to budget, and its ordinary copies need none.

  MachOUnwindRewriter::TableBudget Budget(Unwind, NewSegmentAddress);
  const size_t NumFunctions = Budget.getNumFunctions();

  const uint64_t Size =
      Unwind.hasInputTable() ? Budget.getSize(NumFunctions) : 0;
  Expected<CodeSectionPlan> PlanOrErr = planCodeSections(Size);
  if (!PlanOrErr)
    return PlanOrErr.takeError();
  const CodeSectionPlan &Plan = *PlanOrErr;
  const uint64_t Capacity = Plan.UnwindCapacity;
  if (Size <= Capacity)
    return requireCodeSection(Plan);

  size_t NumFit = 0;
  if (Budget.getSize(0) > Capacity) {
    // No room for a table that differs from that of the input. New code
    // that follows all the code that the table describes has no unwind
    // information, which is right for the functions that have none.
    KeepsInputUnwindInfo = true;
  } else {
    NumFit = Budget.fit(Capacity);
  }
  ArrayRef<const BinaryFunction *> Functions = Budget.getFunctions();

  // The table has room for more new code if it does not describe the code of
  // the input that the new code replaces. Nothing unwinds from such code if it
  // is no longer executed: that is the input code of a redirected function that
  // nothing but its first instruction leads into, as far as the image shows.
  // The table of a file that has room for it describes the code that does not
  // run as well, for the sake of what BOLT cannot know about the program.
  std::optional<MachOUnwindRewriter::TableBudget> ReuseBudget;
  size_t NumReused = 0;
  size_t NumFitWithoutSection = 0;
  if (opts::MachOReuseUnwindEntries) {
    MachOUnwindRewriter::DeadCode Dead;
    Dead.EnteredInside = findFunctionsEnteredInside();
    // The bytes before the new code of the functions: a landing for each
    // of them at most, the code that calls the instrumentation runtime, and
    // the padding before the section.
    Dead.MaxFrontBytes = getMaxFrontBytes();
    ReuseBudget.emplace(Unwind, NewSegmentAddress, &Dead);
    size_t NumReuseFit = NumFunctions;
    if (ReuseBudget->getSize(NumFunctions) > Capacity)
      NumReuseFit = ReuseBudget->fit(Capacity);
    // Take the table without the dead entries only if more of the profile
    // gets new code that way, or more code.
    NumReused = ReuseBudget->getNumReused(NumReuseFit);
    if (NumReused &&
        ReuseBudget->getGain(NumReuseFit) > Budget.getGain(NumFit)) {
      // A gain is the gain of functions, and fit() returns a number of
      // functions other than 0 only if the table has room for them.
      assert(ReuseBudget->getSize(NumReuseFit) <= Capacity &&
             "no room for the unwind table of the functions that fit");
      // New code needs a section, or the permission to do without one. A
      // run that emits no code does not fail for the lack of it.
      if (!canEmitCode()) {
        NumFitWithoutSection = NumReuseFit;
      } else {
        Functions = ReuseBudget->getFunctions();
        NumFit = NumReuseFit;
        KeepsInputUnwindInfo = false;
        Unwind.reuseDeadEntries(ReuseBudget->getDeadIfEmitted());
      }
    }
  }

  if (NumFit < NumFunctions) {
    BC->outs() << "BOLT-INFO: the unwind table has room for the new code of "
               << NumFit << " out of " << NumFunctions
               << " functions that have unwind information";
    Expected<std::optional<std::string>> Option = getHeaderPadForAll(Plan);
    if (!Option)
      return Option.takeError();
    if (*Option)
      BC->outs() << ". Link the input with " << **Option
                 << " for a table that describes all of them";
    BC->outs() << '\n';
  }
  if (opts::MachOReuseUnwindEntries &&
      !MachOUnwindRewriter::canBoundNewCode(*BC))
    BC->outs() << "BOLT-INFO: the unwind table keeps the entries of moved "
                  "functions: it reuses none with --align-blocks, "
                  "--preserve-blocks-alignment or --hot-functions-at-end\n";
  if (Unwind.reusesDeadEntries())
    BC->outs() << "BOLT-INFO: the plan of the unwind table reuses the table "
                  "entries of "
               << NumReused
               << " moved functions: BOLT expects their original code not to "
                  "run\n";
  if (NumFitWithoutSection)
    BC->outs() << "BOLT-INFO: the unwind table has room for the new code of "
               << NumFitWithoutSection
               << " functions if it reuses the table entries of moved "
                  "functions, but the load commands have no room for the "
                  "section of the new code. --macho-allow-sectionless emits "
                  "it without a section\n";
  for (const BinaryFunction *Function : Functions.drop_front(NumFit))
    skipFunction(const_cast<BinaryFunction &>(*Function),
                 SkipReason::NoRoomInUnwindTable);

  removeSkippedFromOutput();
  return requireCodeSection(Plan);
}

Expected<std::string>
MachORewriteInstance::buildLinkedUnwindInfo(BankRanges Banks) const {
  std::vector<UnwindRange> Hooks;
  for (const HookUnwindRange &R : HookUnwind)
    Hooks.push_back({R.Entry.Address, R.End, R.Entry});
  return Unwind.buildLinkedUnwindInfo(*Linker, Hooks, NewSegmentAddress, Banks);
}

} // namespace bolt
} // namespace llvm
