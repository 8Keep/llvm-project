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

using namespace llvm;
using namespace llvm::bolt;

namespace {

using SectionKind = AArch64TestImage::SectionKind;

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
  /// disassembled: none of them is going to be emitted.
  void analyze() {
    createFunctions();
    Analysis = std::make_unique<JumpTableBoundsAnalysis>(Image.getBC());
    Analysis->analyze();
  }

  /// Complete the image and run the analysis the way a rewriter does: the
  /// functions that are not skipped are disassembled.
  void examine() {
    createFunctions();
    BinaryContext &BC = Image.getBC();
    for (BinaryFunction *Function : Examined)
      consumeError(Function->disassemble());
    Analysis = std::make_unique<JumpTableBoundsAnalysis>(BC);
    Analysis->analyze();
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
  std::unique_ptr<JumpTableBoundsAnalysis> Analysis;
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
}

TEST_F(JumpTableBoundsAnalysisTest, SkippedFunction) {
  // A function that is skipped is not disassembled either.
  const uint64_t Table = Constants->emitBytes({0, 1, 2, 3, 0, 1});
  const Switch S = addSwitch(Table, 4, /*Limit=*/4);
  Functions.back().IsIgnored = true;
  examine();

  EXPECT_TRUE(usesTable(S.Branch));
  EXPECT_TRUE(targets(S.Branch).empty());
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
}

} // namespace

#endif // AARCH64_AVAILABLE
