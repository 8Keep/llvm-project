//===- bolt/Passes/MoveSafety.h - Functions that cannot move ----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// When code is moved without relocations (CodeMovementMode::EntryRedirect), a
// function is emitted at a new address only if BOLT finds no reference to its
// code that it does not update, and BOLT can write what the new code needs. The
// functions of this file search the code and the data of the image for such
// obstacles. They change no function: the rewriter decides which functions are
// skipped and reports the reasons to the user.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_PASSES_MOVE_SAFETY_H
#define BOLT_PASSES_MOVE_SAFETY_H

#include "llvm/ADT/DenseSet.h"
#include "llvm/Support/Error.h"
#include <cstdint>
#include <optional>

namespace llvm {
namespace bolt {

class BinaryContext;
class BinaryFunction;
class BinarySection;

/// Return the functions with a pointer in the data of the image to an address
/// inside them, other than their start. The program can compare such a pointer
/// with the address that a call in the function returns to, or branch to it, so
/// the function has to be skipped.
DenseSet<const BinaryFunction *>
findFunctionsWithInteriorPointers(const BinaryContext &BC);

/// Return the code sections whose functions have to be skipped because the
/// image has the address of the end of the section: a program that takes the
/// bounds of a section from the linker expects the functions of the section
/// between them. The address counts if a pointer in the data of the image has
/// it, or if the code forms it: with `adr`, or with `adrp` and an `add` of an
/// immediate to the register of the `adrp` among the four instructions that
/// follow it. The address of the start of a section is no evidence: the first
/// function of the section has it. A section can be in the result only if it
/// has a function that is not ignored, and \p MainSection cannot: the rewriter
/// passes the section that normally has most functions of an image, which would
/// all be skipped. The search for the address is not limited to the code of
/// these sections.
DenseSet<const BinarySection *>
findSectionsWithAddressOfEnd(const BinaryContext &BC,
                             const BinarySection *MainSection);

/// A property of the bytes of a function that keeps BOLT from emitting the
/// function at another address.
enum class MoveObstacle : uint8_t {
  /// The function has no bytes or a size that is not a multiple of 4 bytes.
  NoInstructions,
  /// Nothing shows that the bytes are instructions, and something suggests that
  /// they are not: zero bytes at their end that are not padding, or a word that
  /// is a `udf` instruction.
  NotInstructions,
  /// An instruction that BOLT does not support.
  UnsupportedInstruction,
  /// A debugger trap, after which a debugger can continue: BOLT treats a trap
  /// as the end of the code that leads to it.
  DebuggerTrap,
  /// A call to an address inside the function other than its entry, which gives
  /// the code the address of the instruction that follows the call.
  InternalCall,
  /// A PC-relative address with the zero register as its destination.
  PCRelativeAddressWithoutDestination,
  /// A PC-relative load with the zero register as its destination.
  PCRelativeLoadWithoutDestination,
  /// A PC-relative load to a register that cannot hold an address, of a value
  /// that is not a constant.
  PCRelativeLoadOfVariable,
  /// Such a load of a constant in a function that is too large for the
  /// instruction to reach a copy of the constant after the new code.
  PCRelativeLoadInLargeFunction,
  /// A branch to the padding that follows the function.
  BranchToPadding,
  /// A branch to an address that is not in a section of code.
  BranchToNoCode,
};

/// Return the obstacle that keeps the code of \p Function from being emitted at
/// another address, if there is one: an instruction that does not do the same
/// at another address and that BOLT does not replace, or bytes that may not be
/// instructions. The check uses the bytes of the input and runs before the
/// function is disassembled. \p HasUnwindInfo says whether the file has unwind
/// information for the function, which is evidence that its bytes are
/// instructions.
std::optional<MoveObstacle> checkFunctionBytes(const BinaryFunction &Function,
                                               bool HasUnwindInfo);

/// Make sure that execution does not continue past the last instruction of
/// \p Function: after a call, add a branch to what follows the function in
/// the input. Return false if execution can continue past the function in
/// another way. The blocks of \p Function are the ones that were built from
/// its code; it is an error if they do not end the way the code does.
Expected<bool> addContinuation(BinaryFunction &Function);

} // namespace bolt
} // namespace llvm

#endif
