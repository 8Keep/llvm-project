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
// The analysis has two parts. The first one runs before the control flow graphs
// are built, because the graph of a function has an edge for every entry of its
// tables. It looks for the instructions above, for the address of the table and
// for a limit of the index, and it reads the entries: up to the limit or,
// without one, up to the next address that is assumed to be the address of a
// table, the end of the section, or a value that cannot be an entry. Where it
// cannot follow the flow of control, it assumes the simplest one.
//
// The second part checks what the first one assumed on the control flow graph
// of the function, which includes the edges of the tables: the entries of the
// function lead to the branch, where no path continues after a call that does
// not return, and the address of the table and the limit of the index hold on
// every path. A table that ends where another table starts relies on the
// compiler, which does not generate code that refers to the inside of a jump
// table. Such a table is used only if the graph of the function with the other
// table confirms the address of that table. Then the instructions are replaced.
// A function that fails a check is skipped.
//
// A function that has no control flow graph because it is not going to be
// emitted passes no check: what the first part found for it confirms nothing,
// neither where the table of another function ends nor where its own branch
// goes. The same holds for the input code of a function with a graph, if other
// code can enter it at an address that is not an entry of the graph: the check
// covered only the paths of the graph.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_PASSES_JUMP_TABLE_BOUNDS_ANALYSIS_H
#define BOLT_PASSES_JUMP_TABLE_BOUNDS_ANALYSIS_H

