//===- bolt/Passes/MoveSafety.h - Functions that cannot move ----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Check the original bytes before attempting to move code without relocations.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_PASSES_MOVE_SAFETY_H
#define BOLT_PASSES_MOVE_SAFETY_H

#include "llvm/ADT/DenseSet.h"
#include <cstdint>
#include <optional>

namespace llvm {
namespace bolt {

class BinaryContext;
class BinaryFunction;

/// Return the functions with a pointer in the data of the image to an address
/// inside them, other than their start. The program can compare such a pointer
/// with the address that a call in the function returns to, or branch to it, so
/// the function has to be skipped.
DenseSet<const BinaryFunction *>
findFunctionsWithInteriorPointers(const BinaryContext &BC);

/// A property of the bytes of a function that keeps BOLT from emitting the
/// function at another address.
enum class MoveObstacle : uint8_t {
  /// The function has no bytes or a size that is not a multiple of 4 bytes.
  NoInstructions,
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
  /// A branch to the padding that follows the function.
  BranchToPadding,
  /// A branch to an address that is not in a section of code.
  BranchToNoCode,
};

/// Return the obstacle that keeps the code of \p Function from being emitted at
/// another address, if there is one: an instruction that does not do the same
/// at another address and that BOLT does not replace, or bytes that may not be
/// instructions. The check uses the bytes of the input and runs before the
/// function is disassembled.
std::optional<MoveObstacle> checkFunctionBytes(const BinaryFunction &Function);

} // namespace bolt
} // namespace llvm

#endif
