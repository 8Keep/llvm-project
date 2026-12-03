//===- bolt/Passes/JumpTableBoundsAnalysis.h - Jump table sizes -*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Finds the jump tables of AArch64 code that has no relocations, and how
// many entries they have.
//
// The compiler turns a switch statement into a branch to an address that it
// computes from an entry of a table (AArch64AsmPrinter::LowerJumpTableDest):
//
//   adrp  xTable, Table@PAGE
//   add   xTable, xTable, Table@PAGEOFF
//   ...
//   adr   xDest, Base
//   ldrb  wScratch, [xTable, xIndex]
//   add   xDest, xDest, xScratch, lsl #2
//   br    xDest
//
// An entry is the distance of a destination from Base: an unsigned number of
// instructions in 1 or 2 bytes, or a signed number of bytes in 4 bytes. The
// table is read-only data. Nothing in the file says where it is, how many
// entries it has, or that it refers to the code.
//
// A function that branches this way can be emitted at a new address only if all
// the destinations are known. Its new code uses a new table, which is emitted
// with it. The table of the input is not changed: the original code of the
// function, which also stays at its address, keeps using it.
//
// The analysis runs before the control flow graphs are built, as the graph
// of a function has an edge for every entry of its tables. It looks for the
// instructions above, for the address of the table and for a limit of the
// index, and it reads the entries: up to the limit or, without one, up to the
// next address that is taken for the address of a table, the end of the
// section, or a value that cannot be an entry. Where it cannot follow the
// flow of control, it assumes the simplest one: what it finds has to be
// checked on the control flow graph of a function before the function is
// emitted with a table of its own.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_PASSES_JUMP_TABLE_BOUNDS_ANALYSIS_H
#define BOLT_PASSES_JUMP_TABLE_BOUNDS_ANALYSIS_H

#include "bolt/Core/BinaryBasicBlock.h"
#include "bolt/Core/MCPlusBuilder.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/StringRef.h"
#include <cstdint>
#include <optional>
#include <vector>

namespace llvm {
namespace bolt {

class BinaryContext;
class BinaryFunction;

class JumpTableBoundsAnalysis {
public:
  explicit JumpTableBoundsAnalysis(BinaryContext &BC) : BC(BC) {}

  /// Find the jump tables that the functions of the image use, and read the
  /// tables of the functions that are going to be emitted. Must be called when
  /// these functions have been disassembled. The CodeEvidence of the image says
  /// whether a function that is not going to be emitted is known to consist of
  /// instructions, and whether two addresses of code are known to belong to
  /// different functions.
  void analyze();

  /// Return false if the branch at \p Address is not known to use a jump table.
  /// Otherwise set \p Targets to its possible destinations, or to an empty list
  /// if they are not known: the table could not be read, or it ends where
  /// another table starts.
  bool getBranchTargets(uint64_t Address, ArrayRef<uint64_t> &Targets) const;

  /// Return true if the instruction at \p Address sets the address that the
  /// entries of a jump table are relative to.
  bool isTableBase(uint64_t Address) const {
    return TableBaseSetters.count(Address) != 0;
  }

private:
  /// The instructions that branch to an entry of a jump table.
  struct Site {
    /// Address of the first of the instructions, which sets DestReg to the
    /// base address.
    uint64_t Address{0};
    /// Address of the branch.
    uint64_t BranchAddress{0};
    MCPlusBuilder::JumpTableDispatch Dispatch;
    /// Address that the entries are relative to.
    uint64_t Base{0};
    uint64_t TableAddress{0};
    /// The number of entries is the limit of the index.
    bool IsSizeFromBound{false};
    /// The address of another table, if the entries end where it starts and
    /// what follows there could be an entry.
    std::optional<uint64_t> EndedByTable;
    /// Destinations of the entries.
    std::vector<uint64_t> Targets;
  };

  /// The limit of the index of a jump table.
  struct IndexBound {
    /// The index is lower than this, or 0 if no limit is known.
    uint64_t Value;
    /// The highest value that the code compares the index with to find out
    /// if it is lower, or 0. It can be higher than Value: the bits of the
    /// index limit it as well.
    uint64_t Compared;
  };

