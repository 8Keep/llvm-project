//===- bolt/Passes/FarStubSafety.h - Safety of far stubs --------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Determines for which functions a branch may go through a stub that changes a
// register, when code is moved without relocations
// (CodeMovementMode::EntryRedirect).
//
// A branch that does not reach its target goes through a stub that loads the
// address of the target into x16, like the stubs that a linker inserts
// (LongJmpPass). A linker keeps the code of one object file together. BOLT does
// not: it separates a function from code of the same assembly source that it
// branches to, and such code can pass a value in x16. A function for which that
// cannot be ruled out has to be skipped.
//
// The analysis follows the branches and calls to an address in the instruction.
// The caller chooses what is assumed about the code that a branch or a call
// through a register goes to (IndirectTargets).
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_PASSES_FAR_STUB_SAFETY_H
#define BOLT_PASSES_FAR_STUB_SAFETY_H

#include "bolt/Core/RawCodeHandler.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/MC/MCRegister.h"
#include <cstdint>
#include <utility>
#include <vector>

namespace llvm {
namespace bolt {

class BinaryContext;
class BinaryFunction;

class FarStubSafety {
public:
  /// The assumption about what the code that a branch or a call through a
  /// register goes to does with the value of x16. The analysis does not follow
  /// such a branch or call.
  enum class IndirectTargets : uint8_t {
    /// The code follows the rules for calls, by which a linker may change x16
    /// on any branch between functions: it does not read the register. That
    /// holds for the code that compilers generate. An assembly source can pass
    /// a value in x16 to code that it reaches through a register.
    KeepCallRules,
    /// The code that a branch through a register goes to can read x16. A return
    /// through the link register is not such a branch. The code that a call
    /// through a register goes to follows the rules for calls.
    BranchTargetsMayRead,
    /// The code that a branch or a call through a register goes to can
    /// read x16.
    AllMayRead,
  };

  /// \p SystemCallNumberReg is the register that holds the number of a system
  /// call on the operating system of the input. A system call reads it.
  FarStubSafety(BinaryContext &BC, IndirectTargets Targets,
                MCPhysReg SystemCallNumberReg);

  /// Return true if a branch between the code of the input and new code
  /// that starts at \p NewCodeAddress and has \p MaxNewCodeSize bytes at
  /// most can be too far for its encoding.
  bool mayNeedFarStubs(uint64_t NewCodeAddress, uint64_t MaxNewCodeSize) const;

  /// Return a generous upper bound of the size of the new code of
  /// \p Function, which has a control flow graph, if its branches and calls
  /// reach their targets.
  static uint64_t getMaxNewCodeSize(const BinaryFunction &Function);

  /// Return an upper bound of the size of the new code of \p Function,
  /// which has a control flow graph, wherever the new code and the targets
  /// of its branches and calls are: a call that does not reach its target
  /// takes three instructions, a branch that does not reach its target goes
  /// through a stub of three, a block can end in a branch that the input
  /// does not have, and a block can be aligned.
  static uint64_t getMaxNewCodeSizeWithStubs(const BinaryFunction &Function);

  /// The code that makes a stub in a function unsafe: it can read a value
  /// of x16 that the stub changes.
  enum class ScratchRegReader : uint8_t {
    /// Code that the function branches to can read the x16 that the function
    /// is entered with.
    BranchTarget,
    /// A caller of the function can read x16 after the call.
    Caller,
  };

  /// Return the functions of the output for which a branch through a stub
  /// that changes x16 is not safe, with the code that can read the register.
  std::vector<std::pair<BinaryFunction *, ScratchRegReader>>
  findUnsafeFarBranches();

  /// A summary of what the code of the input does from an address on with the
  /// value that x16 has there.
  struct ScratchRegSummary {
    /// True if the code can read the value.
    bool ReadsEntryValue{false};
    /// The address of an instruction that reads the value, if it is known.
    uint64_t ReadAddress{0};
    /// The addresses outside of its function that the code can branch to or
    /// call while the register has the value.
    SmallVector<uint64_t, 2> Targets;
  };

  /// Return the summary of the code of the input at \p Address.
  const ScratchRegSummary &getScratchRegSummary(uint64_t Address);

  /// Return true if the code at \p Address writes x16 before it reads the
  /// register, calls, returns or branches in any other way than with an
  /// unconditional branch to an address in the instruction. Such a branch
  /// is followed, as in a thunk of the linker or in an import stub that
  /// ends in a branch to another one. The search ends without a result
  /// after 32 instructions.
  bool writesScratchRegFirst(uint64_t Address);

private:
  /// Return the target's classification of the instruction \p Word and of its
  /// use of x16.
  RawCodeHandler::InstInfo classify(uint32_t Word) const {
    return RawCode.classify(Word, ScratchRegEncoding);
  }

  /// Return 1 if the instruction \p Word at \p Address can read x16, 2 if it
  /// writes the register without reading it, and 0 otherwise. \p Info is the
  /// result of classify() for the word.
  unsigned getScratchRegUse(uint32_t Word, RawCodeHandler::InstInfo Info,
                            uint64_t Address) const {
    // A system call reads the register that holds its number.
    if (Info.Kind == RawCodeHandler::InstKind::SystemCall &&
        SystemCallReadsScratchReg)
      return 1;
    // An instruction that does not name the register does not use it, except
    // for the ones that sign or check x17 with x16 and the one that makes the
    // instruction after it check the return address with x16. The target
    // identifies the words that these can be.
    if (!Info.MayUseQueriedReg)
      return 0;
    return decodeScratchRegUse(Word, Address);
  }

  /// The same for an instruction that has to be decoded to decide, or that
  /// makes the instruction after it read the register.
  unsigned decodeScratchRegUse(uint32_t Word, uint64_t Address) const;

  BinaryContext &BC;

  const RawCodeHandler &RawCode;

  /// The number of x16 in instruction words.
  const unsigned ScratchRegEncoding;

  /// The number of the link register in instruction words.
  const unsigned LinkRegEncoding;

  const IndirectTargets Targets;

  /// True if x16 is the register that holds the number of a system call.
  const bool SystemCallReadsScratchReg;

  DenseMap<uint64_t, ScratchRegSummary> ScratchRegSummaries;

  DenseMap<uint64_t, bool> ScratchRegWriters;
};

} // namespace bolt
} // namespace llvm

#endif
