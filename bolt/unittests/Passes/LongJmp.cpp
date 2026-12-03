//===- bolt/unittests/Passes/LongJmp.cpp ----------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Tests of what the stub-insertion pass does with a call or a branch that does
// not reach its target when functions are moved without relocations
// (CodeMovementMode::EntryRedirect): the code of the input is at a low address
// and the new code more than 128 MiB above it.
//
//===----------------------------------------------------------------------===//

#ifdef AARCH64_AVAILABLE

#include "bolt/Passes/LongJmp.h"
#include "AArch64TestImage.h"
#include "bolt/Utils/CommandLineOpts.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace llvm::bolt;

namespace {

class LongJmpTest : public testing::Test {
protected:
  void SetUp() override {
    AArch64TestImage::Section &Stubs = Image.addSection(".stubs", 0x1000);
    ImportStub = Stubs.emit(
        {a64::adrp(16, 0x1000, 0x8000), a64::ldr(16, 16), a64::br(16)});
    Text = &Image.addSection(".text", 0x2000);
    // A function that is skipped.
    InPlace = Text->emit({a64::nop(), a64::ret()});
    Functions.push_back({InPlace, 2});
  }

  /// Add a function that is emitted at a new address.
  uint64_t addOutputFunction(std::initializer_list<uint32_t> Words) {
    const uint64_t Address = Text->emit(Words);
    Functions.push_back({Address, Words.size()});
    Output.push_back(Address);
    return Address;
  }

  /// Complete the image and run the pass. \p FarStubsAreSafe is what the
  /// creator of the pass passes to it, if anything.
  Error run(CodeMovementMode Mode, const bool *FarStubsAreSafe = nullptr,
            std::vector<const char *> Options = {}) {
    Options.insert(Options.begin(), "test");
    cl::ResetAllOptionOccurrences();
    EXPECT_TRUE(cl::parseCommandLineOptions(
        opts::LibraryOptionsCtx, ArrayRef<const char *>(Options), "", &errs()));
    EXPECT_TRUE(Image.create(OS));
    BinaryContext &BC = Image.getBC();
    BC.setCodeMovementMode(Mode);
    // The new code is 256 MiB above the code of the input.
    BC.LayoutStartAddress = 0x10000000;
    BC.getCodeEvidence().addImportStub(ImportStub);
    Image.addName("imported@PLT", ImportStub, 12);
    for (const auto &[Address, NumWords] : Functions)
      Image.addFunction("function_" + utohexstr(Address), Address, NumWords);
    BinaryFunctionListType OutputFunctions;
    for (const uint64_t Address : Output) {
      BinaryFunction *Function = BC.getBinaryFunctionAtAddress(Address);
      EXPECT_FALSE(errorToBool(Function->disassemble()));
      OutputFunctions.push_back(Function);
    }
    BC.processInterproceduralReferences();
    for (BinaryFunction *Function : OutputFunctions) {
      EXPECT_FALSE(errorToBool(Function->buildCFG(/*AllocatorId=*/0)));
      Function->postProcessCFG();
      Function->setCodeSectionName(BC.getMainCodeSectionName());
    }
    for (const auto &[Address, NumWords] : Functions)
      if (!llvm::is_contained(Output, Address))
        BC.getBinaryFunctionAtAddress(Address)->setIgnored();
    BC.updateOutputBinaryFunctions(std::move(OutputFunctions));
    static cl::opt<bool> Print("print-long-jmp-test", cl::Hidden);
    LongJmpPass Pass(Print, FarStubsAreSafe);
    return Pass.runOnFunctions(BC);
  }

  /// The names of the instructions of the function at \p Address, block by
  /// block in the order of the layout.
  std::string instructions(uint64_t Address) {
    BinaryContext &BC = Image.getBC();
    std::string Names;
    for (const BinaryBasicBlock *BB :
         BC.getBinaryFunctionAtAddress(Address)->getLayout().blocks()) {
      if (!Names.empty())
        Names += " |";
      for (const MCInst &Inst : *BB)
        if (!BC.MIB->isPseudo(Inst))
          Names += (Names.empty() ? "" : " ") +
                   BC.MII->getName(Inst.getOpcode()).str();
    }
    return Names;
  }

