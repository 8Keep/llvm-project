//===- bolt/unittests/Passes/EntryValueAnalysis.cpp -----------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifdef AARCH64_AVAILABLE

#include "bolt/Passes/EntryValueAnalysis.h"
#include "AArch64Subtarget.h"
#include "AArch64TestImage.h"
#include "MCTargetDesc/AArch64MCTargetDesc.h"
#include "gtest/gtest.h"
#include <map>
#include <set>

using namespace llvm;
using namespace llvm::bolt;

namespace {

using Fate = EntryValueAnalysis::Fate;

/// An image with a stub for a function of another image and a section of
/// code that the tests fill with functions.
class EntryValueAnalysisTest : public testing::Test {
protected:
  void SetUp() override {
    AArch64TestImage::Section &Stubs = Image.addSection(".stubs", 0x1000);
    Stub = Stubs.emit(
        {a64::adrp(16, 0x1000, 0x8000), a64::ldr(16, 16), a64::br(16)});
    Text = &Image.addSection(".text", 0x2000);
    // Functions that the code of the tests calls or branches to.
    Return = addFunction({a64::ret()});
    Reads = addFunction({a64::mov(1, 16), a64::ret()});
    Writes = addFunction({a64::movImm(16, 0), a64::ret()});
    Trap = addFunction({a64::brk(1)});
  }

  /// The address of the next function.
  uint64_t here() const { return Text->here(); }

  /// Add a function with the instructions \p Words after the last one and
  /// return its address.
  uint64_t addFunction(std::initializer_list<uint32_t> Words) {
    FunctionList.push_back({here(), Words.size()});
    return Text->emit(Words);
  }

  /// Add code that is not a function and return its address.
  uint64_t addCode(std::initializer_list<uint32_t> Words) {
    return Text->emit(Words);
  }

  /// Add a function of \p NumNops no-ops and the
  /// instruction \p Last, and return its address.
  uint64_t addLongFunction(unsigned NumNops, uint32_t Last) {
    const uint64_t Address = here();
    FunctionList.push_back({Address, NumNops + 1});
    for (unsigned I = 0; I < NumNops; ++I)
      Text->emit(a64::nop());
    Text->emit(Last);
    return Address;
  }

  /// Complete the image.
  void analyze() {
    ASSERT_TRUE(Image.create());
    BinaryContext &BC = Image.getBC();
    BC.getCodeEvidence().addImportStub(Stub);
    for (const auto &[Address, NumWords] : FunctionList)
      Image.addFunction("function_" + utohexstr(Address), Address, NumWords);
    // The register with the number of a system call, the way a rewriter of
    // files for Darwin names it.
    if (!SystemCallNumberReg)
      SystemCallNumberReg = *BC.MRI->getLLVMRegNum(16, /*isEH=*/false);
    Values = std::make_unique<EntryValueAnalysis>(BC, JumpTables,
                                                  SystemCallNumberReg);
  }

  /// Return what the code at \p Address does with the value of the register
  /// that a stub for a far branch changes, which is neither an argument nor
  /// preserved by functions.
  Fate fate(uint64_t Address, MCPhysReg Reg = AArch64::X16) {
    return Values->getFate(Address, Reg);
  }

  /// The jump tables of the code of a test: none, unless the test adds one.
  struct Tables final : JumpTableTargets {
    bool getBranchTargets(uint64_t Address,
                          ArrayRef<uint64_t> &Targets) const override {
      const auto Branch = Branches.find(Address);
      if (Branch == Branches.end())
        return false;
      Targets = Branch->second;
      return true;
    }

    bool isTableBase(uint64_t Address) const override {
      return Bases.count(Address);
    }

    /// The targets of the branches that use a table, by the addresses of the
    /// branches.
    std::map<uint64_t, std::vector<uint64_t>> Branches;
    /// The instructions that set the address which the entries of a table
    /// are relative to.
    std::set<uint64_t> Bases;
  };

