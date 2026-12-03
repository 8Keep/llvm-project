//===- bolt/unittests/Passes/FarStubSafety.cpp ----------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifdef AARCH64_AVAILABLE

#include "bolt/Passes/FarStubSafety.h"
#include "AArch64TestImage.h"
#include "bolt/Utils/CommandLineOpts.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace llvm::bolt;

namespace {

/// An image with a stub for a function of another image and a section of
/// code that the tests fill.
class FarStubSafetyTest : public testing::Test {
protected:
  void SetUp() override {
    AArch64TestImage::Section &Stubs = Image.addSection(".stubs", 0x1000);
    Stub = Stubs.emit(
        {a64::adrp(16, 0x1000, 0x8000), a64::ldr(16, 16), a64::br(16)});
    Text = &Image.addSection(".text", 0x2000);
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

  /// Add a function like addFunction() that is going to be emitted.
  uint64_t addOutputFunction(std::initializer_list<uint32_t> Words) {
    OutputList.push_back(here());
    return addFunction(Words);
  }

  using IndirectTargets = FarStubSafety::IndirectTargets;

  /// Complete the image: the functions that are going to be emitted get their
  /// control flow graphs. Code that is reached through a register is assumed to
  /// follow the rules for calls.
  void analyze() {
    ASSERT_TRUE(Image.create(OS));
    BinaryContext &BC = Image.getBC();
    BC.setCodeMovementMode(CodeMovementMode::EntryRedirect);
    BC.getCodeEvidence().addImportStub(Stub);
    for (const auto &[Address, NumWords] : FunctionList)
      Image.addFunction("function_" + utohexstr(Address), Address, NumWords);
    BinaryFunctionListType OutputFunctions;
    for (uint64_t Address : OutputList) {
      BinaryFunction *Function = BC.getBinaryFunctionAtAddress(Address);
      ASSERT_FALSE(errorToBool(Function->disassemble()));
      OutputFunctions.push_back(Function);
    }
    BC.processInterproceduralReferences();
    for (BinaryFunction *Function : OutputFunctions)
      ASSERT_FALSE(errorToBool(Function->buildCFG(/*AllocatorId=*/0)));
    BC.updateOutputBinaryFunctions(std::move(OutputFunctions));
    Safety = std::make_unique<FarStubSafety>(BC, IndirectTargets::KeepCallRules,
                                             systemCallNumberReg());
  }

  /// The register that has the number of a system call, the way a rewriter
  /// of files for Darwin names it: x16, the register that a stub changes.
  MCPhysReg systemCallNumberReg() {
    return *Image.getBC().MRI->getLLVMRegNum(16, /*isEH=*/false);
  }

  /// Return the functions that cannot use a stub, by address, with true for
  /// the ones that branch to code that can read the register and false for
  /// the ones with a caller that can read it after the call.
  std::vector<std::pair<uint64_t, bool>> unsafeFunctions() {
    std::vector<std::pair<uint64_t, bool>> Result;
    for (const auto &[Function, Reader] : Safety->findUnsafeFarBranches())
      Result.emplace_back(Function->getAddress(),
                          Reader ==
                              FarStubSafety::ScratchRegReader::BranchTarget);
    return Result;
  }

  /// Return true if the code at \p Address can read the x16 that it is
  /// entered with, itself.
  bool reads(uint64_t Address) {
    return Safety->getScratchRegSummary(Address).ReadsEntryValue;
  }

  /// Return the code that the code at \p Address passes its x16 on to.
  std::vector<uint64_t> targets(uint64_t Address) {
    const auto &Targets = Safety->getScratchRegSummary(Address).Targets;
    return std::vector<uint64_t>(Targets.begin(), Targets.end());
  }

  using Addresses = std::vector<uint64_t>;
  using Functions = std::vector<std::pair<uint64_t, bool>>;

  /// BOLT's output.
  std::string Output;
  raw_string_ostream OS{Output};
  AArch64TestImage Image;
  AArch64TestImage::Section *Text;
  uint64_t Stub, Return, Reads, Writes, Trap;
  std::unique_ptr<FarStubSafety> Safety;

private:
  std::vector<std::pair<uint64_t, uint64_t>> FunctionList;
  std::vector<uint64_t> OutputList;
};

TEST_F(FarStubSafetyTest, CodeThatWritesTheRegisterFirst) {
  const uint64_t WritesLater =
      addCode({a64::nop(), a64::mov(2, 3), a64::movImm(16, 0), a64::ret()});
  const uint64_t ReadsAndWrites = addCode({a64::addImm(16, 16, 1), a64::ret()});
  // A branch leads to the code that decides, like the code that a linker
  // inserts for a branch that does not reach its target.
  uint64_t Address = here();
  const uint64_t ToWrites = addCode({a64::b(Address, Writes)});
  Address = here();
  const uint64_t ToReads = addCode({a64::b(Address, Reads)});
  Address = here();
  const uint64_t ToStub = addCode({a64::nop(), a64::b(Address + 4, Stub)});
  // Any other transfer of control ends the search.
  Address = here();
  const uint64_t CallsWrites = addCode({a64::bl(Address, Writes), a64::ret()});
  Address = here();
  const uint64_t MayBranch =
      addCode({a64::cbz(0, Address, Address + 8), a64::movImm(16, 0),
               a64::movImm(16, 0), a64::ret()});
  // A system call has its number in the register.
  const uint64_t SystemCall =
      addCode({a64::svc(), a64::movImm(16, 0), a64::ret()});
  // A word that is not an instruction is assumed to read the register only if
  // it has the number of the register in a position where instructions name
  // one.
  const uint64_t NoInstruction =
      addCode({0x00010000, a64::movImm(16, 0), a64::ret()});
  const uint64_t NoInstructionWithRegister =
      addCode({0x00010010, a64::movImm(16, 0), a64::ret()});
  // The search examines 32 instructions.
  const uint64_t Far = here();
  for (unsigned I = 0; I < 32; ++I)
    addCode({a64::nop()});
  addCode({a64::movImm(16, 0), a64::ret()});
  analyze();

  EXPECT_TRUE(Safety->writesScratchRegFirst(Stub));
  EXPECT_TRUE(Safety->writesScratchRegFirst(Writes));
  EXPECT_TRUE(Safety->writesScratchRegFirst(WritesLater));
  EXPECT_FALSE(Safety->writesScratchRegFirst(Reads));
  EXPECT_FALSE(Safety->writesScratchRegFirst(ReadsAndWrites));
  EXPECT_FALSE(Safety->writesScratchRegFirst(Return));
  EXPECT_FALSE(Safety->writesScratchRegFirst(Trap));
  EXPECT_TRUE(Safety->writesScratchRegFirst(ToWrites));
  EXPECT_FALSE(Safety->writesScratchRegFirst(ToReads));
  EXPECT_TRUE(Safety->writesScratchRegFirst(ToStub));
  EXPECT_FALSE(Safety->writesScratchRegFirst(CallsWrites));
  EXPECT_FALSE(Safety->writesScratchRegFirst(MayBranch));
  EXPECT_FALSE(Safety->writesScratchRegFirst(SystemCall));
  EXPECT_TRUE(Safety->writesScratchRegFirst(NoInstruction));
  EXPECT_FALSE(Safety->writesScratchRegFirst(NoInstructionWithRegister));
  // Unless the system has the number in another register, like Linux.
  FarStubSafety OtherSystem(Image.getBC(), IndirectTargets::KeepCallRules,
                            *Image.getBC().MRI->getLLVMRegNum(8, false));
  EXPECT_TRUE(OtherSystem.writesScratchRegFirst(SystemCall));
  EXPECT_FALSE(Safety->writesScratchRegFirst(Far));
  EXPECT_TRUE(Safety->writesScratchRegFirst(Far + 4));
  // Not code of the image.
  EXPECT_FALSE(Safety->writesScratchRegFirst(Writes + 2));
  EXPECT_FALSE(Safety->writesScratchRegFirst(0x100000));
}

TEST_F(FarStubSafetyTest, ReadsInTheFunction) {
  // A read on one of two paths through the function.
  uint64_t Address = here();
  const uint64_t ReadsOnOnePath =
      addFunction({a64::cbz(0, Address, Address + 12), a64::movImm(16, 0),
                   a64::ret(), a64::mov(1, 16), a64::ret()});
  Address = here();
  const uint64_t WritesOnBothPaths =
      addFunction({a64::cbz(0, Address, Address + 12), a64::movImm(16, 0),
                   a64::ret(), a64::movImm(16, 1), a64::ret()});
  const uint64_t ReadsAfterTrap = addFunction({a64::brk(1), a64::mov(1, 16)});
  // The register no longer has the value.
  Address = here();
  const uint64_t WritesThenReads =
      addFunction({a64::cbz(0, Address, Address + 12), a64::movImm(16, 0),
                   a64::mov(1, 16), a64::ret()});
  // With the rules for calls, which the image is analyzed with here, the
  // code that a branch to an address that the code computed goes to does
  // not read the register, and neither does a function that is called
  // through a pointer. CodeReachedThroughARegister has the other policies.
  const uint64_t BranchesToRegister = addFunction({a64::br(1)});
  const uint64_t CallsRegister =
      addFunction({a64::blr(8), a64::mov(1, 16), a64::ret()});
  // Code that is not a function.
  const uint64_t NoFunction = addCode({a64::ret()});
  analyze();

  EXPECT_FALSE(reads(Return));
  EXPECT_TRUE(targets(Return).empty());
  EXPECT_TRUE(reads(Reads));
  EXPECT_EQ(Safety->getScratchRegSummary(Reads).ReadAddress, Reads);
  EXPECT_FALSE(reads(Writes));
  EXPECT_FALSE(reads(Trap));
  EXPECT_TRUE(reads(ReadsOnOnePath));
  EXPECT_EQ(Safety->getScratchRegSummary(ReadsOnOnePath).ReadAddress,
            ReadsOnOnePath + 12);
  EXPECT_FALSE(reads(WritesOnBothPaths));
  EXPECT_FALSE(reads(ReadsAfterTrap));
  EXPECT_FALSE(reads(WritesThenReads));
  EXPECT_FALSE(reads(BranchesToRegister));
  EXPECT_TRUE(reads(CallsRegister));
  EXPECT_TRUE(reads(NoFunction));
  // A place inside a function.
  EXPECT_FALSE(reads(Reads + 4));
  EXPECT_TRUE(reads(Reads + 2));
  // The stub writes the register first.
  EXPECT_FALSE(reads(Stub));
  EXPECT_TRUE(targets(Stub).empty());
}

TEST_F(FarStubSafetyTest, CheckOfTheReturnAddressWithTheRegister) {
  constexpr uint32_t Pacm = 0xd50324ff;
  constexpr uint32_t Paciasp = 0xd503233f;
  constexpr uint32_t Autiasp = 0xd50323bf;
  constexpr uint32_t RetAA = 0xd65f0bff;
  // pacm before autiasp or retaa: the return address is checked with
  // the address that the register has.
  const uint64_t Checks = addFunction({Pacm, Autiasp, a64::ret()});
  const uint64_t ChecksLater =
      addFunction({a64::nop(), Pacm, RetAA, a64::brk(1)});
  // Before the instruction that signs it does not read the register,
  // and this function sets the register for its check.
  uint64_t Address = here();
  const uint64_t SignsAndChecks =
      addFunction({Pacm, Paciasp, a64::adr(16, Address + 8, Address + 4), Pacm,
                   Autiasp, a64::ret()});
  // The check without pacm does not read the register, and neither does
  // pacm before another instruction.
  const uint64_t PlainCheck = addFunction({Autiasp, a64::ret()});
  const uint64_t PacmAlone = addFunction({Pacm, a64::nop(), a64::ret()});
  // autia1716 reads the register with and without pacm before it.
  const uint64_t ChecksX17 = addFunction({Pacm, 0xd503219f, a64::ret()});
  // pacm as the last word of the code: what follows it is not known.
  const uint64_t Last = addFunction({a64::nop(), Pacm});
  analyze();

  EXPECT_TRUE(reads(Checks));
  EXPECT_EQ(Safety->getScratchRegSummary(Checks).ReadAddress, Checks);
  EXPECT_TRUE(reads(ChecksLater));
  EXPECT_EQ(Safety->getScratchRegSummary(ChecksLater).ReadAddress,
            ChecksLater + 4);
  EXPECT_FALSE(reads(SignsAndChecks));
  EXPECT_FALSE(reads(PlainCheck));
  EXPECT_FALSE(reads(PacmAlone));
  EXPECT_TRUE(reads(ChecksX17));
  EXPECT_EQ(Safety->getScratchRegSummary(ChecksX17).ReadAddress, ChecksX17 + 4);
  EXPECT_FALSE(Safety->writesScratchRegFirst(Checks));
  EXPECT_TRUE(Safety->writesScratchRegFirst(SignsAndChecks));
  EXPECT_FALSE(Safety->writesScratchRegFirst(Last));
  EXPECT_TRUE(reads(Last));
  EXPECT_EQ(Safety->getScratchRegSummary(Last).ReadAddress, Last + 4);
}

TEST_F(FarStubSafetyTest, SigningWithTheRegister) {
  // pacia171615 and autia171615 sign and check x17 with x16 and x15, and
  // their words do not name x16.
  const uint64_t Signs = addFunction({0xdac18bfe, a64::ret()});
  const uint64_t Checks = addFunction({a64::nop(), 0xdac1bbfe, a64::ret()});
  analyze();

  EXPECT_TRUE(reads(Signs));
  EXPECT_EQ(Safety->getScratchRegSummary(Signs).ReadAddress, Signs);
  EXPECT_TRUE(reads(Checks));
  EXPECT_EQ(Safety->getScratchRegSummary(Checks).ReadAddress, Checks + 4);
  EXPECT_FALSE(Safety->writesScratchRegFirst(Signs));
  EXPECT_FALSE(Safety->writesScratchRegFirst(Checks));
}

TEST_F(FarStubSafetyTest, CodeReachedThroughARegister) {
  // Where a branch or a call through a register goes is not known.
  const uint64_t Branches = addFunction({a64::nop(), a64::br(1)});
  const uint64_t Calls = addFunction({a64::blr(8), a64::ret()});
  const uint64_t CallsAndReads =
      addFunction({a64::blr(8), a64::mov(1, 16), a64::ret()});
  // A return through the link register, and one through another register,
  // which is a branch to an address that the code computed.
  const uint64_t Returns = addFunction({a64::nop(), a64::ret()});
  const uint64_t ReturnsElsewhere = addFunction({a64::retReg(1)});
  // A return that checks the address first is a return through the link
  // register as well.
  const uint64_t ReturnsChecked = addFunction({a64::nop(), a64::retaa()});
  const uint64_t ReturnsCheckedB = addFunction({a64::retab()});
  // The register no longer has the value.
  const uint64_t WritesAndBranches =
      addFunction({a64::movImm(16, 0), a64::br(1)});
  const uint64_t WritesAndCalls =
      addFunction({a64::movImm(16, 0), a64::blr(8), a64::ret()});
  analyze();
  BinaryContext &BC = Image.getBC();

  // The address of the instruction of the code at \p Address that can read
  // the value, or 0.
  auto readAddress = [](FarStubSafety &S, uint64_t Address) -> uint64_t {
    const FarStubSafety::ScratchRegSummary &Summary =
        S.getScratchRegSummary(Address);
    EXPECT_TRUE(Summary.Targets.empty());
    EXPECT_TRUE(Summary.ReadsEntryValue || !Summary.ReadAddress);
    return Summary.ReadsEntryValue ? Summary.ReadAddress : 0;
  };

  // Code that is reached through a register keeps the rules for calls: it
  // does not read the register, and a call can return with the value.
  FarStubSafety CallRules(BC, IndirectTargets::KeepCallRules,
                          systemCallNumberReg());
  EXPECT_EQ(readAddress(CallRules, Branches), 0u);
  EXPECT_EQ(readAddress(CallRules, Calls), 0u);
  EXPECT_EQ(readAddress(CallRules, CallsAndReads), CallsAndReads + 4);
  EXPECT_EQ(readAddress(CallRules, Returns), 0u);
  EXPECT_EQ(readAddress(CallRules, ReturnsChecked), 0u);
  EXPECT_EQ(readAddress(CallRules, ReturnsCheckedB), 0u);
  EXPECT_EQ(readAddress(CallRules, ReturnsElsewhere), 0u);
  EXPECT_EQ(readAddress(CallRules, WritesAndBranches), 0u);
  EXPECT_EQ(readAddress(CallRules, WritesAndCalls), 0u);

  // The code that a branch goes to can read the register. A return is not
  // such a branch.
  FarStubSafety BranchTargets(BC, IndirectTargets::BranchTargetsMayRead,
                              systemCallNumberReg());
  EXPECT_EQ(readAddress(BranchTargets, Branches), Branches + 4);
  EXPECT_EQ(readAddress(BranchTargets, Calls), 0u);
  EXPECT_EQ(readAddress(BranchTargets, CallsAndReads), CallsAndReads + 4);
  EXPECT_EQ(readAddress(BranchTargets, Returns), 0u);
  EXPECT_EQ(readAddress(BranchTargets, ReturnsChecked), 0u);
  EXPECT_EQ(readAddress(BranchTargets, ReturnsCheckedB), 0u);
  EXPECT_EQ(readAddress(BranchTargets, ReturnsElsewhere), ReturnsElsewhere);
  EXPECT_EQ(readAddress(BranchTargets, WritesAndBranches), 0u);
  EXPECT_EQ(readAddress(BranchTargets, WritesAndCalls), 0u);

  // The code that a call goes to can read it as well.
  FarStubSafety All(BC, IndirectTargets::AllMayRead, systemCallNumberReg());
  EXPECT_EQ(readAddress(All, Branches), Branches + 4);
  EXPECT_EQ(readAddress(All, Calls), Calls);
  EXPECT_EQ(readAddress(All, CallsAndReads), CallsAndReads);
  EXPECT_EQ(readAddress(All, Returns), 0u);
  EXPECT_EQ(readAddress(All, ReturnsChecked), 0u);
  EXPECT_EQ(readAddress(All, ReturnsCheckedB), 0u);
  EXPECT_EQ(readAddress(All, ReturnsElsewhere), ReturnsElsewhere);
  EXPECT_EQ(readAddress(All, WritesAndBranches), 0u);
  EXPECT_EQ(readAddress(All, WritesAndCalls), 0u);
}

TEST_F(FarStubSafetyTest, BranchesToCodeReachedThroughARegister) {
  // Code that stays in place and continues through a register.
  const uint64_t Dispatch = addFunction({a64::br(9)});
  const uint64_t Calls = addFunction({a64::blr(9), a64::ret()});
  uint64_t Address = here();
  const uint64_t ToDispatch = addOutputFunction({a64::b(Address, Dispatch)});
  Address = here();
  const uint64_t ToCalls = addOutputFunction({a64::b(Address, Calls)});
  // A caller that continues through a register after the call to a function
  // that branches to other code.
  Address = here();
  const uint64_t ToReturn = addOutputFunction({a64::b(Address, Return)});
  Address = here();
  addFunction({a64::bl(Address, ToReturn), a64::br(9)});
  analyze();
  BinaryContext &BC = Image.getBC();

  auto unsafe = [&](IndirectTargets Targets) {
    Safety =
        std::make_unique<FarStubSafety>(BC, Targets, systemCallNumberReg());
    return unsafeFunctions();
  };
  EXPECT_EQ(unsafe(IndirectTargets::KeepCallRules), Functions());
  EXPECT_EQ(unsafe(IndirectTargets::BranchTargetsMayRead),
            Functions({{ToDispatch, true}, {ToReturn, false}}));
  EXPECT_EQ(
      unsafe(IndirectTargets::AllMayRead),
      Functions({{ToDispatch, true}, {ToCalls, true}, {ToReturn, false}}));
}

TEST_F(FarStubSafetyTest, CodeThatTheValueIsPassedOnTo) {
  uint64_t Address = here();
  const uint64_t BranchesToReads = addFunction({a64::b(Address, Reads)});
  Address = here();
  const uint64_t BranchesToWrites = addFunction({a64::b(Address, Writes)});
  // The register has the value in the function that is called, and after
  // the call if that function returns and does not write the register
  // first.
  Address = here();
  const uint64_t CallsReturn =
      addFunction({a64::bl(Address, Return), a64::mov(1, 16), a64::ret()});
  Address = here();
  const uint64_t CallsWrites =
      addFunction({a64::bl(Address, Writes), a64::mov(1, 16), a64::ret()});
  Address = here();
  const uint64_t CallsTrap =
      addFunction({a64::bl(Address, Trap), a64::mov(1, 16), a64::ret()});
  // Both destinations of a conditional branch to other code.
  Address = here();
  const uint64_t MayBranch =
      addFunction({a64::cbz(0, Address, Return), a64::b(Address + 4, Reads)});
  // Code that writes the register first does not see the value.
  Address = here();
  const uint64_t MayBranchToWrites =
      addFunction({a64::cbz(0, Address, Writes), a64::ret()});
  // Execution continues with what follows the function.
  const uint64_t FallsThrough = addFunction({a64::nop()});
  const uint64_t Next = addFunction({a64::ret()});
  // A branch that is not followed: cbgt x0, x1.
  const uint64_t CompareAndBranch = addFunction({0xf4010080, a64::ret()});
  analyze();

  EXPECT_FALSE(reads(BranchesToReads));
  EXPECT_EQ(targets(BranchesToReads), Addresses({Reads}));
  EXPECT_FALSE(reads(BranchesToWrites));
  EXPECT_TRUE(targets(BranchesToWrites).empty());
  EXPECT_TRUE(reads(CallsReturn));
  EXPECT_EQ(targets(CallsReturn), Addresses({Return}));
  EXPECT_FALSE(reads(CallsWrites));
  EXPECT_TRUE(targets(CallsWrites).empty());
  EXPECT_FALSE(reads(CallsTrap));
  EXPECT_EQ(targets(CallsTrap), Addresses({Trap}));
  EXPECT_FALSE(reads(MayBranch));
  EXPECT_EQ(targets(MayBranch), Addresses({Return, Reads}));
  EXPECT_FALSE(reads(MayBranchToWrites));
  EXPECT_TRUE(targets(MayBranchToWrites).empty());
  EXPECT_FALSE(reads(FallsThrough));
  EXPECT_EQ(targets(FallsThrough), Addresses({Next}));
  EXPECT_TRUE(reads(CompareAndBranch));
  EXPECT_EQ(Safety->getScratchRegSummary(CompareAndBranch).ReadAddress,
            CompareAndBranch);
}

TEST_F(FarStubSafetyTest, BranchesToOtherCode) {
  uint64_t Address = here();
  const uint64_t ToReads =
      addOutputFunction({a64::nop(), a64::b(Address + 4, Reads)});
  Address = here();
  const uint64_t ToReturn = addOutputFunction({a64::b(Address, Return)});
  Address = here();
  const uint64_t ToWrites = addOutputFunction({a64::b(Address, Writes)});
  Address = here();
  const uint64_t ToStub = addOutputFunction({a64::b(Address, Stub)});
  // Code that stays in place passes the value on to code that reads it.
  Address = here();
  const uint64_t Middle = addFunction({a64::nop(), a64::b(Address + 4, Reads)});
  Address = here();
  const uint64_t ToMiddle = addOutputFunction({a64::b(Address, Middle)});
  // One of two branches goes to code that reads the value.
  Address = here();
  const uint64_t ToBoth = addOutputFunction(
      {a64::cbz(0, Address, Return), a64::b(Address + 4, Reads)});
  // A call sets the link register anyway: it needs no stub.
  Address = here();
  const uint64_t CallsReads =
      addOutputFunction({a64::bl(Address, Reads), a64::ret()});
  // The code that a function branches to is read in the input, whether it
  // is going to be emitted or not: that can still change.
  Address = here();
  const uint64_t Reader = addOutputFunction({a64::mov(1, 16), a64::ret()});
  Address = here();
  const uint64_t ToReader = addOutputFunction({a64::b(Address, Reader)});
  analyze();

  EXPECT_EQ(unsafeFunctions(), Functions({{ToReads, true},
                                          {ToMiddle, true},
                                          {ToBoth, true},
                                          {ToReader, true}}));
  (void)ToReturn;
  (void)ToWrites;
  (void)ToStub;
  (void)CallsReads;
}

TEST_F(FarStubSafetyTest, CallersThatReadTheRegister) {
  // The function branches to other code through a stub, so x16 has another
  // value when it returns.
  uint64_t Address = here();
  const uint64_t ToReturn = addOutputFunction({a64::b(Address, Return)});
  // A caller that is skipped reads the register after the call.
  Address = here();
  addFunction({a64::bl(Address, ToReturn), a64::mov(1, 16), a64::ret()});

  // The same, but the caller reaches the function through code that
  // branches to it.
  Address = here();
  const uint64_t Other = addOutputFunction({a64::b(Address, Return)});
  Address = here();
  const uint64_t ToOther =
      addFunction({a64::nop(), a64::b(Address + 4, Other)});
  Address = here();
  addFunction({a64::bl(Address, ToOther), a64::mov(1, 16), a64::ret()});

  // A caller that does not read the register.
  Address = here();
  const uint64_t Unread = addOutputFunction({a64::b(Address, Return)});
  Address = here();
  addFunction({a64::bl(Address, Unread), a64::movImm(16, 0), a64::ret()});
  analyze();

  EXPECT_EQ(unsafeFunctions(), Functions({{ToReturn, false}, {Other, false}}));
}

TEST_F(FarStubSafetyTest, FunctionsThatContinueIntoTheNextOne) {
  // A function without an instruction that ends it continues into the
  // function after it. That one branches to other code through a stub, and
  // a caller of the first function reads the register after the call.
  const uint64_t FallsThrough = addFunction({a64::nop()});
  uint64_t Address = here();
  const uint64_t After = addOutputFunction({a64::b(Address, Return)});
  Address = here();
  addFunction({a64::bl(Address, FallsThrough), a64::mov(1, 16), a64::ret()});

  // A return ends a function, also one that checks the address first.
  for (const uint32_t Word : {a64::ret(), a64::retaa(), a64::retab()}) {
    const uint64_t Returns = addFunction({a64::nop(), Word});
    Address = here();
    addOutputFunction({a64::b(Address, Return)});
    Address = here();
    addFunction({a64::bl(Address, Returns), a64::mov(1, 16), a64::ret()});
  }
  analyze();

  EXPECT_EQ(unsafeFunctions(), Functions({{After, false}}));
}

TEST_F(FarStubSafetyTest, Messages) {
  uint64_t Address = here();
  const uint64_t ToReads = addOutputFunction({a64::b(Address, Reads)});
  Address = here();
  const uint64_t ToReturn = addOutputFunction({a64::b(Address, Return)});
  Address = here();
  const uint64_t Caller =
      addFunction({a64::bl(Address, ToReturn), a64::mov(1, 16), a64::ret()});
  analyze();

  const unsigned Verbosity = opts::Verbosity;
  opts::Verbosity = 2;
  const Functions Unsafe = unsafeFunctions();
  opts::Verbosity = Verbosity;
  EXPECT_EQ(Unsafe, Functions({{ToReads, true}, {ToReturn, false}}));
  const std::string ReadsName = "function_" + utohexstr(Reads);
  const std::string Expected =
      "BOLT-INFO: code at 0x" + utohexstr(Caller + 4, /*LowerCase=*/true) +
      " can read the value that x16 has there, at 0x" +
      utohexstr(Caller + 4, /*LowerCase=*/true) +
      "\n"
      "BOLT-INFO: code at 0x" +
      utohexstr(Reads, /*LowerCase=*/true) + " (" + ReadsName +
      ") can read the value that x16 has there, at 0x" +
      utohexstr(Reads, /*LowerCase=*/true) +
      "\n"
      "BOLT-INFO: function_" +
      utohexstr(ToReads) + ": branch to 0x" +
      utohexstr(Reads, /*LowerCase=*/true) +
      ", which can read x16\n"
      "BOLT-INFO: function_" +
      utohexstr(ToReturn) + ": the code at 0x" +
      utohexstr(Caller + 4, /*LowerCase=*/true) +
      ", after a call, can read x16\n";
  EXPECT_EQ(Output, Expected);
}

TEST_F(FarStubSafetyTest, SizeOfCopiesOfConstants) {
  // A load of a constant into a vector register loads a copy of the
  // constant that follows the new code: the bound of the size of the new
  // code has room for each copy and for the padding before it.
  AArch64TestImage::Section &Constants = Image.addSection(
      ".rodata", 0x8000, AArch64TestImage::SectionKind::Constants);
  for (unsigned I = 0; I < 0x20; ++I)
    Constants.emitBytes({static_cast<uint8_t>(I)});
  const uint64_t Plain =
      addOutputFunction({a64::nop(), a64::nop(), a64::ret()});
  uint64_t Address = here();
  const uint64_t OneLoad = addOutputFunction(
      {a64::ldrLiteralVector(0, Address, 0x8010, 16), a64::nop(), a64::ret()});
  Address = here();
  const uint64_t TwoLoads = addOutputFunction(
      {a64::ldrLiteralVector(0, Address, 0x8000, 4),
       a64::ldrLiteralVector(1, Address + 4, 0x8008, 8), a64::ret()});
  Address = here();
  const uint64_t SameConstant = addOutputFunction(
      {a64::ldrLiteralVector(0, Address, 0x8010, 16),
       a64::ldrLiteralVector(1, Address + 4, 0x8010, 16), a64::ret()});
  analyze();
  auto getSize = [&](uint64_t Function) {
    return FarStubSafety::getMaxNewCodeSize(
        *Image.getBC().getBinaryFunctionAtAddress(Function));
  };
  EXPECT_EQ(getSize(OneLoad), getSize(Plain) + 32);
  EXPECT_EQ(getSize(TwoLoads), getSize(Plain) + 8 + 16);
  EXPECT_EQ(getSize(SameConstant), getSize(Plain) + 32);
}

TEST_F(FarStubSafetyTest, SizeOfCodeWithStubs) {
  // The bound for new code whose branches and calls can need stubs: 16
  // bytes for every block, and 8 for every branch and call, more than the
  // bound for code that reaches its targets.
  const uint64_t Plain =
      addOutputFunction({a64::nop(), a64::nop(), a64::ret()});
  uint64_t Address = here();
  const uint64_t Calls = addOutputFunction(
      {a64::bl(Address, Return), a64::bl(Address + 4, Return), a64::ret()});
  Address = here();
  // Three blocks: the compare, the instruction that it skips, the return.
  const uint64_t Branches = addOutputFunction(
      {a64::cbz(0, Address, Address + 8), a64::nop(), a64::ret()});
  Address = here();
  const uint64_t TailCall =
      addOutputFunction({a64::nop(), a64::nop(), a64::b(Address + 8, Return)});
  analyze();
  auto getSizes = [&](uint64_t Function) {
    const BinaryFunction &BF =
        *Image.getBC().getBinaryFunctionAtAddress(Function);
    return std::make_pair(FarStubSafety::getMaxNewCodeSize(BF),
                          FarStubSafety::getMaxNewCodeSizeWithStubs(BF));
  };
  const uint64_t Size = getSizes(Plain).first;
  for (const uint64_t Function : {Plain, Calls, Branches, TailCall})
    EXPECT_EQ(getSizes(Function).first, Size);
  EXPECT_EQ(getSizes(Plain).second, Size + 16);
  EXPECT_EQ(getSizes(Calls).second, Size + 16 + 2 * 8);
  EXPECT_EQ(getSizes(Branches).second, Size + 3 * 16 + 8);
  EXPECT_EQ(getSizes(TailCall).second, Size + 16 + 8);

  // The padding before a block that is aligned.
  Image.getBC().getBinaryFunctionAtAddress(Plain)->front().setAlignment(32);
  EXPECT_EQ(getSizes(Plain).second - getSizes(Plain).first, 16u + 32);

  // The padding that the alignment of a function and of its cold fragment
  // can add before each of them.
  BinaryFunction &Aligned = *Image.getBC().getBinaryFunctionAtAddress(Calls);
  Aligned.setMaxAlignmentBytes(32);
  Aligned.setMaxColdAlignmentBytes(16);
  EXPECT_EQ(getSizes(Calls).first, Size + 32 + 16);
}

TEST_F(FarStubSafetyTest, DistanceOfTheNewCode) {
  uint64_t Address = here();
  addOutputFunction({a64::b(Address, Return)});
  analyze();
  // The image starts at 0x1000. A branch reaches 128 MiB, and the new code
  // of the function takes less than a page.
  constexpr uint64_t Reach = 1ULL << 27;
  EXPECT_FALSE(Safety->mayNeedFarStubs(0x1000 + Reach - 0x1000, 0x1000));
  EXPECT_TRUE(Safety->mayNeedFarStubs(0x1000 + Reach - 0x1000, 0x1004));
  EXPECT_TRUE(Safety->mayNeedFarStubs(0x1000 + Reach, 0x1000));
  EXPECT_FALSE(Safety->mayNeedFarStubs(0x1000 + Reach, 0));
  EXPECT_FALSE(Safety->mayNeedFarStubs(0x3000, 0x1000));
  // New code before the image.
  EXPECT_FALSE(Safety->mayNeedFarStubs(0x800, 0x1000));
}

} // namespace

#endif // AARCH64_AVAILABLE
