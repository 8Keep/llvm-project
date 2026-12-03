//===- bolt/Passes/InstructionRuns.h - Words that can be code ---*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Enumerates the words to read for the analyses that read the code of an input
// word by word, without disassembling it. When code is moved without
// relocations (CodeMovementMode::EntryRedirect), such an analysis looks for
// uses of the code that BOLT moves by the other code of the image, and BOLT
// assumes that a use that the analysis does not find does not exist.
//
// An analysis that tracks the address that an instruction puts into a
// register through the instructions that follow reads every function by
// itself, and the code at the target of a branch to an address in its word,
// as the continuation of the instructions before the branch, so that it is
// read with what these leave in the registers (forEachBranchContinuation()).
// A register that keeps an address over more than one branch, or from a
// function to code that the function does not branch to, is not followed.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_PASSES_INSTRUCTION_RUNS_H
#define BOLT_PASSES_INSTRUCTION_RUNS_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include <cstdint>

namespace llvm {
namespace bolt {

class BinaryContext;

/// A callback that takes the code at the target of a branch, \p TargetCode at
/// \p TargetAddress, and the code that is executed before it if the
/// branch is taken: the instructions before the branch and the branch,
/// \p BranchCode at \p BranchCodeAddress.
using BranchContinuationCallback =
    function_ref<void(ArrayRef<uint8_t> BranchCode, uint64_t BranchCodeAddress,
                      ArrayRef<uint8_t> TargetCode, uint64_t TargetAddress)>;

/// Call \p Scan for the branches in the words of the input sections of
/// \p BC that can have instructions, for an analysis that tracks the address
/// that an instruction puts into a register through the instructions that
/// follow (RawCodeHandler::NumInstructionsWithAddress): the register can
/// have the address at the target of a branch.
///
/// A branch qualifies if it is an unconditional or a conditional branch with
/// its target in its word, the target is a word of these sections other than
/// the one after the branch, and one of the instructions before the branch can
/// leave an address that a register still has at the target (`adr`, `adrp`, an
/// addition of a number to a register). \p Scan gets
///  - the instructions before the branch, as many as can take part in
///    such an address, and the branch;
///  - the words at the target for as long as a register can have the
///    address, up to and including a word that ends the execution
///    (RawCodeHandler::InstInfo::isEndOfExecution()), and not across the end
///    of the words of a section.
/// A branch that compares a register with a register or with a number in one
/// instruction has no target that is known here; `cbz`, `cbnz`, `tbz` and
/// `tbnz` count as conditional branches.
void forEachBranchContinuation(const BinaryContext &BC,
                               BranchContinuationCallback Scan);

} // namespace bolt
} // namespace llvm

#endif