  AArch64TestImage Image;
  AArch64TestImage::Section *Text;
  uint64_t Stub, Return, Reads, Writes, Trap;
  Tables JumpTables;
  MCPhysReg SystemCallNumberReg = 0;
  std::unique_ptr<EntryValueAnalysis> Values;

private:
  std::vector<std::pair<uint64_t, uint64_t>> FunctionList;
};

TEST_F(EntryValueAnalysisTest, StraightCode) {
  const uint64_t DebuggerTrap = addFunction({a64::brk(0xf000), a64::ret()});
  // One path through the function gives the register another value.
  uint64_t Address = here();
  const uint64_t WritesOnOnePath = addFunction(
      {a64::cbz(0, Address, Address + 8), a64::movImm(16, 0), a64::ret()});
  // Both paths do.
  Address = here();
  const uint64_t WritesOnBothPaths =
      addFunction({a64::cbz(0, Address, Address + 12), a64::movImm(16, 0),
                   a64::ret(), a64::movImm(16, 1), a64::ret()});
  // A read on the way that the branch takes.
  Address = here();
  const uint64_t ReadsOnOnePath =
      addFunction({a64::cbz(0, Address, Address + 8), a64::ret(),
                   a64::mov(1, 16), a64::ret()});
  // A branch to an address that the code computed.
  const uint64_t ReturnsElsewhere = addFunction({a64::retReg(1)});
  // The code changes the address that it returns to.
  const uint64_t SetsLinkRegister = addFunction({a64::mov(30, 1), a64::ret()});
  // A system call has its number in x16 and its arguments in x0 to x7.
  const uint64_t SystemCall = addFunction({a64::svc(), a64::ret()});
  analyze();

  EXPECT_EQ(fate(Return), Fate::Survives);
  EXPECT_EQ(fate(Reads), Fate::Read);
  EXPECT_EQ(fate(Writes), Fate::Written);
  EXPECT_EQ(fate(Trap), Fate::Written);
  EXPECT_EQ(fate(DebuggerTrap), Fate::Survives);
  EXPECT_EQ(fate(WritesOnOnePath), Fate::Survives);
  EXPECT_EQ(fate(WritesOnBothPaths), Fate::Written);
  EXPECT_EQ(fate(ReadsOnOnePath), Fate::Read);
  EXPECT_EQ(fate(ReturnsElsewhere), Fate::Read);
  EXPECT_EQ(fate(SetsLinkRegister), Fate::Read);
  EXPECT_EQ(fate(SystemCall), Fate::Read);
  EXPECT_EQ(fate(SystemCall, AArch64::X0), Fate::Read);
  EXPECT_EQ(fate(SystemCall, AArch64::X9), Fate::Survives);

  // Other registers.
  EXPECT_EQ(fate(Reads, AArch64::X9), Fate::Survives);
  EXPECT_EQ(fate(Reads, AArch64::X1), Fate::Written);
  EXPECT_EQ(fate(Writes, AArch64::X9), Fate::Survives);
  EXPECT_EQ(fate(WritesOnOnePath, AArch64::X0), Fate::Read);
  // A part of the register.
  EXPECT_EQ(fate(Reads, AArch64::W16), Fate::Read);
  EXPECT_EQ(fate(Writes, AArch64::W16), Fate::Written);
  // The result does not change.
  EXPECT_EQ(fate(WritesOnOnePath), Fate::Survives);
}

TEST_F(EntryValueAnalysisTest, CodeThatIsNotFollowed) {
  const uint64_t NoFunction = addCode({a64::ret()});
  // A word that is not an instruction, in a function.
  const uint64_t NoInstruction =
      addFunction({a64::nop(), 0x00010000, a64::ret()});
  analyze();
  // Code that is not known to consist of instructions.
  EXPECT_EQ(fate(NoFunction), Fate::Read);
  EXPECT_EQ(fate(NoInstruction), Fate::Read);
  EXPECT_EQ(fate(NoInstruction + 8), Fate::Survives);
  EXPECT_EQ(fate(Return + 2), Fate::Read);
  EXPECT_EQ(fate(0x100000), Fate::Read);
  EXPECT_EQ(fate(0), Fate::Read);
}

TEST_F(EntryValueAnalysisTest, ImportStubs) {
  analyze();
  // The stub loads the address of the function into x16. The function is
  // assumed to follow the rules for calls: it can read a register that passes
  // an argument and one that functions preserve.
  EXPECT_EQ(fate(Stub, AArch64::X16), Fate::Written);
  EXPECT_EQ(fate(Stub, AArch64::W16), Fate::Written);
  EXPECT_EQ(fate(Stub, AArch64::X0), Fate::Read);
  EXPECT_EQ(fate(Stub, AArch64::X8), Fate::Read);
  EXPECT_EQ(fate(Stub, AArch64::X19), Fate::Read);
  EXPECT_EQ(fate(Stub, AArch64::X9), Fate::Survives);
  EXPECT_EQ(fate(Stub, AArch64::X17), Fate::Survives);
}

TEST_F(EntryValueAnalysisTest, Calls) {
  uint64_t Address = here();
  const uint64_t CallsReturn =
      addFunction({a64::bl(Address, Return), a64::ret()});
  Address = here();
  const uint64_t CallsReads =
      addFunction({a64::bl(Address, Reads), a64::ret()});
  // The value does not get after the call.
  Address = here();
  const uint64_t CallsWrites =
      addFunction({a64::bl(Address, Writes), a64::mov(1, 16), a64::ret()});
  // The call does not return.
  Address = here();
  const uint64_t CallsTrap =
      addFunction({a64::bl(Address, Trap), a64::mov(1, 16), a64::ret()});
  // The same for a register that the function which is called would
  // preserve if it returned.
  Address = here();
  const uint64_t CallsTrapAndReadsPreserved =
      addFunction({a64::bl(Address, Trap), a64::mov(1, 19), a64::ret()});
  Address = here();
  const uint64_t CallsReturnAndReadsPreserved =
      addFunction({a64::bl(Address, Return), a64::mov(1, 19), a64::ret()});
  // A function returns with the value that a register which it has to
  // preserve had when it was called.
  const uint64_t Writes19 = addFunction({a64::movImm(19, 0), a64::ret()});
  Address = here();
  const uint64_t CallsWrites19 =
      addFunction({a64::bl(Address, Writes19), a64::ret()});
  Address = here();
  const uint64_t CallsStub = addFunction({a64::bl(Address, Stub), a64::ret()});
  // A call through a pointer keeps the rules for calls.
  const uint64_t CallsPointer = addFunction({a64::blr(8), a64::ret()});
  // A function that calls itself.
  Address = here();
  const uint64_t Recursive =
      addFunction({a64::cbz(0, Address, Address + 8),
                   a64::bl(Address + 4, Address), a64::ret()});
  Address = here();
  const uint64_t RecursiveReader =
      addFunction({a64::cbz(0, Address, Address + 12),
                   a64::bl(Address + 4, Address), a64::mov(1, 16), a64::ret()});
  analyze();

  EXPECT_EQ(fate(CallsReturn), Fate::Survives);
  EXPECT_EQ(fate(CallsReads), Fate::Read);
  EXPECT_EQ(fate(CallsWrites), Fate::Written);
  EXPECT_EQ(fate(CallsTrap), Fate::Written);
  EXPECT_EQ(fate(CallsTrapAndReadsPreserved, AArch64::X19), Fate::Written);
  EXPECT_EQ(fate(CallsReturnAndReadsPreserved, AArch64::X19), Fate::Read);
  EXPECT_EQ(fate(Writes19, AArch64::X19), Fate::Written);
  EXPECT_EQ(fate(CallsWrites19, AArch64::X19), Fate::Survives);
  EXPECT_EQ(fate(CallsStub), Fate::Written);
  EXPECT_EQ(fate(CallsStub, AArch64::X0), Fate::Read);
  EXPECT_EQ(fate(CallsStub, AArch64::X9), Fate::Survives);
  EXPECT_EQ(fate(CallsPointer), Fate::Survives);
  EXPECT_EQ(fate(CallsPointer, AArch64::X0), Fate::Read);
  EXPECT_EQ(fate(CallsPointer, AArch64::X19), Fate::Read);
  EXPECT_EQ(fate(CallsPointer, AArch64::X8), Fate::Read);
  EXPECT_EQ(fate(Recursive), Fate::Survives);
  EXPECT_EQ(fate(RecursiveReader), Fate::Read);
}

TEST_F(EntryValueAnalysisTest, Branches) {
  uint64_t Address = here();
  const uint64_t ToReturn = addFunction({a64::b(Address, Return)});
  Address = here();
  const uint64_t ToReads = addFunction({a64::b(Address, Reads)});
  Address = here();
  const uint64_t ToWrites = addFunction({a64::b(Address, Writes)});
  // A conditional branch to other code.
  Address = here();
  const uint64_t MayGoToReads = addFunction(
      {a64::cbz(0, Address, Reads), a64::movImm(16, 0), a64::ret()});
  Address = here();
  const uint64_t MayGoToReturn = addFunction(
      {a64::cbz(0, Address, Return), a64::movImm(16, 0), a64::ret()});
  // Execution continues with what follows the function.
  const uint64_t FallsIntoReads = addFunction({a64::nop()});
  addFunction({a64::mov(1, 16), a64::ret()});
  const uint64_t FallsIntoWrites = addFunction({a64::nop()});
  addFunction({a64::movImm(16, 0), a64::ret()});
  analyze();

  EXPECT_EQ(fate(ToReturn), Fate::Survives);
  EXPECT_EQ(fate(ToReads), Fate::Read);
  EXPECT_EQ(fate(ToWrites), Fate::Written);
  EXPECT_EQ(fate(MayGoToReads), Fate::Read);
  EXPECT_EQ(fate(MayGoToReturn), Fate::Survives);
  EXPECT_EQ(fate(FallsIntoReads), Fate::Read);
  EXPECT_EQ(fate(FallsIntoWrites), Fate::Written);
}

TEST_F(EntryValueAnalysisTest, BranchesToRegisters) {
  // The register has the value that the function was entered with: the
  // branch is treated as a call that ends the function.
  const uint64_t ToPointerOfCaller = addFunction({a64::nop(), a64::br(1)});
  // The pointer is loaded from a fixed place of an object.
  const uint64_t ToLoadedPointer = addFunction({a64::ldr(1, 2, 8), a64::br(1)});
  const uint64_t ToMovedPointer = addFunction({a64::mov(1, 4), a64::br(1)});
  // The code computed the address, or loaded it from a table.
  const uint64_t ToComputedAddress =
      addFunction({a64::addReg(1, 2, 3), a64::br(1)});
  const uint64_t ToTableEntry =
      addFunction({a64::ldrIndexed(1, 2, 3), a64::br(1)});
  analyze();

  EXPECT_EQ(fate(ToPointerOfCaller), Fate::Survives);
  EXPECT_EQ(fate(ToPointerOfCaller, AArch64::X0), Fate::Read);
  EXPECT_EQ(fate(ToPointerOfCaller, AArch64::X19), Fate::Read);
  EXPECT_EQ(fate(ToLoadedPointer), Fate::Survives);
  EXPECT_EQ(fate(ToMovedPointer), Fate::Survives);
  EXPECT_EQ(fate(ToComputedAddress), Fate::Read);
  EXPECT_EQ(fate(ToTableEntry), Fate::Read);
}

TEST_F(EntryValueAnalysisTest, AddressesThatTheCodeSets) {
  // The code that a linker inserts for a branch that does not reach its
  // target.
  uint64_t Address = here();
  const uint64_t ThunkToReads =
      addFunction({a64::adrp(17, Address, Reads),
                   a64::addImm(17, 17, Reads & 0xfff), a64::br(17)});
  Address = here();
  const uint64_t ThunkToReturn =
      addFunction({a64::adrp(17, Address, Return),
                   a64::addImm(17, 17, Return & 0xfff), a64::br(17)});
  // An address that is set and called.
  Address = here();
  const uint64_t SetsAndCallsReads =
      addFunction({a64::adr(17, Address, Reads), a64::blr(17), a64::ret()});
  Address = here();
  const uint64_t SetsAndCallsReturn = addFunction(
      {a64::adr(17, Address, Return), a64::nop(), a64::blr(17), a64::ret()});
  // An address inside a function: code that is entered there
  // is not examined.
  Address = here();
  const uint64_t FormsInteriorAddress =
      addFunction({a64::adr(1, Address, Reads + 4), a64::ret()});
  Address = here();
  const uint64_t FormsFunctionAddress =
      addFunction({a64::adr(1, Address, Reads), a64::ret()});
  analyze();

  EXPECT_EQ(fate(ThunkToReads), Fate::Read);
  EXPECT_EQ(fate(ThunkToReturn), Fate::Survives);
  EXPECT_EQ(fate(ThunkToReads, AArch64::X17), Fate::Written);
  EXPECT_EQ(fate(SetsAndCallsReads), Fate::Read);
  EXPECT_EQ(fate(SetsAndCallsReturn), Fate::Survives);
  EXPECT_EQ(fate(FormsInteriorAddress), Fate::Read);
  EXPECT_EQ(fate(FormsFunctionAddress), Fate::Survives);
}

TEST_F(EntryValueAnalysisTest, SystemCallRegister) {
  // The creator of the analysis names the register that has the number of a
  // system call: x8 on Linux.
  const uint64_t SystemCall =
      addFunction({a64::svc(0), a64::movImm(16, 0), a64::ret()});
  SystemCallNumberReg = AArch64::X8;
  analyze();

  EXPECT_EQ(fate(SystemCall), Fate::Written);
  EXPECT_EQ(fate(SystemCall, AArch64::X8), Fate::Read);
  EXPECT_EQ(fate(SystemCall, AArch64::X0), Fate::Read);
}

TEST_F(EntryValueAnalysisTest, JumpTables) {
  // A branch that takes its destination from a jump table goes to the
  // entries of the table, which are in the function.
  const uint64_t ToCases = addFunction(
      {a64::nop(), a64::br(9), a64::movImm(16, 0), a64::ret(), a64::ret()});
  JumpTables.Branches[ToCases + 4] = {ToCases + 8, ToCases + 16};
  const uint64_t ToCaseThatReads =
      addFunction({a64::br(9), a64::ret(), a64::mov(1, 16), a64::ret()});
  JumpTables.Branches[ToCaseThatReads] = {ToCaseThatReads + 4,
                                          ToCaseThatReads + 8};
  // The branch uses a table, and where it goes is not known.
  const uint64_t ToUnknownCases = addFunction({a64::br(9), a64::ret()});
  JumpTables.Branches[ToUnknownCases] = {};
  // The instruction that sets the address which the entries of a table are
  // relative to forms an address inside the function. The
  // code there is examined as a destination of the branch.
  uint64_t Address = here();
  const uint64_t SetsBase =
      addFunction({a64::adr(9, Address, Address + 8), a64::br(9), a64::ret()});
  JumpTables.Bases.insert(SetsBase);
  JumpTables.Branches[SetsBase + 4] = {SetsBase + 8};
  Address = here();
  const uint64_t SetsOtherAddress =
      addFunction({a64::adr(9, Address, Address + 8), a64::br(9), a64::ret()});
  JumpTables.Branches[SetsOtherAddress + 4] = {SetsOtherAddress + 8};
  analyze();

  EXPECT_EQ(fate(ToCases), Fate::Survives);
  EXPECT_EQ(fate(ToCaseThatReads), Fate::Read);
  EXPECT_EQ(fate(ToUnknownCases), Fate::Read);
  EXPECT_EQ(fate(SetsBase), Fate::Survives);
  EXPECT_EQ(fate(SetsOtherAddress), Fate::Read);
}

TEST_F(EntryValueAnalysisTest, LandingPads) {
  // If a function that the code calls throws, a register that functions
  // preserve has its value at the landing pads of the code, which are not
  // examined.
  const uint64_t WithExceptionTable = addFunction({a64::nop(), a64::ret()});
  analyze();
  Image.getBC()
      .getBinaryFunctionAtAddress(WithExceptionTable)
      ->setLSDAAddress(0x9000);
  EXPECT_EQ(fate(WithExceptionTable, AArch64::X19), Fate::Read);
  EXPECT_EQ(fate(WithExceptionTable, AArch64::X16), Fate::Survives);
  EXPECT_EQ(fate(Return, AArch64::X19), Fate::Survives);
}

TEST_F(EntryValueAnalysisTest, PointersOfTheCaller) {
  // A branch to a register is treated as a call that ends the function if
  // the register has the value that the function was entered with. The
  // instruction that sets the register is looked for in the 64 instructions
  // before the branch.
  const uint64_t StartInReach = addLongFunction(64, a64::br(1));
  const uint64_t StartOutOfReach = addLongFunction(65, a64::br(1));
  // Four moves between registers are followed.
  const uint64_t FourMoves =
      addFunction({a64::mov(4, 5), a64::mov(3, 4), a64::mov(2, 3),
                   a64::mov(1, 2), a64::br(1)});
  const uint64_t FiveMoves =
      addFunction({a64::mov(5, 6), a64::mov(4, 5), a64::mov(3, 4),
                   a64::mov(2, 3), a64::mov(1, 2), a64::br(1)});
  // The pointer is loaded, then moved.
  const uint64_t LoadedAndMoved =
      addFunction({a64::ldr(2, 0, 16), a64::mov(1, 2), a64::br(1)});
  const uint64_t ComputedAndMoved =
      addFunction({a64::addReg(2, 3, 4), a64::mov(1, 2), a64::br(1)});
  analyze();

  EXPECT_EQ(fate(StartInReach), Fate::Survives);
  EXPECT_EQ(fate(StartOutOfReach), Fate::Read);
  EXPECT_EQ(fate(FourMoves), Fate::Survives);
  EXPECT_EQ(fate(FiveMoves), Fate::Read);
  EXPECT_EQ(fate(LoadedAndMoved), Fate::Survives);
  EXPECT_EQ(fate(ComputedAndMoved), Fate::Read);
}

TEST_F(EntryValueAnalysisTest, NestingLimit) {
  // Functions that branch to the next one. The last one returns.
  constexpr unsigned NumFunctions = 40;
  const uint64_t First = here();
  for (unsigned I = 0; I + 1 < NumFunctions; ++I)
    addFunction({a64::b(First + 4 * I, First + 4 * I + 4)});
  addFunction({a64::ret()});
  analyze();
  auto function = [&](unsigned Index) { return First + 4 * Index; };

  // Branches to other code are followed 32 deep. Code that is not examined
  // can read the value.
  EXPECT_EQ(fate(function(0)), Fate::Read);
  // What is found about code without reaching the limit is kept, so the
  // limit is not reached for a later query about code before it.
  EXPECT_EQ(fate(function(20)), Fate::Survives);
  EXPECT_EQ(fate(function(1)), Fate::Survives);
  // The result of an earlier query does not change.
  EXPECT_EQ(fate(function(0)), Fate::Read);

  // The last function is 33 deep from the first of these two, and 32 deep
  // from the second one.
  EntryValueAnalysis TooDeep(Image.getBC(), JumpTables, AArch64::X16);
  EXPECT_EQ(TooDeep.getFate(function(NumFunctions - 34), AArch64::X16),
            Fate::Read);
  EntryValueAnalysis DeepEnough(Image.getBC(), JumpTables, AArch64::X16);
  EXPECT_EQ(DeepEnough.getFate(function(NumFunctions - 33), AArch64::X16),
            Fate::Survives);
}

TEST_F(EntryValueAnalysisTest, InstructionLimit) {
  // 65,536 instructions are examined for one query.
  constexpr unsigned Limit = 1 << 16;
  const uint64_t AtTheLimit = addLongFunction(Limit - 1, a64::ret());
  const uint64_t OverTheLimit = addLongFunction(Limit, a64::ret());
  analyze();
  EXPECT_EQ(fate(AtTheLimit), Fate::Survives);
  EXPECT_EQ(fate(OverTheLimit), Fate::Read);
  // What was examined for one query does not count for the next one.
  EXPECT_EQ(fate(AtTheLimit, AArch64::X9), Fate::Survives);
}

} // namespace

#endif // AARCH64_AVAILABLE
