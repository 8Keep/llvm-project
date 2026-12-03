//===- bolt/unittests/Passes/JumpTableBoundsAnalysis.cpp ------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifdef AARCH64_AVAILABLE

#include "bolt/Passes/JumpTableBoundsAnalysis.h"
#include "AArch64Subtarget.h"
#include "AArch64TestImage.h"
#include "MCTargetDesc/AArch64MCTargetDesc.h"
#include "bolt/Utils/CommandLineOpts.h"
#include "gtest/gtest.h"
#include <functional>

using namespace llvm;
using namespace llvm::bolt;

namespace opts {
extern cl::opt<JumpTableSupportLevel> JumpTables;
} // namespace opts

namespace {

using SectionKind = AArch64TestImage::SectionKind;
using Obstacle = JumpTableBoundsAnalysis::Obstacle;

/// An image with code, constants and data. The tests fill it with functions
/// that branch through jump tables, the way a compiler writes them:
///
///   cmp   x1, #Limit - 1
///   b.hi  Default
///   adrp  x8, Table
///   add   x8, x8, :lo12:Table
///   adr   x9, Base
///   ldrb  w10, [x8, x1]
///   add   x9, x9, x10, lsl #2
///   br    x9
/// Base:
///   ret                       ; one instruction for each case
///   ...
/// Default:
///   ret
class JumpTableBoundsAnalysisTest : public testing::Test {
protected:
  void SetUp() override {
    Text = &Image.addSection(".text", 0x10000);
    Constants = &Image.addSection(".rodata", 0x20000, SectionKind::Constants);
    Data = &Image.addSection(".data", 0x30000, SectionKind::Data);
    Data->emitBytes({0, 1, 2, 3});
  }

  void TearDown() override {
    // The analysis and the tests change options, which belong to the
    // process.
    cl::ResetAllOptionOccurrences();
  }

  /// The description of a function with a jump table branch.
  struct Switch {
    uint64_t Address;
    /// The instruction that sets the address which the entries are relative
    /// to, and the branch.
    uint64_t BaseSetter;
    uint64_t Branch;
    /// The destinations, one for each case.
    std::vector<uint64_t> Cases;
    uint64_t EndAddress;
  };

  /// Add a function with \p NumCases cases that uses \p Table as the address of
  /// its jump table. It compares the index with \p Limit - 1 first, unless \p
  /// Limit is 0. With \p LoadsTableAddress it loads the address of the table
  /// from memory.
  Switch addSwitch(uint64_t Table, unsigned NumCases, unsigned Limit,
                   bool LoadsTableAddress = false) {
    Switch S;
    S.Address = Text->here();
    const unsigned NumHeadInsts = (Limit ? 2 : 0) + 6;
    const uint64_t Base = S.Address + 4 * NumHeadInsts;
    const uint64_t Default = Base + 4 * NumCases;
    if (Limit) {
      Text->emit(a64::cmpImm(1, Limit - 1));
      Text->emit(a64::bcond(Text->here(), Default, a64::CondHI));
    }
    if (LoadsTableAddress) {
      Text->emit({a64::ldr(8, 0), a64::nop()});
    } else {
      Text->emit(a64::adrp(8, Text->here(), Table));
      Text->emit(a64::addImm(8, 8, Table & 0xfff));
    }
    S.BaseSetter = Text->emit(a64::adr(9, Text->here(), Base));
    Text->emit(a64::ldrbIndexed(10, 8, 1));
    Text->emit(a64::addShifted(9, 9, 10, 2));
    S.Branch = Text->emit(a64::br(9));
    for (unsigned I = 0; I < NumCases; ++I)
      S.Cases.push_back(Text->emit(a64::ret()));
    Text->emit(a64::ret());
    S.EndAddress = Text->here();
    Functions.push_back({S.Address, S.EndAddress, /*IsCode=*/true});
    return S;
  }

  /// Add a function without a jump table and return its address.
  uint64_t addFunction(std::initializer_list<uint32_t> Words,
                       bool IsDescribed = true) {
    const uint64_t Address = Text->emit(Words);
    Functions.push_back({Address, Text->here(), /*IsCode=*/true, IsDescribed});
    return Address;
  }

  /// Complete the image and create its functions. The ones that are
  /// skipped are ignored.
  void createFunctions() {
    ASSERT_TRUE(Image.create(OS));
    BinaryContext &BC = Image.getBC();
    BC.setCodeMovementMode(CodeMovementMode::EntryRedirect);
    std::vector<CodeEvidence::Range> Ranges;
    llvm::sort(Functions, [](const FunctionInfo &A, const FunctionInfo &B) {
      return A.Address < B.Address;
    });
    for (const FunctionInfo &F : Functions) {
      BinaryFunction &Function =
          Image.addFunction("function_" + utohexstr(F.Address), F.Address,
                            (F.EndAddress - F.Address) / 4);
      if (F.IsIgnored)
        Function.setIgnored();
      else if (!F.IsData)
        Examined.push_back(&Function);
      if (F.IsDescribed)
        Ranges.push_back({F.Address, F.IsCode, F.IsCode});
    }
    BC.getCodeEvidence().setRanges(std::move(Ranges), Text->here());
  }

  /// Complete the image and run the analysis on functions that are not
  /// disassembled: none of them has a control flow graph that could confirm
  /// what the first part of the analysis finds.
  void analyze() {
    createFunctions();
    Analysis = std::make_unique<JumpTableBoundsAnalysis>(Image.getBC(), Policy);
    findTables();
    Analysis->verifyTables(getFunctionsEnteredInside());
  }

  /// The functions of EnteredInside.
  DenseSet<const BinaryFunction *> getFunctionsEnteredInside() {
    DenseSet<const BinaryFunction *> Functions;
    for (const uint64_t Address : EnteredInside)
      Functions.insert(Image.getBC().getBinaryFunctionAtAddress(Address));
    return Functions;
  }

  /// Complete the image and run the analysis the way a rewriter does: the
  /// functions that are not skipped are disassembled and get control
  /// flow graphs, on which the analysis checks their tables.
  void examine() {
    createFunctions();
    BinaryContext &BC = Image.getBC();
    for (BinaryFunction *Function : Examined)
      consumeError(Function->disassemble());
    BC.processInterproceduralReferences();
    BC.populateJumpTables();
    Analysis = std::make_unique<JumpTableBoundsAnalysis>(BC, Policy);
    findTables();
    llvm::erase_if(Examined, [](const BinaryFunction *Function) {
      return Function->isIgnored() ||
             Function->getState() != BinaryFunction::State::Disassembled;
    });
    for (BinaryFunction *Function : Examined) {
      Function->validateInternalBranches();
      Function->postProcessEntryPoints();
      Function->postProcessJumpTables();
    }
    BC.clearJumpTableTempData();
    for (BinaryFunction *Function : Examined)
      ASSERT_FALSE(errorToBool(Function->buildCFG(/*AllocatorId=*/0)));
    for (BinaryFunction *Function : Examined)
      Function->postProcessCFG();
    if (ExamineSkippedFunctions)
      ASSERT_NO_FATAL_FAILURE(examineSkippedFunctions());
    if (ChangeGraphs)
      ChangeGraphs();
    // The analysis reports where the branches go once it has checked the
    // tables.
    Analysis->verifyTables(getFunctionsEnteredInside());
    for (BinaryFunction *Function : ExaminedToConfirm)
      Function->setIgnored();
  }

  /// Build a control flow graph for the functions that are skipped and that the
  /// analysis requests, the way a rewriter does it for a function that is
  /// skipped only because of the user's selection.
  void examineSkippedFunctions() {
    DenseSet<const BinaryFunction *> Tried;
    for (bool Changed = true; Changed;) {
      Changed = false;
      for (BinaryFunction *Function : Analysis->getFunctionsToExamine()) {
        // The analysis requests a function once.
        ASSERT_TRUE(Tried.insert(Function).second);
        RequestedForExamination.push_back(Function->getAddress());
        Function->setSimple(true);
        ASSERT_FALSE(errorToBool(Function->disassemble()));
        if (!Analysis->examine(*Function)) {
          Function->setIgnored();
          continue;
        }
        Function->validateInternalBranches();
        Function->postProcessEntryPoints();
        Function->postProcessJumpTables();
        ASSERT_FALSE(errorToBool(Function->buildCFG(/*AllocatorId=*/0)));
        Function->postProcessCFG();
        ASSERT_TRUE(Function->isIgnored() && Function->hasCFG());
        ExaminedToConfirm.push_back(Function);
        Changed = true;
      }
    }
  }

  /// Run the first part of the analysis, and do with the functions that it
  /// rejects what its caller has to do.
  void findTables() {
    RejectedFunctions = Analysis->analyze();
    if (Analysis->hasJumpTables() && opts::JumpTables == JTS_BASIC)
      opts::JumpTables = JTS_MOVE;
    for (const JumpTableBoundsAnalysis::Rejected &Rejected :
         RejectedFunctions) {
      EXPECT_FALSE(Rejected.Function->isIgnored());
      Image.getBC().outs() << Rejected.Explanation;
      Rejected.Function->setIgnored();
    }
  }

  /// Return true if the branch at \p Address is found to use a jump table.
  bool usesTable(uint64_t Address) {
    ArrayRef<uint64_t> Targets;
    return Analysis->getBranchTargets(Address, Targets);
  }

  /// Return where the branch at \p Address goes, or nothing if that is not
  /// known.
  std::vector<uint64_t> targets(uint64_t Address) {
    ArrayRef<uint64_t> Targets;
    EXPECT_TRUE(Analysis->getBranchTargets(Address, Targets));
    return Targets;
  }

