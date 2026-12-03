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
#include "bolt/Core/RawCodeHandler.h"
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

std::optional<MoveObstacle> checkFunctionBytes(const BinaryFunction &Function) {
  const BinaryContext &BC = Function.getBinaryContext();
  ErrorOr<ArrayRef<uint8_t>> Data = Function.getData();
  if (!Data || Function.getSize() == 0 || Function.getSize() % 4)
    return MoveObstacle::NoInstructions;

  const RawCodeHandler &RawCode = BC.getRawCodeHandler();

  for (uint64_t Offset = 0; Offset < Function.getSize(); Offset += 4) {
    const uint32_t Insn = support::endian::read32le(Data->data() + Offset);
    const RawCodeHandler::InstInfo Info = RawCode.classify(Insn);
    const uint64_t Address = Function.getAddress() + Offset;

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
    // Loads relative to the input code cannot yet run at a new address.
    if (Info.Kind == InstKind::PCRelativeLoad)
      return MoveObstacle::UnsupportedInstruction;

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

} // namespace bolt
} // namespace llvm