  struct DecodedFunction;
  struct IndexState;
  class InstructionPath;
  class LinearPath;

  /// Return true if an operand of \p Inst that it writes, or that it reads,
  /// is \p Reg or a part of it.
  bool definesRegister(const MCInst &Inst, MCPhysReg Reg) const;
  bool readsRegister(const MCInst &Inst, MCPhysReg Reg) const;

  /// Return true if \p Inst changes the value of \p Reg.
  bool writesRegister(const MCInst &Inst, MCPhysReg Reg) const;

  /// Look for the instructions of a jump table branch that start at
  /// instruction \p Index of \p Function.
  bool matchSite(const DecodedFunction &Function, uint64_t Index,
                 Site &S) const;

  enum class TableAddressKind { NotOnPath, Unknown, Known };
  /// Find the value of \p Reg at the start of \p Path, if it is set to an
  /// address on the path.
  TableAddressKind findTableAddress(InstructionPath &Path, MCPhysReg Reg,
                                    uint64_t &Address) const;

  /// The way in which the address of the table of a branch was found.
  enum class SiteAddressKind {
    /// An instruction on the only path to the branch sets the register.
    OnPath,
    /// Several paths lead to the branch, or the start of the code does: the
    /// address is one that an instruction of the code sets the register to.
    Assumed,
    /// Not found.
    Unknown
  };

  /// Find the address of the table of the branch \p S, whose instructions
  /// start at instruction \p Index of \p Function, as the instructions
  /// suggest it when they are read in address order.
  SiteAddressKind findSiteTableAddress(const DecodedFunction &Function,
                                       uint64_t Index, Site &S) const;

  /// Return what limits the value of \p Reg at the start of \p Path.
  IndexBound findIndexBound(InstructionPath &Path, MCPhysReg Reg) const;
  IndexBound findIndexBound(InstructionPath &Path, IndexState State,
                            unsigned Depth) const;

  /// Update \p State, which holds after \p Inst, to what holds before it.
  void updateIndexState(const MCInst &Inst, bool IsBranchTaken,
                        IndexState &State) const;

  /// Read the entries of the table of \p S, which belongs to \p Function.
  /// Return false if the table cannot be distinguished from the data that
  /// follows it.
  bool readEntries(const BinaryFunction &Function, Site &S, IndexBound Bound,
                   const char *&Problem) const;

  BinaryContext &BC;

  /// A jump table branch as analyze() finds it in the instructions of a
  /// function.
  struct FoundSite {
    BinaryFunction *Function;
    /// The function is going to be emitted.
    bool IsEmitted;
    Site S;
    IndexBound Bound{0, 0};
    /// Why the table cannot be used, if it cannot.
    const char *Problem{nullptr};
  };

  /// Read the entries of the table of \p Found, unless a problem is known.
  void readTable(FoundSite &Found) const;

  /// Record what is known about the branch of \p Found for
  /// getBranchTargets().
  void recordBranch(const FoundSite &Found);

  /// The number of branches for which analyze() found or assumed the table at
  /// an address, before their control flow graphs are checked.
  DenseMap<uint64_t, unsigned> NumTableUsers;

  /// The addresses of the instructions that set the address which the
  /// entries of a jump table are relative to.
  DenseSet<uint64_t> TableBaseSetters;

  /// The jump table branches that analyze() found, by the address of the
  /// branch, including those of functions that are skipped.
  struct BranchInfo {
    /// The possible destinations of the branch according to the table.
    std::vector<uint64_t> Targets;
    /// The table does not end where another table starts.
    bool HasOwnEnd;
  };
  DenseMap<uint64_t, BranchInfo> Branches;

  /// The addresses that analyze() assumes to be the addresses of jump tables,
  /// sorted.
  std::vector<uint64_t> TableAddresses;

  /// Registers that a function preserves for its caller.
  BitVector CalleeSavedRegs;
};

} // namespace bolt
} // namespace llvm

#endif