  AArch64TestImage Image;
  AArch64TestImage::Section *Text;
  AArch64TestImage::Section *Constants;
  AArch64TestImage::Section *Data;
  struct FunctionInfo {
    uint64_t Address;
    uint64_t EndAddress;
    /// True if the file describes the bytes as code, if it describes them.
    bool IsCode;
    bool IsDescribed{true};
    /// The function is skipped, whatever the analysis finds.
    bool IsIgnored{false};
    /// The bytes are not instructions: the function is not disassembled.
    bool IsData{false};
  };
  std::vector<FunctionInfo> Functions;
  /// The functions that are not skipped.
  std::vector<BinaryFunction *> Examined;
  /// The addresses of the functions whose code something enters at an address
  /// that the test does not show to the analysis.
  std::vector<uint64_t> EnteredInside;
  /// Let the analysis check the tables of functions that are skipped on
  /// their graphs, where the table of another function ends at one of them.
  bool ExamineSkippedFunctions{false};
  /// The functions that are skipped and got a graph for that, and the
  /// addresses of all the functions that the analysis requested.
  std::vector<BinaryFunction *> ExaminedToConfirm;
  std::vector<uint64_t> RequestedForExamination;
  JumpTableBoundsAnalysis::Policy Policy;
  std::unique_ptr<JumpTableBoundsAnalysis> Analysis;
  /// The functions that the first part of the analysis rejects.
  std::vector<JumpTableBoundsAnalysis::Rejected> RejectedFunctions;
  /// Called when the functions have control flow graphs, before the analysis
  /// checks them.
  std::function<void()> ChangeGraphs;
  std::string Output;
  raw_string_ostream OS{Output};
};

TEST_F(JumpTableBoundsAnalysisTest, LimitOfTheIndex) {
  // The bytes after the table could be entries of it.
  const uint64_t Table = Constants->emitBytes({0, 1, 2, 3, 0, 1});
  const Switch S = addSwitch(Table, 4, /*Limit=*/4);
  const uint64_t Other = addFunction({a64::br(16)});
  examine();

  EXPECT_EQ(targets(S.Branch), S.Cases);
  EXPECT_TRUE(Analysis->isTableBase(S.BaseSetter));
  EXPECT_FALSE(Analysis->isTableBase(S.BaseSetter + 4));
  EXPECT_FALSE(Analysis->isTableBase(S.Address));
  // A branch that does not take its destination from a table.
  EXPECT_FALSE(usesTable(Other));
  EXPECT_FALSE(usesTable(S.Address));
  // The table is known: the function does not have to be skipped.
  EXPECT_TRUE(RejectedFunctions.empty());
}

TEST_F(JumpTableBoundsAnalysisTest, FunctionWithoutAGraph) {
  // The same function, not disassembled: it has no control flow graph, and
  // what its instructions suggest is not confirmed. The branch is known to
  // use a table, and where it goes is not known.
  const uint64_t Table = Constants->emitBytes({0, 1, 2, 3, 0, 1});
  const Switch S = addSwitch(Table, 4, /*Limit=*/4);
  analyze();

  EXPECT_TRUE(usesTable(S.Branch));
  EXPECT_TRUE(targets(S.Branch).empty());
  EXPECT_TRUE(Analysis->isTableBase(S.BaseSetter));
  EXPECT_TRUE(RejectedFunctions.empty());
}

TEST_F(JumpTableBoundsAnalysisTest, SkippedFunction) {
  // A function that is skipped is not disassembled either.
  const uint64_t Table = Constants->emitBytes({0, 1, 2, 3, 0, 1});
  const Switch S = addSwitch(Table, 4, /*Limit=*/4);
  Functions.back().IsIgnored = true;
  examine();

  EXPECT_TRUE(usesTable(S.Branch));
  EXPECT_TRUE(targets(S.Branch).empty());
  EXPECT_TRUE(RejectedFunctions.empty());
}

TEST_F(JumpTableBoundsAnalysisTest, LimitBelowTheNumberOfCases) {
  // The code uses the first two entries only.
  const uint64_t Table = Constants->emitBytes({0, 1, 2, 3});
  const Switch S = addSwitch(Table, 4, /*Limit=*/2);
  examine();
  EXPECT_EQ(targets(S.Branch), std::vector<uint64_t>({S.Cases[0], S.Cases[1]}));
}

TEST_F(JumpTableBoundsAnalysisTest, EndOfTheSection) {
  // Without a limit of the index, the table ends where the section ends.
  const uint64_t Table = Constants->emitBytes({2, 1, 0});
  const Switch S = addSwitch(Table, 3, /*Limit=*/0);
  examine();
  EXPECT_EQ(targets(S.Branch),
            std::vector<uint64_t>({S.Cases[2], S.Cases[1], S.Cases[0]}));
}

TEST_F(JumpTableBoundsAnalysisTest, ValueThatIsNoEntry) {
  // The fourth byte is not the distance of an instruction of the image.
  const uint64_t Table = Constants->emitBytes({0, 1, 2, 0xff, 0, 0});
  const Switch S = addSwitch(Table, 3, /*Limit=*/0);
  examine();
  EXPECT_EQ(targets(S.Branch), S.Cases);
}

TEST_F(JumpTableBoundsAnalysisTest, OnlyTablesWithALimitOnRequest) {
  // A caller can request the tables whose index the code limits. Where a
  // table without a limit goes is not known then.
  const uint64_t Table = Constants->emitBytes({0, 1, 2, 0xff});
  const Switch S = addSwitch(Table, 3, /*Limit=*/0);
  Policy.RequireIndexBound = true;
  examine();
  EXPECT_TRUE(usesTable(S.Branch));
  EXPECT_TRUE(targets(S.Branch).empty());
}

TEST_F(JumpTableBoundsAnalysisTest, EntryInAnotherFunction) {
  // The third byte is the distance of an instruction of the function that
  // follows. The file shows that it is another function: the table has
  // ended.
  const uint64_t Table = Constants->emitBytes({0, 1, 4, 0});
  const Switch S = addSwitch(Table, 2, /*Limit=*/0);
  const uint64_t Next = addFunction({a64::nop(), a64::nop(), a64::ret()});
  ASSERT_EQ(S.Cases[0] + 4 * 4, Next + 4);
  examine();
  EXPECT_EQ(targets(S.Branch), S.Cases);
}

TEST_F(JumpTableBoundsAnalysisTest, EntryInCodeThatIsNotDescribed) {
  // The file does not show that the function which follows is one: its
  // instructions can belong to the function with the table, and the size of
  // the table is not known.
  const uint64_t Table = Constants->emitBytes({0, 1, 4, 0});
  const Switch S = addSwitch(Table, 2, /*Limit=*/0);
  addFunction({a64::nop(), a64::nop(), a64::ret()}, /*IsDescribed=*/false);
  examine();
  EXPECT_TRUE(targets(S.Branch).empty());
}

TEST_F(JumpTableBoundsAnalysisTest, FunctionThatIsNotDescribed) {
  // A function that is skipped is examined only if the file describes it as
  // code.
  const uint64_t Table = Constants->emitBytes({0, 1});
  const Switch S = addSwitch(Table, 2, /*Limit=*/2);
  Functions.back().IsDescribed = false;
  analyze();
  EXPECT_FALSE(usesTable(S.Branch));
}

TEST_F(JumpTableBoundsAnalysisTest, TableAfterAnotherTable) {
  // The first table has no limit and ends where the second one starts. What
  // follows could be an entry of it, so its size depends on the address of
  // the second table. Where the branch of such a table goes is not reported.
  const uint64_t First = Constants->emitBytes({0, 1});
  const uint64_t Second = Constants->emitBytes({1, 0, 1});
  const Switch A = addSwitch(First, 3, /*Limit=*/0);
  const Switch B = addSwitch(Second, 2, /*Limit=*/0);
  examine();
  EXPECT_TRUE(RejectedFunctions.empty());
  EXPECT_TRUE(targets(A.Branch).empty());
  EXPECT_EQ(targets(B.Branch),
            std::vector<uint64_t>({B.Cases[1], B.Cases[0], B.Cases[1]}));
}

TEST_F(JumpTableBoundsAnalysisTest, TableAfterATableThatCannotExtend) {
  // What follows the first table cannot be an entry of it: it does not
  // matter where the second table starts.
  const uint64_t First = Constants->emitBytes({0, 1});
  const uint64_t Second = Constants->emitBytes({0xff, 0xff});
  const Switch A = addSwitch(First, 3, /*Limit=*/0);
  // The second function has a limit of 1, so that its table is read.
  const Switch B = addSwitch(Second, 300, /*Limit=*/1);
  examine();
  EXPECT_EQ(targets(A.Branch), std::vector<uint64_t>({A.Cases[0], A.Cases[1]}));
  EXPECT_EQ(targets(B.Branch), std::vector<uint64_t>({B.Cases[255]}));
}

TEST_F(JumpTableBoundsAnalysisTest, TableThatCanBeWritten) {
  const Switch S = addSwitch(Data->Address, 4, /*Limit=*/4);
  examine();
  EXPECT_TRUE(targets(S.Branch).empty());
}

TEST_F(JumpTableBoundsAnalysisTest, TableWithoutEntries) {
  const uint64_t Table = Constants->emitBytes({0xff, 0xff});
  const Switch S = addSwitch(Table, 2, /*Limit=*/0);
  examine();
  EXPECT_TRUE(targets(S.Branch).empty());
}

TEST_F(JumpTableBoundsAnalysisTest, TableThatEndsBeforeTheLimit) {
  // The code compares the index with more entries than the table has.
  const uint64_t Table = Constants->emitBytes({0, 1});
  const Switch S = addSwitch(Table, 4, /*Limit=*/4);
  examine();
  EXPECT_TRUE(targets(S.Branch).empty());
}

TEST_F(JumpTableBoundsAnalysisTest, TableAfterTheCode) {
  // A compiler can place a table after the code of its function. A linker
  // records the start of it like the start of a function, but the file does
  // not describe it as code.
  const uint64_t Table = Text->here() + 4 * (8 + 3 + 1);
  const Switch S = addSwitch(Table, 3, /*Limit=*/3);
  ASSERT_EQ(Text->here(), Table);
  Text->emitBytes({0, 1, 2, 0});
  Functions.push_back({Table, Table + 4, /*IsCode=*/false});
  Functions.back().IsData = true;
  examine();

  EXPECT_EQ(targets(S.Branch), S.Cases);
  EXPECT_TRUE(RejectedFunctions.empty());
}

TEST_F(JumpTableBoundsAnalysisTest, TableInsideTheFunction) {
  // The table is in the code section and belongs to the function as far as the
  // symbols show: nothing says where the code ends and the table starts.
  const uint64_t Table = Text->here() + 4 * (8 + 3 + 1);
  const Switch S = addSwitch(Table, 3, /*Limit=*/3);
  ASSERT_EQ(Text->here(), Table);
  Text->emitBytes({0, 1, 2, 0});
  Functions.back().EndAddress = Text->here();
  analyze();
  EXPECT_TRUE(usesTable(S.Branch));
  EXPECT_TRUE(targets(S.Branch).empty());
}

TEST_F(JumpTableBoundsAnalysisTest, TableAddressThatIsLoaded) {
  const uint64_t Table = Constants->emitBytes({0, 1});
  const Switch S = addSwitch(Table, 2, /*Limit=*/2, /*LoadsTableAddress=*/true);
  examine();
  EXPECT_TRUE(usesTable(S.Branch));
  EXPECT_TRUE(targets(S.Branch).empty());
}

TEST_F(JumpTableBoundsAnalysisTest, EntryForTheLastInstruction) {
  // The second entry is for the instruction that the function ends with.
  const uint64_t Table = Constants->emitBytes({1, 2});
  const Switch S = addSwitch(Table, 2, /*Limit=*/0);
  examine();
  EXPECT_EQ(targets(S.Branch),
            std::vector<uint64_t>({S.Cases[1], S.EndAddress - 4}));
}

TEST_F(JumpTableBoundsAnalysisTest, TableWithTwoUsers) {
  // No code refers to the inside of a jump table, and a table has one user.
  const uint64_t Table = Constants->emitBytes({0, 1});
  const Switch A = addSwitch(Table, 2, /*Limit=*/2);
  const Switch B = addSwitch(Table, 2, /*Limit=*/2);
  examine();
  EXPECT_TRUE(targets(A.Branch).empty());
  EXPECT_TRUE(targets(B.Branch).empty());
  EXPECT_EQ(RejectedFunctions.size(), 2u);
}

TEST_F(JumpTableBoundsAnalysisTest, TableWithASkippedUser) {
  // The second user is skipped. It is still a user.
  const uint64_t Table = Constants->emitBytes({0, 1});
  const Switch A = addSwitch(Table, 2, /*Limit=*/2);
  const Switch B = addSwitch(Table, 2, /*Limit=*/2);
  Functions.back().IsIgnored = true;
  examine();
  EXPECT_TRUE(targets(A.Branch).empty());
  EXPECT_TRUE(targets(B.Branch).empty());
  ASSERT_EQ(RejectedFunctions.size(), 1u);
  EXPECT_EQ(RejectedFunctions[0].Function->getAddress(), A.Address);
  EXPECT_EQ(RejectedFunctions[0].Reason, Obstacle::UnknownTable);
}

TEST_F(JumpTableBoundsAnalysisTest, TableAddressSetBeforeALoop) {
  // The register of the table is set before a loop that has the
  // branch: more than one path leads to the branch, and the address is what
  // the closest instruction before it sets. Only the control flow
  // graph of the function can confirm that, and a function that is
  // skipped has none.
  const uint64_t Table = Constants->emitBytes({0, 1});
  const uint64_t Address = Text->here();
  const uint64_t Loop = Address + 8;
  const uint64_t Base = Loop + 4 * 6;
  const uint64_t Default = Base + 8;
  Text->emit({a64::adrp(8, Address, Table), a64::addImm(8, 8, Table & 0xfff)});
  Text->emit({a64::cmpImm(1, 1), a64::bcond(Loop + 4, Default, a64::CondHI),
              a64::adr(9, Loop + 8, Base), a64::ldrbIndexed(10, 8, 1),
              a64::addShifted(9, 9, 10, 2)});
  const uint64_t Branch = Text->emit(a64::br(9));
  Text->emit({a64::ret(), a64::b(Base + 4, Loop), a64::ret()});
  Functions.push_back({Address, Text->here(), /*IsCode=*/true});
  analyze();
  EXPECT_TRUE(usesTable(Branch));
  EXPECT_TRUE(targets(Branch).empty());
}

TEST_F(JumpTableBoundsAnalysisTest, TableThatIsCode) {
  // The file describes the bytes at the address as code: the address is not
  // the address of a table.
  const uint64_t Table = Text->here() + 4 * (8 + 3 + 1);
  const Switch S = addSwitch(Table, 3, /*Limit=*/3);
  ASSERT_EQ(Text->here(), Table);
  Text->emitBytes({0, 1, 2, 0});
  Functions.push_back({Table, Table + 4, /*IsCode=*/true});
  analyze();

  EXPECT_TRUE(targets(S.Branch).empty());
  EXPECT_TRUE(RejectedFunctions.empty());
}

/// The second half of the analysis: the functions are disassembled and get
/// control flow graphs, the way a rewriter does it, and the analysis checks
/// its tables on the graphs and makes the functions use tables of their own.
class JumpTableRewriteTest : public JumpTableBoundsAnalysisTest {
protected:
  /// An instruction of a case: a word, or a call to the function at Callee.
  struct CaseInst {
    uint32_t Word;
    std::optional<uint64_t> Callee;
  };
  static CaseInst call(uint64_t Callee) { return {0, Callee}; }
  using CaseBody = std::vector<CaseInst>;
  static CaseBody body(std::initializer_list<uint32_t> Words) {
    CaseBody Body;
    for (uint32_t Word : Words)
      Body.push_back({Word, std::nullopt});
    return Body;
  }