#include "bolt/Core/BinaryBasicBlock.h"
#include "bolt/Core/MCPlusBuilder.h"
#include "bolt/Passes/EntryValueAnalysis.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/StringRef.h"
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace llvm {
namespace bolt {

class BinaryContext;
class BinaryFunction;

class JumpTableBoundsAnalysis final : public JumpTableTargets {
public:
  /// The policy of the analysis: how conservative it is. A rewriter sets it
  /// from its options.
  struct Policy {
    /// Use a jump table only if the code limits the index of its branch.
    /// Otherwise a table without such a limit is assumed to start at its
    /// address and to end where what follows cannot be an entry or where
    /// another jump table starts, which holds for code that a compiler
    /// generated.
    bool RequireIndexBound{false};
    /// After a jump table branch, leave the two registers that compute the
    /// destination with the values that the code of the input gives them, even
    /// where no code that reads them was found.
    bool PreserveInputValues{false};
  };

  JumpTableBoundsAnalysis(BinaryContext &BC, Policy P) : BC(BC), ThePolicy(P) {}

  /// The reason why a function cannot be emitted.
  enum class Obstacle : uint8_t {
    /// The function uses a jump table that could not be analyzed.
    UnknownTable,
  };

  /// A function that cannot be emitted.
  struct Rejected {
    BinaryFunction *Function;
    Obstacle Reason;
    /// Lines for the user about the branches of the function whose tables
    /// could not be analyzed. Empty unless the analysis is verbose.
    std::string Explanation;
  };

  /// Find the jump tables that the functions of the image use and register them
  /// with the functions that are going to be emitted. Must be called when these
  /// functions have been disassembled. The CodeEvidence of the image says
  /// whether a function that is not going to be emitted is known to consist of
  /// instructions, and whether two addresses of code are known to belong to
  /// different functions. Return the functions that were going to be emitted
  /// and cannot be: the ones that use a jump table which cannot be analyzed,
  /// and the ones that are the data of a jump table. Nothing is registered with
  /// them. The caller has to mark them as ignored before it uses the analysis
  /// again.
  std::vector<Rejected> analyze();

  /// Return the functions that are skipped and whose control flow graph could
  /// confirm where a jump table of another function ends: the file describes
  /// them as code, and a table of a function with registered tables ends where
  /// one of their tables starts. The functions are in address order. examine()
  /// changes the result: the function that it examined is not returned again,
  /// and the functions that the tables of that function end at are added.
  std::vector<BinaryFunction *> getFunctionsToExamine() const;

  /// Register the jump tables of \p Function with it, the way analyze() does it
  /// for a function that is going to be emitted. The function is one that is
  /// skipped, that the file describes as code and that has been disassembled
  /// since analyze() examined it: one of getFunctionsToExamine(), for example.
  /// If the caller then builds a control flow graph for the function,
  /// verifyTables() checks its tables on it. Return false if the function is
  /// not of this kind or if one of its tables cannot be used: nothing is
  /// registered then, and the function confirms nothing.
  bool examine(BinaryFunction &Function);

  /// Find the functions whose jump tables are known: the control flow graph
  /// confirms what analyze() assumed, and so does the graph of the function
  /// with the table that another table ends at. Must be called once, when the
  /// functions that are going to be emitted, and the ones that examine()
  /// registered tables with, have control flow graphs, before
  /// rewriteDispatches() and getBranchTargets() are called. The graph of a
  /// function that is skipped is not used after this call.
  ///
  /// \p EnteredInside are the functions whose code in the input can be entered
  /// at an address that their control flow graph does not have as an entry, for
  /// example by a branch in code that was not disassembled. What the graph of
  /// such a function confirms holds for the code that is emitted for it, which
  /// is entered only where the graph has an entry. It does not hold for its
  /// code in the input: no table of another function ends at a table of such a
  /// function, and the destinations of its branch in the input are not known.
  void verifyTables(const DenseSet<const BinaryFunction *> &EnteredInside);

  /// Make \p Function, which has a control flow graph, use the jump tables that
  /// are emitted with it: replace the instructions that compute the
  /// destinations. The new instructions leave other values in the two registers
  /// that the original ones use. Where code that is executed after the branch
  /// could read one of them, as determined with \p EntryValues, the register
  /// gets the value that the original instructions gave it. Return the reason
  /// why the function cannot be emitted, if there is one: verifyTables() did
  /// not confirm its tables, or its control flow graph does not match them.
  std::optional<Obstacle> rewriteDispatches(BinaryFunction &Function,
                                            EntryValueAnalysis &EntryValues);

  /// Return true if analyze() registered a jump table with a function. Such
  /// a table is emitted with the code of its function: the table of the
  /// input cannot be updated in place.
  bool hasJumpTables() const { return !Sites.empty(); }

  /// Print what was found.
  void printStatistics(raw_ostream &OS) const;

  /// Return false if the branch at \p Address is not known to use a jump table.
  /// Otherwise set \p Targets to its possible destinations, or to an empty list
  /// if they are not known: the table could not be read, it ends where another
  /// table starts, the function has no control flow graph that confirmed what
  /// was assumed about the table, or the code of the function can be entered at
  /// an address that is not an entry of that graph. Must be called after the
  /// tables are verified.
  bool getBranchTargets(uint64_t Address,
                        ArrayRef<uint64_t> &Targets) const override;

  /// Return true if the instruction at \p Address sets the address that the
  /// entries of a jump table are relative to.
  bool isTableBase(uint64_t Address) const override {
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

  /// A jump table branch in the control flow graph of a function.
  struct Dispatch {
    BinaryBasicBlock *BB;
    /// The positions in the block of the three instructions that compute the
    /// destination.
    unsigned Positions[3];
    const Site *S;
    /// The table that is emitted with the function.
    const MCSymbol *Table;
    /// An instruction between these three and the branch gives the scratch
    /// register a new value.
    bool IsScratchRegWritten;
  };

  /// The result of checking the jump tables of a function on its control flow
  /// graph.
  struct FunctionCheck {
    /// The reason why the function cannot use its jump tables, and the branch
    /// that this is about.
    const char *Problem{nullptr};
    uint64_t ProblemAddress{0};
    /// The graph confirms what analyze() assumed.
    bool IsProven{false};
    /// The code of the function in the input can be entered at an address that
    /// is not an entry of the graph.
    bool IsEnteredInside{false};
    std::vector<Dispatch> Dispatches;
  };

  /// Return true if the control flow graph of \p Function confirms what
  /// analyze() assumed about its jump tables, also for its code in the
  /// input.
  bool confirmsInputCode(const BinaryFunction *Function) const;

  /// The known state of the value of a register at a point in a function: the
  /// point is not reached, the register has the same known address on every
  /// path to it, or the register can have any value.
  struct AddressState {
    enum KindTy : uint8_t { Unreached, Known, Unknown };
    KindTy Kind{Unreached};
    uint64_t Address{0};
  };
  using AddressStateMap = DenseMap<const BinaryBasicBlock *, AddressState>;
  /// The states at the start of the blocks of a function, by register.
  using AddressStateCache = DenseMap<MCPhysReg, AddressStateMap>;

  struct DecodedFunction;
  struct IndexState;
  class InstructionPath;
  class LinearPath;
  class CFGPath;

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

  /// Check on the control flow graph of \p Function what analyze() assumed
  /// about its jump tables.
  void checkFunction(BinaryFunction &Function, FunctionCheck &Check);

  /// Find the three instructions that compute the destination of the jump
  /// table branch \p S at the end of \p BB. \p Insts gets the instructions
  /// of the block, \p FirstIndex the position of the first of the three.
  bool locateDispatch(BinaryBasicBlock &BB, const Site &S,
                      std::vector<BinaryBasicBlock::iterator> &Insts,
                      unsigned &FirstIndex) const;

  /// Return true if the control flow graph of \p Function shows that the
  /// table register of \p S has the address of the table at the instruction
  /// \p First of block \p BB.
  bool isTableAddressProven(const BinaryFunction &Function, const Site &S,
                            const BinaryBasicBlock &BB,
                            BinaryBasicBlock::const_iterator First,
                            AddressStateCache &Cache) const;

  /// Return what is known about \p Reg at the instruction \p Until of
  /// \p BB, or at the end of the block, if \p State is known at its start.
  AddressState getAddressStateAfter(const BinaryBasicBlock &BB,
                                    AddressState State, MCPhysReg Reg,
                                    const MCInst *Until) const;

  /// Return true if the table register of \p S has the address of the table
  /// whenever the instruction \p Inst of block \p BB is executed.
  bool isTableAddressKnownAt(const BinaryFunction &Function, const Site &S,
                             const BinaryBasicBlock &BB, const MCInst &Inst,
                             AddressStateCache &Cache) const;

  /// Return true if the instructions of a jump table branch do not have to keep
  /// the value of \p Reg: no instruction that can be executed after \p BB reads
  /// the value that the register has at the end of it, in the function or in
  /// the code that it calls. \p EntryValues determines what the code of the
  /// input does with the values that registers have when it is entered.
  bool isDeadAfter(const BinaryFunction &Function, const BinaryBasicBlock &BB,
                   MCPhysReg Reg, EntryValueAnalysis &EntryValues);

  BinaryContext &BC;

  const Policy ThePolicy;

  /// A jump table branch as analyze() finds it in the instructions of a
  /// function.
  struct FoundSite {
    BinaryFunction *Function;
    /// The function is going to be emitted.
    bool IsEmitted;
    Site S;
    IndexBound Bound{0, 0};
    /// Addresses of the instructions that set the table register to the
    /// address of the table.
    std::vector<uint64_t> TableAddressSetters;
    const char *Problem{nullptr};
  };

  /// Read the entries of the table of \p Found, unless a problem is known.
  void readTable(FoundSite &Found) const;

  /// Record what is known about the branch of \p Found for
  /// getBranchTargets().
  void recordBranch(const FoundSite &Found);

  /// Register the tables of \p FunctionSites, the branches of \p Function,
  /// whose tables are read, with the function, which is disassembled. Return
  /// false if one of them cannot be used, with lines for the user in
  /// \p Explanation if the analysis is verbose.
  bool registerTables(BinaryFunction &Function,
                      MutableArrayRef<FoundSite> FunctionSites,
                      std::string &Explanation);

  /// Jump table branches of the functions that tables are registered with:
  /// the ones that are going to be emitted, and those of examine().
  DenseMap<BinaryFunction *, std::vector<Site>> Sites;

  /// The branches that analyze() found in the functions that are skipped and
  /// that the file describes as code, until examine() processes them.
  DenseMap<BinaryFunction *, std::vector<FoundSite>> UnexaminedSites;

  /// The number of branches for which analyze() found or assumed the table at
  /// an address, before their control flow graphs are checked.
  DenseMap<uint64_t, unsigned> NumTableUsers;

  /// The results of checking the tables on the control flow graphs of these
  /// functions.
  DenseMap<BinaryFunction *, FunctionCheck> Checks;
  bool AreTablesVerified{false};

  /// Functions that the unwind table shows to be code.
  DenseSet<const BinaryFunction *> CodeFunctions;

  /// Functions with an interior address that the code of a function forms.
  DenseSet<const BinaryFunction *> InteriorAddressFunctions;

  /// The addresses of the instructions that set the address which the
  /// entries of a jump table are relative to.
  DenseSet<uint64_t> TableBaseSetters;

  /// The jump table branches that analyze() found, by the address of the
  /// branch, including those of functions that are skipped.
  struct BranchInfo {
    BinaryFunction *Function;
    /// The possible destinations of the branch according to the table.
    std::vector<uint64_t> Targets;
    /// The table does not end where another table starts.
    bool HasOwnEnd;
  };
  DenseMap<uint64_t, BranchInfo> Branches;

  /// The function that uses the table at an address of TableAddresses.
  DenseMap<uint64_t, BinaryFunction *> TableUsers;

  /// The addresses that analyze() assumes to be the addresses of jump tables,
  /// sorted.
  std::vector<uint64_t> TableAddresses;

  /// Registers that a function preserves for its caller.
  BitVector CalleeSavedRegs;

  /// Registers that pass arguments to a function and results to its caller.
  BitVector ArgumentRegs;
  BitVector ResultRegs;

  struct {
    uint64_t NumTables{0};
    uint64_t NumFunctions{0};
    uint64_t NumSizedByBound{0};
    /// Branches after which a register has the value of the input, and
    /// those of them after which the register of the branch has.
    uint64_t NumExact{0};
    uint64_t NumExactDest{0};
  } Stats;
};

} // namespace bolt
} // namespace llvm

#endif