  /// The instructions of the function at \p Address in the order of the
  /// layout, each with its registers and with the address that it refers
  /// to, if that is an address of the image.
  std::string operands(uint64_t Address) {
    BinaryContext &BC = Image.getBC();
    std::string Operands;
    for (const BinaryBasicBlock *BB :
         BC.getBinaryFunctionAtAddress(Address)->getLayout().blocks()) {
      for (const MCInst &Inst : *BB) {
        if (BC.MIB->isPseudo(Inst))
          continue;
        if (!Operands.empty())
          Operands += "; ";
        Operands += BC.MII->getName(Inst.getOpcode()).str();
        for (const MCOperand &Operand : MCPlus::primeOperands(Inst))
          if (Operand.isReg())
            Operands += (" " + Twine(BC.MRI->getName(Operand.getReg()))).str();
        if (const MCSymbol *Target = BC.MIB->getTargetSymbol(Inst))
          if (ErrorOr<uint64_t> Value = BC.getSymbolValue(*Target))
            Operands += " @" + utohexstr(*Value);
      }
    }
    return Operands;
  }

  /// The result of operands() for a call that loads \p Target into the link
  /// register.
  static std::string farCall(uint64_t Target) {
    const std::string To = " @" + utohexstr(Target);
    return "ADRP LR" + To + "; ADDXri LR LR" + To + "; BLR LR";
  }

  /// The result of operands() for a stub that loads \p Target into x16.
  static std::string stub(uint64_t Target) {
    const std::string To = " @" + utohexstr(Target);
    return "ADRP X16" + To + "; ADDXri X16 X16" + To + "; BR X16";
  }

  /// The message of \p E, which is a fatal error of BOLT.
  static std::string message(Error E) {
    std::string Message;
    handleAllErrors(std::move(E), [&](const BOLTError &Err) {
      Message = Err.getMessage();
      EXPECT_TRUE(Err.isFatal());
    });
    return Message;
  }

  static constexpr const char *NeedsStub =
      "BOLT-ERROR: a branch needs a stub that changes a register to reach its "
      "target\n";
  static constexpr const char *NeedsUnexpectedStub =
      "BOLT-ERROR: internal error: a branch needs a stub that changes a "
      "register to reach its target, and the rewriter expected none\n";
  static constexpr bool Checked = true;
  static constexpr bool NotChecked = false;