  /// Add a function like that of addSwitch() with the instructions
  /// \p Bodies for its cases, and its table after the constants that the
  /// image has so far. The instructions \p Gap are between the ones that
  /// compute the destination and the branch.
  Switch addSwitchOf(const std::vector<CaseBody> &Bodies, unsigned Limit,
                     std::initializer_list<uint32_t> Gap = {}) {
    const uint64_t Table = Constants->here();
    Switch S;
    S.Address = Text->here();
    const unsigned NumHeadInsts = (Limit ? 2 : 0) + 6 + Gap.size();
    const uint64_t Base = S.Address + 4 * NumHeadInsts;
    uint64_t Default = Base;
    for (const CaseBody &Body : Bodies)
      Default += 4 * Body.size();
    if (Limit) {
      Text->emit(a64::cmpImm(1, Limit - 1));
      Text->emit(a64::bcond(Text->here(), Default, a64::CondHI));
    }
    Text->emit(a64::adrp(8, Text->here(), Table));
    Text->emit(a64::addImm(8, 8, Table & 0xfff));
    S.BaseSetter = Text->emit(a64::adr(9, Text->here(), Base));
    Text->emit(a64::ldrbIndexed(10, 8, 1));
    Text->emit(a64::addShifted(9, 9, 10, 2));
    Text->emit(Gap);
    S.Branch = Text->emit(a64::br(9));
    for (const CaseBody &Body : Bodies) {
      S.Cases.push_back(Text->here());
      Constants->emitBytes({static_cast<uint8_t>((Text->here() - Base) / 4)});
      for (const CaseInst &Inst : Body)
        Text->emit(Inst.Callee ? a64::bl(Text->here(), *Inst.Callee)
                               : Inst.Word);
    }
    Text->emit(a64::ret());
    S.EndAddress = Text->here();
    Functions.push_back({S.Address, S.EndAddress, /*IsCode=*/true});
    // A byte that is not an entry.
    Constants->emitBytes({0xff});
    return S;
  }

  /// Run the analysis like examine() and let it change the functions that
  /// have a control flow graph. \p Options are options of the command line.
  void rewrite(std::vector<const char *> Options = {}) {
    Options.insert(Options.begin(), "test");
    cl::ResetAllOptionOccurrences();
    ASSERT_TRUE(cl::parseCommandLineOptions(
        opts::LibraryOptionsCtx, ArrayRef<const char *>(Options), "", &errs()));
    examine();
    if (HasFatalFailure())
      return;
    for (const BinaryFunction *Function : Examined)
      ASSERT_TRUE(Function->isSimple() && Function->hasCFG());
    EntryValueAnalysis EntryValues(Image.getBC(), *Analysis, AArch64::X16);
    for (BinaryFunction *Function : Examined)
      Reasons[Function->getAddress()] =
          Analysis->rewriteDispatches(*Function, EntryValues);
  }

  BinaryFunction &function(uint64_t Address) {
    return *Image.getBC().getBinaryFunctionAtAddress(Address);
  }

  /// The block of the function at \p Function that has the instruction which
  /// the input has at \p Address.
  BinaryBasicBlock &block(uint64_t Function, uint64_t Address) {
    return *function(Function).getBasicBlockContainingOffset(Address -
                                                             Function);
  }

  /// The names of the instructions of \p BB.
  std::string instructions(const BinaryBasicBlock &BB) {
    std::string Names;
    for (const MCInst &Inst : BB) {
      if (Image.getBC().MIB->isPseudo(Inst))
        continue;
      if (!Names.empty())
        Names += ' ';
      Names += Image.getBC().MII->getName(Inst.getOpcode()).str();
    }
    return Names;
  }

  /// The instructions of the block that has the branch of \p S.
  std::string dispatch(const Switch &S) {
    return instructions(block(S.Address, S.Branch));
  }

  /// Return true if every path from the branch of \p S to one of its
  /// destinations sets the register of the branch to the address that the
  /// destination has in the input.
  bool setsInputAddresses(const Switch &S) {
    BinaryContext &BC = Image.getBC();
    const BinaryBasicBlock &BB = block(S.Address, S.Branch);
    std::vector<uint64_t> Addresses;
    for (const BinaryBasicBlock *Succ : BB.successors()) {
      if (instructions(*Succ) != "ADRP ADDXri" || Succ->succ_size() != 1)
        return false;
      const MCInst &Adrp = *Succ->begin();
      const MCInst &Add = *std::next(Succ->begin());
      const MCSymbol *Symbol = BC.MIB->getTargetSymbol(Adrp);
      if (!Symbol || Symbol->getName() != "__BOLT_abs_zero" ||
          BC.MIB->getTargetSymbol(Add) != Symbol ||
          Adrp.getOperand(0).getReg() != AArch64::X9 ||
          Add.getOperand(0).getReg() != AArch64::X9 ||
          Add.getOperand(1).getReg() != AArch64::X9)
        return false;
      const uint64_t Address = BC.MIB->getTargetAddend(Adrp);
      const BinaryBasicBlock *Destination = *Succ->succ_begin();
      if (uint64_t(BC.MIB->getTargetAddend(Add)) != Address ||
          Destination->getOffset() != Address - S.Address ||
          Succ->getOffset() != Destination->getOffset())
        return false;
      Addresses.push_back(Address);
    }
    llvm::sort(Addresses);
    std::vector<uint64_t> Cases = S.Cases;
    llvm::sort(Cases);
    return Addresses == Cases;
  }

  /// Return true if the table that is emitted for the branch of \p S has an
  /// entry of 4 bytes for each case, in the order of the cases, and the
  /// branch goes to these entries.
  bool hasOwnTable(const Switch &S) {
    BinaryFunction &Function = function(S.Address);
    const BinaryBasicBlock &BB = block(S.Address, S.Branch);
    const MCInst *Branch = BB.getLastNonPseudoInstr();
    const bolt::JumpTable *JT =
        Branch ? Function.getJumpTable(*Branch) : nullptr;
    // The table has a label of its own: a symbol of the input at the address
    // of the table keeps its address.
    if (!JT || JT->OutputEntrySize != 4 || JT->EntrySize != 1 ||
        JT->Entries.size() != S.Cases.size() ||
        !JT->getFirstLabel()->isTemporary() ||
        JT->getFirstLabel() == JT->getSymbol())
      return false;
    for (size_t I = 0; I < S.Cases.size(); ++I) {
      bool IsSuccessor = false;
      for (const BinaryBasicBlock *Succ : BB.successors())
        IsSuccessor |= Succ->getLabel() == JT->Entries[I] &&
                       Succ->getOffset() == S.Cases[I] - S.Address;
      if (!IsSuccessor)
        return false;
    }
    return true;
  }

  std::string statistics() {
    std::string Text;
    raw_string_ostream TextOS(Text);
    Analysis->printStatistics(TextOS);
    return Text;
  }

  /// The instructions that compute the destination of a jump table branch
  /// and the branch, with the index in register \p IndexReg.
  uint64_t emitDispatch(uint64_t Base, unsigned IndexReg = 1) {
    Text->emit({a64::adr(9, Text->here(), Base),
                a64::ldrbIndexed(10, 8, IndexReg),
                a64::addShifted(9, 9, 10, 2)});
    return Text->emit(a64::br(9));
  }

