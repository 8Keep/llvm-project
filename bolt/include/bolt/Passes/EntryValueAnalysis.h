//===- bolt/Passes/EntryValueAnalysis.h - Values at entries -----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Determines what the code of an image does with the value that a register has
// when the code is entered.
//
// BOLT changes what some registers hold at a few points: the instructions for a
// jump table leave other values in the two registers that compute the
// destination, and a long-jump stub, which BOLT inserts for a branch that does
// not reach its target, loads the address of the target into a register. Code
// that a compiler generated does not read these registers at such a point. Code
// from an assembly source can, for example a function that calls a private
// helper which leaves a register alone and then keeps using the register. To
// find out whether a value is read, the analysis follows the code that a call
// or a branch leads to in the bytes of the input, whether BOLT emits that code
// or not.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_PASSES_ENTRY_VALUE_ANALYSIS_H
#define BOLT_PASSES_ENTRY_VALUE_ANALYSIS_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/MC/MCRegister.h"
#include <cstdint>
#include <utility>

namespace llvm {
namespace bolt {

class BinaryContext;

/// The destinations of the branches of the input that take their destination
/// from a jump table, as far as they are known.
class JumpTableTargets {
public:
  virtual ~JumpTableTargets() = default;

  /// Return false if the branch at \p Address is not known to use a jump table.
  /// Otherwise set \p Targets to its possible destinations, or to an empty list
  /// if they are not known.
  virtual bool getBranchTargets(uint64_t Address,
                                ArrayRef<uint64_t> &Targets) const = 0;

  /// Return true if the instruction at \p Address sets the address that the
  /// entries of a jump table are relative to.
  virtual bool isTableBase(uint64_t Address) const = 0;
};

class EntryValueAnalysis {
public:
  /// The fate of the value that a register has at an address when the code
  /// there is executed.
  enum class Fate : uint8_t {
    /// An instruction can read the value.
    Read,
    /// The register gets another value before the code returns to its caller
    /// or passes control to code that cannot be followed.
    Written,
    /// No instruction reads the value, and the register can still have it
    /// when the code returns.
    Survives
  };

  /// \p JumpTables gives the destinations of a branch that takes its
  /// destination from a jump table, and the instructions that set the address
  /// that the entries of a table are relative to. \p SystemCallNumberReg is the
  /// register that holds the number of a system call on the operating system of
  /// the input: a system call reads it and the registers that pass arguments.
  EntryValueAnalysis(BinaryContext &BC, const JumpTableTargets &JumpTables,
                     MCPhysReg SystemCallNumberReg);

  /// Return what the code at \p Address of the input does with the value that
  /// \p Reg has when it is entered: the code itself and the code that it
  /// calls or branches to directly. Code that is not known to consist of
  /// instructions can read the value.
  ///
  /// A branch to an address that the code computed is followed if it is the
  /// branch of a jump table that is known, to the destinations that the entries
  /// of the table give, or if it goes to an address that the instructions right
  /// before it set, like the code that a linker inserts for a branch that does
  /// not reach its target. A call to an address that the instructions right
  /// before it set is followed too.
  ///
  /// Two kinds of code are assumed to follow the rules for calls, by which a
  /// function can read a register that passes an argument and leaves the value
  /// of another register alone: a function that is called through a pointer or
  /// that is in another image, and the destination of a branch to a pointer
  /// that the code got from its caller or loaded from memory with an offset
  /// that is not in a register. A register that functions preserve counts as
  /// one that passes an argument to such code: there are calling conventions
  /// that pass a context in one.
  ///
  /// Everything else that cannot be followed can read the value: any other
  /// branch to an address that the code computed, a return after the code
  /// changed its return address in the link register, code that forms an
  /// address inside a function, a call that is nested too deeply, code of which
  /// too many instructions were examined, a store of a register that functions
  /// preserve, even where a function saves it, and the landing pads of code
  /// that has them if the register is one that functions preserve.
  ///
  /// Results that were found without reaching a limit are cached for later
  /// queries, so a limit can be reached for one query and not for a later one.
  /// A limit only ever makes the result "can read".
  Fate getFate(uint64_t Address, MCPhysReg Reg);

private:
  struct Query {
    /// The number of instructions that can still be examined.
    unsigned Budget;
    /// True if a limit ended the search.
    bool HitLimit{false};
  };

  struct Result {
    Fate Value;
    /// True if the result depends on what was assumed about code that is still
    /// being examined higher in the recursion: it does not hold in general.
    bool IsTentative{false};
  };

  Result compute(uint64_t Address, MCPhysReg Reg, unsigned Depth, Query &Q);

  BinaryContext &BC;
  const JumpTableTargets &JumpTables;

  /// Registers that pass arguments to a function.
  BitVector ArgumentRegs;
  /// Registers that a function preserves for its caller.
  BitVector CalleeSavedRegs;
  /// Registers that a system call reads.
  BitVector SystemCallRegs;

  using KeyTy = std::pair<uint64_t, unsigned>;
  /// The results of the queries so far.
  DenseMap<KeyTy, Fate> Answers;
  /// Results that were found without reaching a limit: they hold in general.
  DenseMap<KeyTy, Fate> Cache;
  DenseSet<KeyTy> InProgress;
};

} // namespace bolt
} // namespace llvm

#endif