  AArch64TestImage Image;
  AArch64TestImage::Section *Text;
  uint64_t ImportStub, InPlace;
  std::vector<std::pair<uint64_t, uint64_t>> Functions;
  std::vector<uint64_t> Output;
  std::string Log;
  raw_string_ostream OS{Log};
};

TEST_F(LongJmpTest, CallToASkippedFunction) {
  // A call that does not reach a function of the image loads the address
  // into the link register, which the call sets anyway: no register changes
  // that a direct call does not change, so nothing has to be checked.
  const uint64_t Address = Text->here();
  const uint64_t Caller =
      addOutputFunction({a64::bl(Address, InPlace), a64::ret()});
  EXPECT_FALSE(errorToBool(run(CodeMovementMode::EntryRedirect)));

  EXPECT_EQ(instructions(Caller), "ADRP ADDXri BLR RET");
  // The register is the link register and no other one.
  EXPECT_EQ(operands(Caller), farCall(InPlace) + "; RET LR");
  EXPECT_NE(Log.find("BOLT-INFO: 1 calls load the address of their target\n"),
            std::string::npos)
      << Log;
}

TEST_F(LongJmpTest, CallToCodeThatIsNoFunction) {
  // Code of the image that no function of BOLT stands for, like the code of
  // a runtime library: a call to it is a far call too.
  const uint64_t Code = Text->emit({a64::nop(), a64::ret()});
  const uint64_t Address = Text->here();
  const uint64_t Caller =
      addOutputFunction({a64::bl(Address, Code), a64::ret()});
  EXPECT_FALSE(errorToBool(run(CodeMovementMode::EntryRedirect)));

  EXPECT_EQ(instructions(Caller), "ADRP ADDXri BLR RET");
  EXPECT_EQ(operands(Caller), farCall(Code) + "; RET LR");
}

TEST_F(LongJmpTest, CallToAnImportStub) {
  // A stub for a function of another image is where a linker would have
  // put a stub of its own: the call goes through a stub of the pass, which
  // changes the register that the stub of the linker changes too.
  const uint64_t Address = Text->here();
  const uint64_t Caller =
      addOutputFunction({a64::bl(Address, ImportStub), a64::ret()});
  EXPECT_FALSE(errorToBool(run(CodeMovementMode::EntryRedirect, &Checked)));

  EXPECT_EQ(instructions(Caller), "BL RET | ADRP ADDXri BR");
  // The stub changes x16 and goes to the import stub.
  EXPECT_EQ(operands(Caller), "BL; RET LR; " + stub(ImportStub));
  EXPECT_EQ(Log.find("calls load the address"), std::string::npos) << Log;
}

TEST_F(LongJmpTest, BranchToASkippedFunction) {
  // A branch must not change the link register: it goes through a stub,
  // which changes another register. The creator of the pass has checked
  // that no code relies on that register.
  const uint64_t Address = Text->here();
  const uint64_t Function =
      addOutputFunction({a64::nop(), a64::b(Address + 4, InPlace)});
  EXPECT_FALSE(errorToBool(run(CodeMovementMode::EntryRedirect, &Checked)));

  EXPECT_EQ(instructions(Function), "NOP B | ADRP ADDXri BR");
  EXPECT_EQ(operands(Function), "NOP; B; " + stub(InPlace));
  EXPECT_EQ(Log.find("calls load the address"), std::string::npos) << Log;
}

TEST_F(LongJmpTest, CallWithTheRelocationsOfTheInput) {
  // With relocations, a call that does not reach its target goes through a
  // stub, like the one that a linker would have inserted.
  const uint64_t Address = Text->here();
  const uint64_t Caller =
      addOutputFunction({a64::bl(Address, InPlace), a64::ret()});
  EXPECT_FALSE(errorToBool(run(CodeMovementMode::Relocations, nullptr,
                               {"--relax-with-clusters=false"})));

  EXPECT_EQ(instructions(Caller), "BL RET | ADRP ADDXri BR");
  EXPECT_EQ(Log.find("calls load the address"), std::string::npos) << Log;
}

TEST_F(LongJmpTest, BranchWithoutACheck) {
  // The creator of the pass did not declare that a stub that changes a register
  // is safe.
  const uint64_t Address = Text->here();
  addOutputFunction({a64::nop(), a64::b(Address + 4, InPlace)});
  EXPECT_EQ(message(run(CodeMovementMode::EntryRedirect)), NeedsStub);
}

TEST_F(LongJmpTest, BranchAfterACheckThatDidNotLook) {
  // The creator of the pass found that no branch can be too far and did not
  // check the branches.
  const uint64_t Address = Text->here();
  addOutputFunction({a64::nop(), a64::b(Address + 4, InPlace)});
  EXPECT_EQ(message(run(CodeMovementMode::EntryRedirect, &NotChecked)),
            NeedsUnexpectedStub);
}

TEST_F(LongJmpTest, CallToAnImportStubWithoutACheck) {
  // The stub of the pass for a call changes the register as well.
  const uint64_t Address = Text->here();
  addOutputFunction({a64::bl(Address, ImportStub), a64::ret()});
  EXPECT_EQ(message(run(CodeMovementMode::EntryRedirect)), NeedsStub);
}

TEST_F(LongJmpTest, BranchWithTheRelocationsOfTheInput) {
  // With relocations a stub is what a linker would have inserted between
  // the two functions: the pass needs no such declaration.
  const uint64_t Address = Text->here();
  const uint64_t Function =
      addOutputFunction({a64::nop(), a64::b(Address + 4, InPlace)});
  EXPECT_FALSE(errorToBool(run(CodeMovementMode::Relocations, nullptr,
                               {"--relax-with-clusters=false"})));

  EXPECT_EQ(instructions(Function), "NOP B | ADRP ADDXri BR");
}

} // namespace

#endif // AARCH64_AVAILABLE