  /// The instructions that set the register of the table to \p Table.
  void emitTableAddress(uint64_t Table) {
    Text->emit(a64::adrp(8, Text->here(), Table));
    Text->emit(a64::addImm(8, 8, Table & 0xfff));
  }

  /// Return true if \p Output has the message that the table of the branch
  /// at \p Branch in the function at \p Function cannot be used for the
  /// reason \p Problem.
  bool reported(uint64_t Function, uint64_t Branch, StringRef Problem) {
    return Output.find("BOLT-INFO: cannot use the jump table of the branch "
                       "at 0x" +
                       utohexstr(Branch, /*LowerCase=*/true) + " in function_" +
                       utohexstr(Function) + ": " + Problem.str() + "\n") !=
           std::string::npos;
  }

  using Reason = std::optional<Obstacle>;
  std::map<uint64_t, Reason> Reasons;
};

/// The instructions of the block of the branch in the input, and with the
/// instructions that take the destination from the table of the function.
const char InputDispatch[] = "ADRP ADDXri ADR LDRBBroX ADDXrs BR";
const char NewDispatch[] = "ADRP ADDXri ADRP ADDXri LDRSWroX ADDXrs BR";

TEST_F(JumpTableRewriteTest, NewInstructions) {
  const Switch S = addSwitchOf(
      {body({a64::ret()}), body({a64::nop(), a64::ret()}), body({a64::ret()})},
      /*Limit=*/3);
  rewrite();

  EXPECT_TRUE(RejectedFunctions.empty());
  EXPECT_EQ(Reasons[S.Address], std::nullopt);
  EXPECT_EQ(targets(S.Branch), S.Cases);
  EXPECT_EQ(dispatch(S), NewDispatch);
  EXPECT_TRUE(hasOwnTable(S));
  EXPECT_EQ(block(S.Address, S.Branch).succ_size(), 3u);

  // The address of the new table in the register of the branch, the entry
  // in the register that the input loads its entry to, and their sum.
  const BinaryBasicBlock &BB = block(S.Address, S.Branch);
  const MCInst &Adrp = *(BB.begin() + 2);
  const MCInst &Load = *(BB.begin() + 4);
  const MCInst &Add = *(BB.begin() + 5);
  const MCInst &Branch = *(BB.begin() + 6);
  BinaryContext &BC = Image.getBC();
  EXPECT_EQ(BC.MIB->getTargetSymbol(Adrp),
            function(S.Address).getJumpTable(Branch)->getFirstLabel());
  EXPECT_EQ(Adrp.getOperand(0).getReg(), AArch64::X9);
  EXPECT_EQ(Load.getOperand(0).getReg(), AArch64::X10);
  EXPECT_EQ(Load.getOperand(1).getReg(), AArch64::X9);
  EXPECT_EQ(Load.getOperand(2).getReg(), AArch64::X1);
  EXPECT_EQ(Add.getOperand(0).getReg(), AArch64::X9);
  EXPECT_EQ(Add.getOperand(1).getReg(), AArch64::X9);
  EXPECT_EQ(Add.getOperand(2).getReg(), AArch64::X10);

  EXPECT_EQ(statistics(),
            "BOLT-INFO: 1 jump tables in 1 functions were analyzed, the limit "
            "of the index gives the number of entries of 1 of them\n");
  // The tables are emitted with the code: the caller selects that.
  EXPECT_TRUE(Analysis->hasJumpTables());
}

TEST_F(JumpTableRewriteTest, FunctionWithoutATable) {
  const uint64_t Plain = addFunction({a64::nop(), a64::ret()});
  rewrite();
  EXPECT_EQ(Reasons[Plain], std::nullopt);
  EXPECT_EQ(instructions(block(Plain, Plain)), "NOP RET");
  EXPECT_EQ(statistics(), "");
  EXPECT_FALSE(Analysis->hasJumpTables());
}

TEST_F(JumpTableRewriteTest, TwoTablesInOneFunction) {
  // The second case of the first branch is code with a branch of its own.
  const uint64_t First = Constants->emitBytes({0, 1});
  const uint64_t Second = Constants->emitBytes({0, 1});
  const uint64_t Address = Text->here();
  const uint64_t Base1 = Address + 4 * 8;
  const uint64_t Base2 = Base1 + 4 * 9;
  const uint64_t Default = Base2 + 4 * 2;
  Text->emit(
      {a64::cmpImm(1, 1), a64::bcond(Address + 4, Default, a64::CondHI)});
  emitTableAddress(First);
  const uint64_t Branch1 = emitDispatch(Base1);
  ASSERT_EQ(Text->here(), Base1);
  Text->emit(a64::ret());
  Text->emit({a64::cmpImm(2, 1), a64::bcond(Base1 + 8, Default, a64::CondHI)});
  emitTableAddress(Second);
  const uint64_t Branch2 = emitDispatch(Base2, /*IndexReg=*/2);
  ASSERT_EQ(Text->here(), Base2);
  Text->emit({a64::ret(), a64::ret()});
  ASSERT_EQ(Text->here(), Default);
  Text->emit(a64::ret());
  Functions.push_back({Address, Text->here(), /*IsCode=*/true});
  rewrite();

  EXPECT_EQ(Reasons[Address], std::nullopt);
  EXPECT_EQ(targets(Branch1), std::vector<uint64_t>({Base1, Base1 + 4}));
  EXPECT_EQ(targets(Branch2), std::vector<uint64_t>({Base2, Base2 + 4}));
  EXPECT_EQ(instructions(block(Address, Branch1)), NewDispatch);
  EXPECT_EQ(instructions(block(Address, Branch2)), NewDispatch);
  EXPECT_NE(function(Address).getJumpTable(
                *block(Address, Branch1).getLastNonPseudoInstr()),
            function(Address).getJumpTable(
                *block(Address, Branch2).getLastNonPseudoInstr()));
  EXPECT_EQ(statistics(),
            "BOLT-INFO: 2 jump tables in 1 functions were analyzed, the limit "
            "of the index gives the number of entries of 2 of them\n");
}

TEST_F(JumpTableRewriteTest, CaseThatReadsTheEntry) {
  // A case reads the register that the input loads the entry of its table
  // to: the instruction of the input that loads it follows the new ones.
  const Switch S = addSwitchOf(
      {body({a64::ret()}), body({a64::mov(0, 10), a64::ret()})}, /*Limit=*/2);
  rewrite({"-v=1"});

  EXPECT_EQ(Reasons[S.Address], std::nullopt);
  EXPECT_EQ(dispatch(S), "ADRP ADDXri ADRP ADDXri LDRSWroX ADDXrs LDRBBroX BR");
  EXPECT_TRUE(hasOwnTable(S));
  EXPECT_FALSE(setsInputAddresses(S));
  EXPECT_NE(Output.find("BOLT-INFO: the jump table branch at 0x" +
                        utohexstr(S.Branch, /*LowerCase=*/true) +
                        " in function_" + utohexstr(S.Address) +
                        " leaves the value of the input in X10\n"),
            std::string::npos)
      << Output;
  EXPECT_EQ(statistics(),
            "BOLT-INFO: 1 jump tables in 1 functions were analyzed, the limit "
            "of the index gives the number of entries of 1 of them\n"
            "BOLT-INFO: 1 of the jump table branches leave the values of the "
            "input in the registers that compute the destination, 0 of them "
            "in the register of the branch\n");
}

TEST_F(JumpTableRewriteTest, CaseThatReadsTheDestination) {
  // A case reads the register of the branch, which has the address of the
  // case in the input: every path to a case sets it.
  const Switch S = addSwitchOf(
      {body({a64::ret()}), body({a64::mov(0, 9), a64::ret()})}, /*Limit=*/2);
  rewrite({"-v=1"});

  EXPECT_EQ(Reasons[S.Address], std::nullopt);
  EXPECT_EQ(dispatch(S), NewDispatch);
  EXPECT_TRUE(setsInputAddresses(S));
  EXPECT_NE(Output.find(" leaves the value of the input in X9\n"),
            std::string::npos)
      << Output;
  EXPECT_NE(statistics().find("1 of the jump table branches leave the values "
                              "of the input in the registers that compute the "
                              "destination, 1 of them in the register of the "
                              "branch\n"),
            std::string::npos);
}

TEST_F(JumpTableRewriteTest, CodeThatACaseCalls) {
  // What a function that a case calls does with the two registers counts
  // like what the case does.
  const uint64_t ReadsEntry = addFunction({a64::mov(1, 10), a64::ret()});
  const uint64_t WritesEntry = addFunction({a64::movImm(10, 0), a64::ret()});
  const uint64_t ReadsDestination = addFunction({a64::mov(1, 9), a64::ret()});
  const Switch A = addSwitchOf(
      {body({a64::ret()}), {call(ReadsEntry), {a64::ret(), std::nullopt}}},
      /*Limit=*/2);
  const Switch B = addSwitchOf(
      {body({a64::ret()}), {call(WritesEntry), {a64::ret(), std::nullopt}}},
      /*Limit=*/2);
  const Switch C =
      addSwitchOf({body({a64::ret()}),
                   {call(ReadsDestination), {a64::ret(), std::nullopt}}},
                  /*Limit=*/2);
  // The function that is called replaces the value: what reads the register
  // after the call does not read the entry.
  const Switch D = addSwitchOf({body({a64::ret()}),
                                {call(WritesEntry),
                                 {a64::mov(0, 10), std::nullopt},
                                 {a64::ret(), std::nullopt}}},
                               /*Limit=*/2);
  rewrite();

  EXPECT_EQ(dispatch(A), "ADRP ADDXri ADRP ADDXri LDRSWroX ADDXrs LDRBBroX BR");
  EXPECT_FALSE(setsInputAddresses(A));
  EXPECT_EQ(dispatch(B), NewDispatch);
  EXPECT_FALSE(setsInputAddresses(B));
  EXPECT_EQ(dispatch(C), NewDispatch);
  EXPECT_TRUE(setsInputAddresses(C));
  EXPECT_EQ(dispatch(D), NewDispatch);
  EXPECT_FALSE(setsInputAddresses(D));
  EXPECT_NE(statistics().find("BOLT-INFO: 4 jump tables in 4 functions"),
            std::string::npos);
  EXPECT_NE(statistics().find("BOLT-INFO: 2 of the jump table branches leave "
                              "the values of the input in the registers that "
                              "compute the destination, 1 of them in the "
                              "register of the branch\n"),
            std::string::npos);
}

TEST_F(JumpTableRewriteTest, ValuesOfTheInput) {
  const Switch S =
      addSwitchOf({body({a64::ret()}), body({a64::ret()})}, /*Limit=*/2);
  // An instruction before the branch gives the register of the entry
  // another value: no code can read the entry.
  const Switch Overwritten =
      addSwitchOf({body({a64::ret()}), body({a64::ret()})}, /*Limit=*/2,
                  /*Gap=*/{a64::movImm(10, 0)});
  Policy.PreserveInputValues = true;
  rewrite();

  EXPECT_EQ(dispatch(S), "ADRP ADDXri ADRP ADDXri LDRSWroX ADDXrs LDRBBroX BR");
  EXPECT_TRUE(setsInputAddresses(S));
  EXPECT_EQ(dispatch(Overwritten),
            "ADRP ADDXri ADRP ADDXri LDRSWroX ADDXrs MOVZXi BR");
  EXPECT_TRUE(setsInputAddresses(Overwritten));
}

TEST_F(JumpTableRewriteTest, AddressInsideTheFunction) {
  // Other code forms an address inside the function: the
  // code of the function in the input can be entered there, after the
  // branch of the new code, and it is not examined.
  const Switch S =
      addSwitchOf({body({a64::ret()}), body({a64::ret()})}, /*Limit=*/2);
  const Switch Other =
      addSwitchOf({body({a64::ret()}), body({a64::ret()})}, /*Limit=*/2);
  const uint64_t Address = Text->here();
  addFunction({a64::adr(0, Address, S.Cases[1]), a64::ret()});
  rewrite();

  EXPECT_EQ(dispatch(S), "ADRP ADDXri ADRP ADDXri LDRSWroX ADDXrs LDRBBroX BR");
  EXPECT_TRUE(setsInputAddresses(S));
  EXPECT_EQ(dispatch(Other), NewDispatch);
  EXPECT_FALSE(setsInputAddresses(Other));
}

/// An image whose code has two pages of 4 KiB. On the first page, after a
/// function that starts where the page starts, are the functions Near and Far
/// with jump tables. The function Next is on the second page. A test adds code
/// that forms an address on the first page with `adrp`, and checks which of the
/// three functions can be entered at an address inside.
class JumpTableInteriorAddressTest : public JumpTableRewriteTest {
protected:
  void SetUp() override {
    JumpTableRewriteTest::SetUp();
    Page = Text->here();
    ASSERT_EQ(Page % 0x1000, 0u);
    addFunction({a64::ret()});
    Near = addSwitchOf({body({a64::ret()}), body({a64::ret()})}, /*Limit=*/2);
    Far = addSwitchOf({body({a64::ret()}), body({a64::ret()})}, /*Limit=*/2);
    const uint64_t Filler = Text->here();
    while (Text->here() < Page + 0x1000)
      Text->emit(a64::ret());
    Functions.push_back({Filler, Text->here(), /*IsCode=*/true});
    Next = addSwitchOf({body({a64::ret()}), body({a64::ret()})}, /*Limit=*/2);
  }

