//===- bolt/Passes/MoveSafety.cpp - Functions that cannot move ------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "bolt/Passes/MoveSafety.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Core/MCPlusBuilder.h"
#include "bolt/Utils/CommandLineOpts.h"
#include "llvm/Support/Endian.h"

namespace llvm {
namespace bolt {

using InstKind = RawCodeHandler::InstKind;

DenseSet<const BinaryFunction *>
findFunctionsWithInteriorPointers(const BinaryContext &BC) {
  DenseSet<const BinaryFunction *> Functions;
  for (const uint64_t Value : BC.getCodeEvidence().getPointersIntoCode()) {
    const BinaryFunction *Function =
        BC.getBinaryFunctionContainingAddress(Value, /*CheckPastEnd=*/false,
                                              /*UseMaxSize=*/true);
    if (Function && Function->getAddress() != Value)
      Functions.insert(Function);
  }
  return Functions;
}

DenseSet<const BinarySection *>
findSectionsWithAddressOfEnd(const BinaryContext &BC,
                             const BinarySection *MainSection) {
  // The sections that have a function that is not ignored, by the address
  // of their end.
  DenseMap<uint64_t, const BinarySection *> Ends;
  for (const auto &BFI : BC.getBinaryFunctions()) {
    const BinaryFunction &Function = BFI.second;
    const BinarySection *Section = Function.getOriginSection();
    if (!Function.isIgnored() && Section && Section != MainSection)
      Ends.try_emplace(Section->getEndAddress(), Section);
  }
  DenseSet<const BinarySection *> Sections;
  if (Ends.empty())
    return Sections;

  // \p Address is the address of the instruction that completes \p Value,
  // or 0 for a pointer in data.
  auto addAddress = [&](uint64_t Value, uint64_t Address) {
    auto It = Ends.find(Value);
    if (It == Ends.end() || !Sections.insert(It->second).second)
      return;
    if (opts::Verbosity < 2)
      return;
    if (Address)
      BC.outs() << "BOLT-INFO: the code at 0x" << Twine::utohexstr(Address)
                << " forms";
    else
      BC.outs() << "BOLT-INFO: a pointer in data has";
    BC.outs() << " the address of the end of the section "
              << It->second->getName() << '\n';
  };

  for (const uint64_t Value : BC.getCodeEvidence().getPointersToCodeEnds())
    addAddress(Value, 0);

  const RawCodeHandler &RawCode = BC.getRawCodeHandler();
  // The address of a page that an instruction computed, and the offset in
  // the function from which on an addition no longer counts for it.
  struct PageTy {
    uint64_t Address;
    uint64_t EndOffset;
  };
  for (const auto &BFI : BC.getBinaryFunctions()) {
    const BinaryFunction &Function = BFI.second;
    ErrorOr<ArrayRef<uint8_t>> Data = Function.getData();
    if (!Data)
      continue;

    // The pages that the last instructions of their kind computed, by
    // register. Whether a register still has its page at an addition is not
    // checked: the only effect of a finding is that functions are skipped.
    DenseMap<unsigned, PageTy> Pages;
    for (uint64_t Offset = 0; Offset + 4 <= Function.getSize(); Offset += 4) {
      const uint32_t Insn = support::endian::read32le(Data->data() + Offset);
      const uint64_t Address = Function.getAddress() + Offset;
      if (const std::optional<RawCodeHandler::AddressInfo> Set =
              RawCode.matchAddress(Insn, Address)) {
        // An instruction can name the zero register for the page. The
        // same number stands for the stack pointer in an addition.
        if (!Set->isPage())
          addAddress(Set->Value, Address);
        else if (Set->Reg != RawCodeHandler::NoRegister)
          Pages[Set->Reg] = {
              Set->Value,
              Offset + 4 * (RawCodeHandler::NumInstructionsWithAddress + 1)};
      } else if (const std::optional<RawCodeHandler::AddImmediate> Add =
                     RawCode.matchAddImmediate(Insn)) {
        // An instruction that adds the rest of an address to its page.
        const auto Page = Pages.find(Add->Rn);
        if (Page != Pages.end() && Offset < Page->second.EndOffset)
          addAddress(Page->second.Address + Add->Imm, Address);
      }
    }
  }
  return Sections;
}

std::optional<MoveObstacle> checkFunctionBytes(const BinaryFunction &Function,
                                               bool HasUnwindInfo) {
  const BinaryContext &BC = Function.getBinaryContext();
  ErrorOr<ArrayRef<uint8_t>> Data = Function.getData();
  if (!Data || Function.getSize() == 0 || Function.getSize() % 4)
    return MoveObstacle::NoInstructions;

  // Zeros that follow the code of a function are padding if the next symbol
  // is at an address that needs them.
  const RawCodeHandler &RawCode = BC.getRawCodeHandler();
  const uint64_t NumZeros = RawCode.getTrailingPadding(*Data).NumZeroBytes;
  if (!HasUnwindInfo && NumZeros &&
      NumZeros >= (1ULL << llvm::countr_zero(Function.getAddress() +
                                             Function.getMaxSize())))
    return MoveObstacle::NotInstructions;

  for (uint64_t Offset = 0; Offset < Function.getSize(); Offset += 4) {
    const uint32_t Insn = support::endian::read32le(Data->data() + Offset);
    const RawCodeHandler::InstInfo Info = RawCode.classify(Insn);
    const uint64_t Address = Function.getAddress() + Offset;

    // The encodings of small numbers are instructions that are not defined
    // to have an effect. Code does not contain them.
    if (!HasUnwindInfo && Info.Kind == InstKind::Undefined)
      return MoveObstacle::NotInstructions;

    // A conditional branch with a hint for the branch predictor, and the
    // branches that compare two registers or a register and a number.
    if (Info.Kind == InstKind::HintedConditionalBranch ||
        Info.Kind == InstKind::CompareAndBranch)
      return MoveObstacle::UnsupportedInstruction;

    // BOLT treats a trap as the end of the code that leads to it.
    if (Info.Kind == InstKind::DebuggerTrap)
      return MoveObstacle::DebuggerTrap;

    const auto Target = Info.getDirectTarget(Address);
    // A call to an address in the function other than its entry is a way to get
    // the address of the instruction that follows the call. The code can use it
    // to compute other addresses of the input.
    if (Info.Kind == InstKind::Call && *Target != Function.getAddress() &&
        Function.containsAddress(*Target))
      return MoveObstacle::InternalCall;
    // `adr` and `adrp` with the zero register as the destination have no
    // effect, and compilers do not generate them. An `adr` becomes two
    // instructions that reach its address from anywhere, and the second
    // one, which adds to the register of the first one, cannot name that
    // register: its encoding stands for the stack pointer there.
    if (Info.Kind == InstKind::Address &&
        RawCode.matchAddress(Insn, Address)->Reg == RawCodeHandler::NoRegister)
      return MoveObstacle::PCRelativeAddressWithoutDestination;
    if (Info.Kind == InstKind::PCRelativeLoad) {
      // A PC-relative load. If it writes a general-purpose register, which can
      // hold the address, it is replaced with a sequence that reaches the same
      // address from anywhere. Otherwise the new code loads a copy of the
      // value, which requires the value to be a constant.
      using DestKind = RawCodeHandler::PCRelativeLoad::DestKind;
      const RawCodeHandler::PCRelativeLoad Load =
          *RawCode.matchPCRelativeLoad(Insn, Address);
      // No register can hold the address of a load that has the zero
      // register as its destination.
      if (Load.Dest == DestKind::ZeroRegister)
        return MoveObstacle::PCRelativeLoadWithoutDestination;
      if (Load.Dest == DestKind::Undefined)
        return MoveObstacle::NoInstructions;
      if (Load.Dest == DestKind::DataRegister) {
        ErrorOr<const BinarySection &> Section =
            BC.getSectionForAddress(Load.Address);
        if (!Section || Section->isWritable() || Section->isVirtual() ||
            Load.Address + Load.Size > Section->getEndAddress())
          return MoveObstacle::PCRelativeLoadOfVariable;
        // The copy is emitted after the code and has to be in the range of the
        // instruction. The new code can be larger than the code of the input:
        // it has two instructions for one that computes a PC-relative address.
        // A quarter of the range is the limit.
        if (Function.getSize() >= RawCode.getPCRelativeLoadRange() / 4)
          return MoveObstacle::PCRelativeLoadInLargeFunction;
      }
    }

    // A branch into the padding that follows the function. The disassembler
    // treats a branch to the end of a function as one that is never executed,
    // and the new code of a function does not have the padding: such a function
    // is skipped.
    if (Target && *Target >= Function.getAddress() + Function.getSize() &&
        *Target < Function.getAddress() + Function.getMaxSize())
      return MoveObstacle::BranchToPadding;
    if (!Target || Function.containsAddress(*Target))
      continue;
    ErrorOr<const BinarySection &> Section = BC.getSectionForAddress(*Target);
    if (!Section || !Section->isText())
      return MoveObstacle::BranchToNoCode;
  }
  return std::nullopt;
}

Expected<bool> addContinuation(BinaryFunction &Function) {
  BinaryContext &BC = Function.getBinaryContext();
  // The last instruction of the function in the input. The blocks of the
  // function can be in another order by now.
  ErrorOr<ArrayRef<uint8_t>> Data = Function.getData();
  if (!Data || Function.getSize() < 4)
    return false;
  const uint64_t LastOffset = Function.getSize() - 4;
  const RawCodeHandler::InstInfo Info = BC.getRawCodeHandler().classify(
      support::endian::read32le(Data->data() + LastOffset));
  if (Info.isEndOfExecution())
    return true;

  // Where execution continues past the function without a call, the next
  // instruction can expect the value of any register to be what it is. A branch
  // to it that needs a long-jump stub changes a register.
  if (!Info.isCall())
    return false;

  // The call ends a block that nothing follows.
  BinaryBasicBlock *BB = Function.getBasicBlockContainingOffset(LastOffset);
  const MCInst *LastInst =
      BB && BB->succ_size() == 0 ? BB->getLastNonPseudoInstr() : nullptr;
  if (!LastInst || BC.MIB->isBranch(*LastInst) || BC.MIB->isReturn(*LastInst) ||
      BC.MIB->isTailCall(*LastInst))
    return createStringError(errc::invalid_argument,
                             "internal error: the code of " +
                                 Function.getPrintName() +
                                 " ends in a call, and its last block does "
                                 "not");

  // Execution continues with what follows the function in the input. This
  // is also where a call returns to that is the last instruction of the
  // function, unless its callee does not return, which is not known.
  const uint64_t Address = Function.getAddress() + Function.getSize();
  const BinaryFunction *Next = BC.getBinaryFunctionAtAddress(Address);
  BB->addTailCallInstruction(
      Next ? Next->getSymbol() : BC.getOrCreateGlobalSymbol(Address, "FUNCat"));
  return true;
}

} // namespace bolt
} // namespace llvm