  /// The address of a case of Near, and what an `add` has for it after an
  /// `adrp` of its page.
  uint64_t caseAddress() const { return Near.Cases[1]; }
  unsigned casePageOffset() const { return caseAddress() & 0xfff; }

  /// Rewrite the functions and return which of Near, Far and Next can be
  /// entered at an address inside, as far as the code shows: the branch of
  /// such a function leaves the values of the input in its registers.
  std::vector<bool> enteredInside() {
    rewrite();
    return {setsInputAddresses(Near), setsInputAddresses(Far),
            setsInputAddresses(Next)};
  }

  uint64_t Page = 0;
  Switch Near, Far, Next;
};

TEST_F(JumpTableInteriorAddressTest, PageAndRestOfAnAddress) {
  // adrp x0, place@PAGE; add x0, x0, place@PAGEOFF: the address of one
  // place.
  const uint64_t Address = Text->here();
  addFunction({a64::adrp(0, Address, caseAddress()),
               a64::addImm(0, 0, casePageOffset()), a64::ret()});
  EXPECT_EQ(enteredInside(), (std::vector<bool>{true, false, false}));
  EXPECT_EQ(dispatch(Near),
            "ADRP ADDXri ADRP ADDXri LDRSWroX ADDXrs LDRBBroX BR");
  EXPECT_EQ(dispatch(Far), NewDispatch);
}

TEST_F(JumpTableInteriorAddressTest, PageOfAnAddress) {
  // adrp x0, place@PAGE without an instruction that adds the rest of the
  // address: any address of the page, and no address of the next one.
  const uint64_t Address = Text->here();
  addFunction({a64::adrp(0, Address, caseAddress()), a64::ret()});
  EXPECT_EQ(enteredInside(), (std::vector<bool>{true, true, false}));
}

TEST_F(JumpTableInteriorAddressTest, PageAndAddOfPages) {
  // add x0, x0, #1, lsl #12 does not add the rest of an address.
  const uint64_t Address = Text->here();
  addFunction({a64::adrp(0, Address, caseAddress()),
               a64::addImm(0, 0, 1) | 0x00400000, a64::ret()});
  EXPECT_EQ(enteredInside(), (std::vector<bool>{true, true, false}));
}

TEST_F(JumpTableInteriorAddressTest, PageAndAddToAnotherRegister) {
  // add x1, x0, place@PAGEOFF: x0 keeps the address of the page.
  const uint64_t Address = Text->here();
  addFunction({a64::adrp(0, Address, caseAddress()),
               a64::addImm(1, 0, casePageOffset()), a64::ret()});
  EXPECT_EQ(enteredInside(), (std::vector<bool>{true, true, false}));
}

TEST_F(JumpTableInteriorAddressTest, PageAndAddOfAnotherRegister) {
  // add x0, x1, place@PAGEOFF: the sum is not the address of the place.
  const uint64_t Address = Text->here();
  addFunction({a64::adrp(0, Address, caseAddress()),
               a64::addImm(0, 1, casePageOffset()), a64::ret()});
  EXPECT_EQ(enteredInside(), (std::vector<bool>{true, true, false}));
}

TEST_F(JumpTableRewriteTest, TableWithoutALimit) {
  // The table ends where what follows is not an entry.
  const Switch S =
      addSwitchOf({body({a64::ret()}), body({a64::ret()})}, /*Limit=*/0);
  rewrite();
  EXPECT_EQ(Reasons[S.Address], std::nullopt);
  EXPECT_EQ(dispatch(S), NewDispatch);
  EXPECT_TRUE(hasOwnTable(S));
  EXPECT_EQ(statistics(),
            "BOLT-INFO: 1 jump tables in 1 functions were analyzed, the limit "
            "of the index gives the number of entries of 0 of them\n");
}

TEST_F(JumpTableRewriteTest, OnlyTablesWithALimitOnRequest) {
  const Switch Limited =
      addSwitchOf({body({a64::ret()}), body({a64::ret()})}, /*Limit=*/2);
  const Switch NotLimited =
      addSwitchOf({body({a64::ret()}), body({a64::ret()})}, /*Limit=*/0);
  Policy.RequireIndexBound = true;
  rewrite({"-v=1"});

  EXPECT_EQ(Reasons[Limited.Address], std::nullopt);
  EXPECT_EQ(dispatch(Limited), NewDispatch);
  EXPECT_EQ(Reasons[NotLimited.Address], Obstacle::UnknownTable);
  EXPECT_EQ(dispatch(NotLimited), InputDispatch);
  EXPECT_TRUE(targets(NotLimited.Branch).empty());
  EXPECT_TRUE(reported(NotLimited.Address, NotLimited.Branch,
                       "the size of the table is not known"))
      << Output;
  EXPECT_NE(statistics().find("BOLT-INFO: 1 jump tables in 1 functions"),
            std::string::npos);
}

TEST_F(JumpTableRewriteTest, TableThatCannotBeRead) {
  // A function that is going to be emitted is skipped if one of its
  // tables cannot be read.
  const Switch S = addSwitch(Data->Address, 4, /*Limit=*/4);
  const Switch Other =
      addSwitchOf({body({a64::ret()}), body({a64::ret()})}, /*Limit=*/2);
  rewrite({"-v=1"});

  ASSERT_EQ(RejectedFunctions.size(), 1u);
  EXPECT_EQ(RejectedFunctions[0].Function->getAddress(), S.Address);
  EXPECT_EQ(RejectedFunctions[0].Reason, Obstacle::UnknownTable);
  EXPECT_TRUE(targets(S.Branch).empty());
  EXPECT_EQ(RejectedFunctions[0].Explanation,
            "BOLT-INFO: cannot analyze the jump table of the branch at 0x" +
                utohexstr(S.Branch, /*LowerCase=*/true) + " in function_" +
                utohexstr(S.Address) +
                ": the table is not in a section of constants\n");
  EXPECT_EQ(Reasons[Other.Address], std::nullopt);
  EXPECT_EQ(dispatch(Other), NewDispatch);
}

TEST_F(JumpTableRewriteTest, GraphThatDoesNotMatchTheTable) {
  // The block of the branch has a successor for each destination of the
  // table and no other.
  const Switch S = addSwitchOf(
      {body({a64::ret()}), body({a64::nop(), a64::ret()})}, /*Limit=*/2);
  ChangeGraphs = [&]() {
    block(S.Address, S.Branch).addSuccessor(&block(S.Address, S.Cases[0]));
  };
  rewrite({"-v=1"});

  EXPECT_TRUE(RejectedFunctions.empty());
  EXPECT_EQ(Reasons[S.Address], Obstacle::UnknownTable);
  EXPECT_NE(Output.find("BOLT-INFO: cannot use the jump table of the branch "
                        "at 0x" +
                        utohexstr(S.Branch, /*LowerCase=*/true) +
                        " in function_" + utohexstr(S.Address) +
                        ": the blocks that the branch goes to do not match "
                        "the table\n"),
            std::string::npos)
      << Output;
  EXPECT_EQ(dispatch(S), InputDispatch);
}

TEST_F(JumpTableRewriteTest, TableAddressSetBeforeALoop) {
  // More than one path leads to the branch, and the address of the table is
  // what the closest instruction before the branch sets. The control
  // flow graph confirms it: the register has the address on all paths.
  const uint64_t Table = Constants->emitBytes({0, 1});
  const uint64_t Address = Text->here();
  const uint64_t Loop = Address + 8;
  const uint64_t Base = Loop + 4 * 6;
  const uint64_t Default = Base + 8;
  Text->emit({a64::adrp(8, Address, Table), a64::addImm(8, 8, Table & 0xfff)});
  Text->emit({a64::cmpImm(1, 1), a64::bcond(Loop + 4, Default, a64::CondHI),
              a64::adr(9, Loop + 8, Base), a64::ldrbIndexed(10, 8, 1),
              a64::addShifted(9, 9, 10, 2)});
  const uint64_t Branch = Text->emit(a64::br(9));
  Text->emit({a64::ret(), a64::b(Base + 4, Loop), a64::ret()});
  Functions.push_back({Address, Text->here(), /*IsCode=*/true});
  rewrite();

  EXPECT_EQ(Reasons[Address], std::nullopt);
  EXPECT_EQ(targets(Branch), std::vector<uint64_t>({Base, Base + 4}));
  EXPECT_EQ(instructions(block(Address, Branch)),
            "ADRP ADDXri LDRSWroX ADDXrs BR");
}

TEST_F(JumpTableRewriteTest, TableAddressThatDependsOnTheWay) {
  // Two paths lead to the branch, and they set the register of the table to
  // different addresses.
  const uint64_t First = Constants->emitBytes({0, 1, 0xff, 0xff});
  const uint64_t Second = Constants->emitBytes({0, 1});
  const uint64_t Address = Text->here();
  const uint64_t Join = Address + 4 * 6;
  const uint64_t Base = Join + 4 * 4;
  Text->emit(
      {a64::cbz(0, Address, Address + 16), a64::adrp(8, Address + 4, First),
       a64::addImm(8, 8, First & 0xfff), a64::b(Address + 12, Join),
       a64::adrp(8, Address + 16, Second), a64::addImm(8, 8, Second & 0xfff)});
  Text->emit({a64::adr(9, Join, Base), a64::ldrbIndexed(10, 8, 1),
              a64::addShifted(9, 9, 10, 2)});
  const uint64_t Branch = Text->emit(a64::br(9));
  Text->emit({a64::ret(), a64::ret()});
  Functions.push_back({Address, Text->here(), /*IsCode=*/true});
  rewrite({"-v=1"});

  // The instructions of the function suggest the second table. The control
  // flow graph shows that this is not what the register has on all paths.
  EXPECT_TRUE(RejectedFunctions.empty());
  EXPECT_EQ(Reasons[Address], Obstacle::UnknownTable);
  EXPECT_TRUE(usesTable(Branch));
  EXPECT_TRUE(targets(Branch).empty());
  EXPECT_EQ(instructions(block(Address, Branch)), "ADR LDRBBroX ADDXrs BR");
  EXPECT_TRUE(reported(Address, Branch,
                       "the address of the table is not known on all paths"))
      << Output;
  EXPECT_EQ(statistics(), "");
}

TEST_F(JumpTableRewriteTest, TableAddressesOfTwoTables) {
  // The function has two tables and uses one register for their addresses.
  // One path to the second branch leads through the first one, with the
  // address of the first table in the register.
  const uint64_t First = Constants->emitBytes({0, 1, 0xff});
  const uint64_t Second = Constants->emitBytes({0, 1, 0xff});
  const uint64_t Address = Text->here();
  const uint64_t Base1 = Address + 4 * 7;
  const uint64_t OtherWay = Base1 + 4 * 2;
  const uint64_t Join = OtherWay + 4 * 2;
  const uint64_t Base2 = Join + 4 * 4;
  Text->emit(a64::cbz(0, Address, OtherWay));
  emitTableAddress(First);
  emitDispatch(Base1);
  ASSERT_EQ(Text->here(), Base1);
  Text->emit({a64::b(Base1, Join), a64::b(Base1 + 4, Join)});
  ASSERT_EQ(Text->here(), OtherWay);
  emitTableAddress(Second);
  ASSERT_EQ(Text->here(), Join);
  const uint64_t Branch2 = emitDispatch(Base2, /*IndexReg=*/2);
  ASSERT_EQ(Text->here(), Base2);
  Text->emit({a64::ret(), a64::ret()});
  Functions.push_back({Address, Text->here(), /*IsCode=*/true});
  rewrite({"-v=1"});

  EXPECT_TRUE(RejectedFunctions.empty());
  EXPECT_EQ(Reasons[Address], Obstacle::UnknownTable);
  EXPECT_TRUE(reported(Address, Branch2,
                       "the address of the table is not known on all paths"))
      << Output;
  EXPECT_EQ(statistics(), "");
}

TEST_F(JumpTableRewriteTest, TableAddressOfAnotherTable) {
  // The closest instructions before the first branch set the register
  // to the address of the first table, but no way leads from them to the
  // branch. On every path to it the register has the address of the second
  // table, which the second branch uses.
  const uint64_t First = Constants->emitBytes({0, 1, 0xff});
  const uint64_t Second = Constants->emitBytes({0, 1, 0xff});
  const uint64_t Address = Text->here();
  const uint64_t Join = Address + 4 * 4;
  const uint64_t Base1 = Join + 4 * 4;
  const uint64_t Start = Base1 + 4 * 2;
  const uint64_t Base2 = Start + 4 * 8;
  Text->emit(a64::b(Address, Start));
  emitTableAddress(First);
  Text->emit(a64::ret());
  ASSERT_EQ(Text->here(), Join);
  const uint64_t Branch1 = emitDispatch(Base1, /*IndexReg=*/2);
  ASSERT_EQ(Text->here(), Base1);
  Text->emit({a64::ret(), a64::ret()});
  ASSERT_EQ(Text->here(), Start);
  emitTableAddress(Second);
  Text->emit({a64::cbz(0, Start + 8, Join), a64::cbz(3, Start + 12, Join)});
  emitDispatch(Base2);
  ASSERT_EQ(Text->here(), Base2);
  Text->emit({a64::ret(), a64::ret()});
  Functions.push_back({Address, Text->here(), /*IsCode=*/true});
  rewrite({"-v=1"});

  EXPECT_TRUE(RejectedFunctions.empty());
  EXPECT_EQ(Reasons[Address], Obstacle::UnknownTable);
  EXPECT_TRUE(reported(Address, Branch1,
                       "the address of the table is not known on all paths"))
      << Output;
}

TEST_F(JumpTableRewriteTest, TableAddressFromTheCaller) {
  // The instructions that set the register of the table are not on a path
  // from the start of the function to the branch: the function can be
  // entered with any value in the register.
  const uint64_t Table = Constants->emitBytes({0, 1, 0xff});
  const uint64_t Address = Text->here();
  const uint64_t Skip = Address + 4 * 4;
  const uint64_t Join = Skip + 4;
  const uint64_t Base = Join + 4 * 4;
  Text->emit(a64::b(Address, Skip));
  emitTableAddress(Table);
  Text->emit(a64::b(Address + 12, Join));
  ASSERT_EQ(Text->here(), Skip);
  Text->emit(a64::nop());
  ASSERT_EQ(Text->here(), Join);
  const uint64_t Branch = emitDispatch(Base);
  ASSERT_EQ(Text->here(), Base);
  Text->emit({a64::ret(), a64::ret()});
  Functions.push_back({Address, Text->here(), /*IsCode=*/true});
  rewrite({"-v=1"});

  EXPECT_EQ(Reasons[Address], Obstacle::UnknownTable);
  EXPECT_TRUE(reported(Address, Branch,
                       "the address of the table is not known on all paths"))
      << Output;
}

TEST_F(JumpTableRewriteTest, TableAfterAnotherTable) {
  // The first table has no limit and ends where the second one starts. The
  // control flow graph of the function with the second table confirms the
  // address of that table, and with it the size of the first one.
  const uint64_t First = Constants->emitBytes({0, 1});
  const uint64_t Second = Constants->emitBytes({1, 0, 1});
  const Switch A = addSwitch(First, 3, /*Limit=*/0);
  const Switch B = addSwitch(Second, 2, /*Limit=*/0);
  rewrite();

  EXPECT_EQ(Reasons[A.Address], std::nullopt);
  EXPECT_EQ(Reasons[B.Address], std::nullopt);
  EXPECT_EQ(dispatch(A), NewDispatch);
  EXPECT_EQ(dispatch(B), NewDispatch);
  EXPECT_EQ(block(A.Address, A.Branch).succ_size(), 2u);
  EXPECT_EQ(block(B.Address, B.Branch).succ_size(), 2u);
  // Where the branch of such a table goes is not reported to other analyses,
  // also when the table is used.
  EXPECT_TRUE(targets(A.Branch).empty());
  EXPECT_EQ(targets(B.Branch),
            std::vector<uint64_t>({B.Cases[1], B.Cases[0], B.Cases[1]}));
}

TEST_F(JumpTableRewriteTest, TableAfterATableThatIsNotConfirmed) {
  // Three tables that follow each other. The last one is what the
  // instructions of its function suggest, and the control flow graph of that
  // function shows that the register can have another address. So the
  // table before it can continue, and then the one before that.
  const uint64_t Other = Constants->emitBytes({0, 1, 0xff, 0xff});
  const uint64_t First = Constants->emitBytes({0, 1});
  const uint64_t Second = Constants->emitBytes({1, 0});
  const uint64_t Third = Constants->emitBytes({0, 1});
  const Switch A = addSwitch(First, 2, /*Limit=*/0);
  const Switch B = addSwitch(Second, 2, /*Limit=*/0);
  const uint64_t Address = Text->here();
  const uint64_t Join = Address + 4 * 6;
  const uint64_t Base = Join + 4 * 4;
  Text->emit(
      {a64::cbz(0, Address, Address + 16), a64::adrp(8, Address + 4, Other),
       a64::addImm(8, 8, Other & 0xfff), a64::b(Address + 12, Join),
       a64::adrp(8, Address + 16, Third), a64::addImm(8, 8, Third & 0xfff)});
  Text->emit({a64::adr(9, Join, Base), a64::ldrbIndexed(10, 8, 1),
              a64::addShifted(9, 9, 10, 2)});
  Text->emit({a64::br(9), a64::ret(), a64::ret()});
  Functions.push_back({Address, Text->here(), /*IsCode=*/true});
  rewrite({"-v=1"});

  EXPECT_TRUE(RejectedFunctions.empty());
  EXPECT_EQ(Reasons[Address], Obstacle::UnknownTable);
  EXPECT_EQ(Reasons[B.Address], Obstacle::UnknownTable);
  EXPECT_EQ(Reasons[A.Address], Obstacle::UnknownTable);
  EXPECT_EQ(dispatch(A), InputDispatch);
  EXPECT_EQ(dispatch(B), InputDispatch);
  for (const Switch *S : {&A, &B})
    EXPECT_TRUE(
        reported(S->Address, S->Branch, "the size of the table is not known"))
        << Output;
  EXPECT_EQ(statistics(), "");
}

TEST_F(JumpTableRewriteTest, TableAfterATableOfASkippedFunction) {
  // The function with the second table is skipped: it has no control
  // flow graph that could confirm the address of its table, whatever its
  // instructions suggest. The first table can continue.
  const uint64_t First = Constants->emitBytes({0, 1});
  const uint64_t Second = Constants->emitBytes({1, 0, 1});
  const Switch A = addSwitch(First, 3, /*Limit=*/0);
  const Switch B = addSwitch(Second, 2, /*Limit=*/0);
  Functions.back().IsIgnored = true;
  rewrite({"-v=1"});

  EXPECT_TRUE(RejectedFunctions.empty());
  EXPECT_EQ(Reasons[A.Address], Obstacle::UnknownTable);
  EXPECT_TRUE(
      reported(A.Address, A.Branch, "the size of the table is not known"))
      << Output;
  EXPECT_EQ(dispatch(A), InputDispatch);
  EXPECT_TRUE(usesTable(B.Branch));
  EXPECT_TRUE(targets(B.Branch).empty());
  EXPECT_EQ(statistics(), "");
}

/// Tests with a function whose table branch follows a call to a function
/// that does not return.
class JumpTableUnreachedTest : public JumpTableRewriteTest {
protected:
  /// The path from the first instructions of the function to the instructions
  /// of the table branch.
  enum WayTy {
    /// Out of the call only, in the block of the call.
    SameBlock,
    /// Out of the call only, in the block that follows that of the call.
    NextBlock,
    /// Out of the call, and by a branch before the call.
    OtherWay
  };

  /// Add the function.
  void addFunctionWithCall(uint64_t Table, WayTy Way) {
    const uint64_t NoReturn = addFunction({a64::brk(1)});
    Address = Text->here();
    const uint64_t Dispatch = Address + 4 * (Way == NextBlock ? 5 : 4);
    const uint64_t Base = Dispatch + 4 * 4;
    // The address of the table is in a register that calls preserve.
    Text->emit(
        {a64::adrp(20, Address, Table), a64::addImm(20, 20, Table & 0xfff),
         a64::cbz(0, Address + 8, Way == OtherWay ? Dispatch : Base + 4)});
    Call = Text->emit(a64::bl(Address + 12, NoReturn));
    // A branch that ends the block of the call and continues after itself.
    if (Way == NextBlock)
      Text->emit(a64::cbz(2, Address + 16, Dispatch));
    Text->emit({a64::adr(9, Dispatch, Base), a64::ldrbIndexed(10, 20, 1),
                a64::addShifted(9, 9, 10, 2)});
    Branch = Text->emit(a64::br(9));
    Text->emit({a64::ret(), a64::ret()});
    Functions.push_back({Address, Text->here(), /*IsCode=*/true});
  }

  uint64_t Address;
  uint64_t Call;
  uint64_t Branch;
};

TEST_F(JumpTableUnreachedTest, BranchAfterACallThatDoesNotReturn) {
  // The start of the function leads to the table branch only out of a call
  // that does not return: the code gets to the branch in a way that the
  // graph does not have, and the address that the instructions before
  // the call set says nothing about the table of the branch. The table before
  // that address does not end there.
  const uint64_t First = Constants->emitBytes({0, 1});
  const uint64_t Second = Constants->emitBytes({0, 1, 0xff});
  const Switch A = addSwitch(First, 3, /*Limit=*/0);
  addFunctionWithCall(Second, SameBlock);
  rewrite({"-v=1"});

  EXPECT_EQ(Reasons[Address], Obstacle::UnknownTable) << Output;
  EXPECT_TRUE(reported(Address, Branch,
                       "the entries of the function do not lead to the branch"))
      << Output;
  EXPECT_TRUE(targets(Branch).empty());
  EXPECT_EQ(Reasons[A.Address], Obstacle::UnknownTable);
  EXPECT_TRUE(
      reported(A.Address, A.Branch, "the size of the table is not known"))
      << Output;
  EXPECT_EQ(dispatch(A), InputDispatch);
}

TEST_F(JumpTableUnreachedTest, BranchInTheBlockAfterSuchACall) {
  // The same if the branch is in another block than the call.
  const uint64_t Table = Constants->emitBytes({0, 1, 0xff});
  addFunctionWithCall(Table, NextBlock);
  rewrite({"-v=1"});

  EXPECT_EQ(Reasons[Address], Obstacle::UnknownTable) << Output;
  EXPECT_TRUE(reported(Address, Branch,
                       "the entries of the function do not lead to the branch"))
      << Output;
}

TEST_F(JumpTableUnreachedTest, BranchAfterSuchACallAndALandingPad) {
  // A landing pad leads to the branch as well: the code gets there, with
  // whatever is in the register of the table.
  const uint64_t Table = Constants->emitBytes({0, 1, 0xff});
  addFunctionWithCall(Table, NextBlock);
  ChangeGraphs = [&]() {
    // The call can throw to the block of the branch.
    BinaryContext &BC = Image.getBC();
    for (MCInst &Inst : block(Address, Call))
      if (BC.MIB->isCall(Inst))
        BC.MIB->addEHInfo(
            Inst, MCPlus::MCLandingPad(block(Address, Branch).getLabel(), 0));
    function(Address).recomputeLandingPads();
  };
  rewrite({"-v=1"});

  EXPECT_EQ(Reasons[Address], Obstacle::UnknownTable) << Output;
  EXPECT_TRUE(reported(Address, Branch,
                       "the address of the table is not known on all paths"))
      << Output;
}

TEST_F(JumpTableUnreachedTest, BranchAfterSuchACallAndAnotherWay) {
  // The first instructions of the function lead to the branch without the
  // call as well.
  const uint64_t First = Constants->emitBytes({0, 1});
  const uint64_t Second = Constants->emitBytes({0, 1, 0xff});
  const Switch A = addSwitch(First, 2, /*Limit=*/0);
  addFunctionWithCall(Second, OtherWay);
  rewrite({"-v=1"});

  EXPECT_EQ(Reasons[Address], std::nullopt) << Output;
  EXPECT_EQ(block(Address, Branch).succ_size(), 2u);
  EXPECT_EQ(targets(Branch), std::vector<uint64_t>({Branch + 4, Branch + 8}));
  EXPECT_EQ(Reasons[A.Address], std::nullopt);
  EXPECT_EQ(dispatch(A), NewDispatch);
}

TEST_F(JumpTableRewriteTest, TableAfterATableOfAFunctionThatIsEnteredInside) {
  // The graph of the function with the second table confirms that table for the
  // paths to its branch that the graph has. Code that was not examined enters
  // the function at another address: the function is emitted with its table,
  // since its new code is entered only where the graph has an entry, but it
  // shows nothing about its code in the input. The first table can continue,
  // and the destination of the branch of the input is not known.
  const uint64_t First = Constants->emitBytes({0, 1});
  const uint64_t Second = Constants->emitBytes({1, 0, 1});
  const Switch A = addSwitch(First, 3, /*Limit=*/0);
  const Switch B = addSwitch(Second, 2, /*Limit=*/2);
  EnteredInside = {B.Address};
  rewrite({"-v=1"});

  EXPECT_EQ(Reasons[A.Address], Obstacle::UnknownTable);
  EXPECT_TRUE(
      reported(A.Address, A.Branch, "the size of the table is not known"))
      << Output;
  EXPECT_EQ(dispatch(A), InputDispatch);
  EXPECT_EQ(Reasons[B.Address], std::nullopt);
  EXPECT_EQ(dispatch(B), NewDispatch);
  EXPECT_EQ(block(B.Address, B.Branch).succ_size(), 2u);
  EXPECT_TRUE(usesTable(B.Branch));
  EXPECT_TRUE(targets(B.Branch).empty());
}

TEST_F(JumpTableRewriteTest, TableOfAFunctionThatIsEnteredInside) {
  // Without a table that ends at its table, such a function changes
  // nothing for the other functions.
  const uint64_t First = Constants->emitBytes({0, 1, 0xff});
  const uint64_t Second = Constants->emitBytes({1, 0, 0xff});
  const Switch A = addSwitch(First, 2, /*Limit=*/0);
  const Switch B = addSwitch(Second, 2, /*Limit=*/0);
  EnteredInside = {B.Address};
  rewrite();

  EXPECT_EQ(Reasons[A.Address], std::nullopt);
  EXPECT_EQ(dispatch(A), NewDispatch);
  EXPECT_EQ(targets(A.Branch), std::vector<uint64_t>({A.Cases[0], A.Cases[1]}));
  EXPECT_EQ(Reasons[B.Address], std::nullopt);
  EXPECT_EQ(dispatch(B), NewDispatch);
  EXPECT_TRUE(targets(B.Branch).empty());
}

TEST_F(JumpTableRewriteTest, TableAfterATableOfCodeThatIsNotDescribed) {
  // The graph of the function with the second table confirms that table,
  // but the file does not show that the function is code: its bytes can be
  // something else that reads like a function with a jump table.
  const uint64_t First = Constants->emitBytes({0, 1});
  const uint64_t Second = Constants->emitBytes({1, 0, 1});
  const Switch A = addSwitch(First, 3, /*Limit=*/0);
  const Switch B = addSwitch(Second, 2, /*Limit=*/0);
  Functions.back().IsCode = false;
  rewrite({"-v=1"});

  EXPECT_EQ(Reasons[B.Address], std::nullopt);
  EXPECT_EQ(dispatch(B), NewDispatch);
  EXPECT_EQ(Reasons[A.Address], Obstacle::UnknownTable);
  EXPECT_TRUE(
      reported(A.Address, A.Branch, "the size of the table is not known"))
      << Output;
  EXPECT_EQ(dispatch(A), InputDispatch);
}

TEST_F(JumpTableRewriteTest, TableAfterATableOfAFunctionThatIsExamined) {
  // The function with the second table is skipped, and it is given a
  // control flow graph to check its table on. The graph confirms the address
  // of the table, and with it the size of the first one.
  const uint64_t First = Constants->emitBytes({0, 1});
  const uint64_t Second = Constants->emitBytes({1, 0, 1});
  const Switch A = addSwitch(First, 3, /*Limit=*/0);
  const Switch B = addSwitch(Second, 2, /*Limit=*/0);
  Functions.back().IsIgnored = true;
  ExamineSkippedFunctions = true;
  rewrite({"-v=1"});

  EXPECT_EQ(RequestedForExamination, std::vector<uint64_t>({B.Address}));
  EXPECT_TRUE(RejectedFunctions.empty());
  EXPECT_EQ(Reasons[A.Address], std::nullopt);
  EXPECT_EQ(dispatch(A), NewDispatch);
  EXPECT_EQ(block(A.Address, A.Branch).succ_size(), 2u);
  // The skipped function is not changed, and the destination of its branch is
  // known.
  EXPECT_TRUE(function(B.Address).isIgnored());
  EXPECT_FALSE(function(B.Address).hasCFG());
  EXPECT_EQ(Reasons.count(B.Address), 0u);
  EXPECT_EQ(targets(B.Branch),
            std::vector<uint64_t>({B.Cases[1], B.Cases[0], B.Cases[1]}));
  EXPECT_EQ(statistics(),
            "BOLT-INFO: 1 jump tables in 1 functions were analyzed, the limit "
            "of the index gives the number of entries of 0 of them\n");
}

TEST_F(JumpTableRewriteTest,
       TableAfterATableOfAnExaminedFunctionThatIsEntered) {
  // The function with the second table is skipped and is examined, but
  // other code enters it at an address that its graph does not have: the graph
  // confirms nothing about the code of the input.
  const uint64_t First = Constants->emitBytes({0, 1});
  const uint64_t Second = Constants->emitBytes({1, 0, 1});
  const Switch A = addSwitch(First, 3, /*Limit=*/0);
  const Switch B = addSwitch(Second, 2, /*Limit=*/2);
  Functions.back().IsIgnored = true;
  EnteredInside = {B.Address};
  ExamineSkippedFunctions = true;
  rewrite({"-v=1"});

  EXPECT_EQ(RequestedForExamination, std::vector<uint64_t>({B.Address}));
  EXPECT_EQ(ExaminedToConfirm.size(), 1u);
  EXPECT_EQ(Reasons[A.Address], Obstacle::UnknownTable);
  EXPECT_TRUE(
      reported(A.Address, A.Branch, "the size of the table is not known"))
      << Output;
  EXPECT_TRUE(targets(B.Branch).empty());
}

TEST_F(JumpTableRewriteTest, TablesOfTwoFunctionsThatAreExamined) {
  // Three tables that follow each other. The functions with the second and
  // with the third one are skipped. The analysis requests the second
  // function, and when it knows the table of that one, for the third.
  const uint64_t First = Constants->emitBytes({0, 1});
  const uint64_t Second = Constants->emitBytes({1, 0});
  const uint64_t Third = Constants->emitBytes({0, 1, 1});
  const Switch A = addSwitch(First, 2, /*Limit=*/0);
  const Switch B = addSwitch(Second, 2, /*Limit=*/0);
  Functions.back().IsIgnored = true;
  const Switch C = addSwitch(Third, 2, /*Limit=*/0);
  Functions.back().IsIgnored = true;
  ExamineSkippedFunctions = true;
  rewrite();

  EXPECT_EQ(RequestedForExamination,
            std::vector<uint64_t>({B.Address, C.Address}));
  EXPECT_EQ(Reasons[A.Address], std::nullopt);
  EXPECT_EQ(dispatch(A), NewDispatch);
  EXPECT_EQ(block(A.Address, A.Branch).succ_size(), 2u);
}

TEST_F(JumpTableRewriteTest, TableAfterATableThatAnExaminedFunctionRefutes) {
  // The same three tables. The graph of the third function shows that the
  // register of its table can have another address: the second function
  // does not confirm its table, and the first one is skipped.
  const uint64_t Other = Constants->emitBytes({0, 1, 0xff, 0xff});
  const uint64_t First = Constants->emitBytes({0, 1});
  const uint64_t Second = Constants->emitBytes({1, 0});
  const uint64_t Third = Constants->emitBytes({0, 1});
  const Switch A = addSwitch(First, 2, /*Limit=*/0);
  const Switch B = addSwitch(Second, 2, /*Limit=*/0);
  Functions.back().IsIgnored = true;
  const uint64_t Address = Text->here();
  const uint64_t Join = Address + 4 * 6;
  const uint64_t Base = Join + 4 * 4;
  Text->emit(
      {a64::cbz(0, Address, Address + 16), a64::adrp(8, Address + 4, Other),
       a64::addImm(8, 8, Other & 0xfff), a64::b(Address + 12, Join),
       a64::adrp(8, Address + 16, Third), a64::addImm(8, 8, Third & 0xfff)});
  Text->emit({a64::adr(9, Join, Base), a64::ldrbIndexed(10, 8, 1),
              a64::addShifted(9, 9, 10, 2)});
  const uint64_t Branch = Text->emit(a64::br(9));
  Text->emit({a64::ret(), a64::ret()});
  Functions.push_back({Address, Text->here(), /*IsCode=*/true});
  Functions.back().IsIgnored = true;
  ExamineSkippedFunctions = true;
  rewrite({"-v=1"});

  EXPECT_EQ(RequestedForExamination,
            std::vector<uint64_t>({B.Address, Address}));
  EXPECT_EQ(Reasons[A.Address], Obstacle::UnknownTable);
  EXPECT_TRUE(
      reported(A.Address, A.Branch, "the size of the table is not known"))
      << Output;
  EXPECT_EQ(dispatch(A), InputDispatch);
  EXPECT_TRUE(targets(B.Branch).empty());
  EXPECT_TRUE(targets(Branch).empty());
}

TEST_F(JumpTableRewriteTest, TableAfterATableThatCannotBeExamined) {
  // Two functions that are skipped use the second table as theirs: the
  // analysis registers nothing with the one that it requests, and the first
  // table has no known size.
  const uint64_t First = Constants->emitBytes({0, 1});
  const uint64_t Second = Constants->emitBytes({1, 0, 1});
  const Switch A = addSwitch(First, 3, /*Limit=*/0);
  const Switch B = addSwitch(Second, 2, /*Limit=*/0);
  Functions.back().IsIgnored = true;
  const Switch C = addSwitch(Second, 2, /*Limit=*/0);
  Functions.back().IsIgnored = true;
  ExamineSkippedFunctions = true;
  rewrite();

  EXPECT_EQ(RequestedForExamination, std::vector<uint64_t>({C.Address}));
  EXPECT_TRUE(ExaminedToConfirm.empty());
  EXPECT_TRUE(function(C.Address).jumpTables().empty());
  EXPECT_EQ(Reasons[A.Address], Obstacle::UnknownTable);
  EXPECT_EQ(dispatch(A), InputDispatch);
  EXPECT_TRUE(targets(B.Branch).empty());
  EXPECT_TRUE(targets(C.Branch).empty());
}

TEST_F(JumpTableRewriteTest, FunctionsNotRequestedForExamination) {
  // The analysis requests a function that is skipped only if the table
  // of a function with known tables ends at one of its tables, and only if
  // the file describes the function as code.
  const uint64_t First = Constants->emitBytes({0, 1});
  const uint64_t Second = Constants->emitBytes({1, 0, 0xff});
  const uint64_t Third = Constants->emitBytes({0, 1});
  const uint64_t Fourth = Constants->emitBytes({1, 0, 1});
  const Switch A = addSwitch(First, 2, /*Limit=*/2);
  // No table ends at the table of this function.
  const Switch B = addSwitch(Second, 2, /*Limit=*/0);
  Functions.back().IsIgnored = true;
  const Switch C = addSwitch(Third, 2, /*Limit=*/0);
  // The file says that the bytes of this function are not code: it is not
  // examined, and the table before its table continues.
  const Switch D = addSwitch(Fourth, 2, /*Limit=*/0);
  Functions.back().IsIgnored = true;
  Functions.back().IsCode = false;
  // The function with the table that this table ends at has a graph.
  Constants->emitBytes({0xff});
  const uint64_t Fifth = Constants->emitBytes({0, 1});
  const uint64_t Sixth = Constants->emitBytes({1, 0, 1});
  const Switch E = addSwitch(Fifth, 3, /*Limit=*/0);
  const Switch F = addSwitch(Sixth, 2, /*Limit=*/0);
  ExamineSkippedFunctions = true;
  // A caller that queries anyway gets a negative result.
  ChangeGraphs = [&]() {
    EXPECT_FALSE(Analysis->examine(function(A.Address)));
    EXPECT_FALSE(Analysis->examine(function(B.Address)));
    EXPECT_FALSE(Analysis->examine(function(D.Address)));
    EXPECT_FALSE(Analysis->examine(function(F.Address)));
  };
  rewrite();

  EXPECT_TRUE(RequestedForExamination.empty());
  EXPECT_EQ(Reasons[A.Address], std::nullopt);
  EXPECT_EQ(Reasons[C.Address], std::nullopt);
  EXPECT_EQ(Reasons[E.Address], std::nullopt);
  EXPECT_EQ(block(E.Address, E.Branch).succ_size(), 2u);
  EXPECT_EQ(targets(C.Branch),
            std::vector<uint64_t>(
                {C.Cases[0], C.Cases[1], C.Cases[1], C.Cases[0], C.Cases[1]}));
  EXPECT_TRUE(targets(B.Branch).empty());
  EXPECT_FALSE(usesTable(D.Branch));
}

/// Tests with a function that a case of another function calls, and that
/// branches through a table of its own with other registers. Its cases do
/// not read the registers of the caller's branch.
class JumpTableCalleeTest : public JumpTableRewriteTest {
protected:
  /// Add the functions. Return the one with the call.
  Switch addFunctions(bool CalleeIsSkipped) {
    const uint64_t Table = Constants->emitBytes({0, 1, 0xff});
    Callee = Text->here();
    const uint64_t Base = Callee + 4 * 6;
    Text->emit({a64::adrp(8, Callee, Table), a64::addImm(8, 8, Table & 0xfff),
                a64::adr(11, Callee + 8, Base), a64::ldrbIndexed(12, 8, 1),
                a64::addShifted(11, 11, 12, 2)});
    CalleeBranch = Text->emit(a64::br(11));
    Text->emit({a64::ret(), a64::ret()});
    Functions.push_back({Callee, Text->here(), /*IsCode=*/true});
    Functions.back().IsIgnored = CalleeIsSkipped;
    return addSwitchOf(
        {body({a64::ret()}), {call(Callee), {a64::ret(), std::nullopt}}},
        /*Limit=*/2);
  }

  uint64_t Callee;
  uint64_t CalleeBranch;
};

TEST_F(JumpTableCalleeTest, CalleeWithAConfirmedTable) {
  // The graph of the function that is called confirms its table: where its
  // branch goes is known, and nothing there reads the two registers.
  const Switch S = addFunctions(/*CalleeIsSkipped=*/false);
  rewrite();

  EXPECT_EQ(targets(CalleeBranch),
            std::vector<uint64_t>({CalleeBranch + 4, CalleeBranch + 8}));
  EXPECT_EQ(Reasons[S.Address], std::nullopt);
  EXPECT_EQ(dispatch(S), NewDispatch);
  EXPECT_FALSE(setsInputAddresses(S));
}

TEST_F(JumpTableCalleeTest, CalleeThatIsEnteredInside) {
  // The graph of the function that is called confirms its table, but code
  // that was not examined enters the function after its start: where the
  // branch goes for that code is not known, so a case that only it gets to
  // can read the two registers.
  const Switch S = addFunctions(/*CalleeIsSkipped=*/false);
  EnteredInside = {Callee};
  rewrite();

  EXPECT_TRUE(usesTable(CalleeBranch));
  EXPECT_TRUE(targets(CalleeBranch).empty());
  EXPECT_EQ(Reasons[Callee], std::nullopt);
  EXPECT_EQ(Reasons[S.Address], std::nullopt);
  EXPECT_TRUE(setsInputAddresses(S));
}

TEST_F(JumpTableCalleeTest, SkippedCalleeNotRequestedForExamination) {
  // No table ends at the table of the function that is called: the analysis
  // does not request the function, and the destination of its branch stays
  // unknown.
  const Switch S = addFunctions(/*CalleeIsSkipped=*/true);
  ExamineSkippedFunctions = true;
  rewrite();

  EXPECT_TRUE(RequestedForExamination.empty());
  EXPECT_TRUE(targets(CalleeBranch).empty());
  EXPECT_TRUE(setsInputAddresses(S));
}

TEST_F(JumpTableCalleeTest, SkippedCallee) {
  // The function that is called is skipped: where its branch goes is
  // not known, so the code there can read the two registers.
  const Switch S = addFunctions(/*CalleeIsSkipped=*/true);
  rewrite();

  EXPECT_TRUE(usesTable(CalleeBranch));
  EXPECT_TRUE(targets(CalleeBranch).empty());
  EXPECT_EQ(Reasons[S.Address], std::nullopt);
  EXPECT_EQ(dispatch(S), "ADRP ADDXri ADRP ADDXri LDRSWroX ADDXrs LDRBBroX BR");
  EXPECT_TRUE(setsInputAddresses(S));
}

} // namespace

#endif // AARCH64_AVAILABLE
