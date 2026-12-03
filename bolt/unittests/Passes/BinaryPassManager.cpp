//===- bolt/unittests/Passes/BinaryPassManager.cpp ------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Tests of the slot that the standard pipeline has for a pass of a rewriter
// after the final assignment of sections. A pass there may remove functions
// from the list of the output. It may not add or reorder functions, or change
// the number of instructions, pseudo instructions aside, of a function that
// stays.
//
//===----------------------------------------------------------------------===//

#include "bolt/Rewrite/BinaryPassManager.h"
#include "bolt/Core/BinaryBasicBlock.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/MCPlusBuilder.h"
#include "bolt/Passes/BinaryPasses.h"
#include "bolt/Rewrite/RewriteInstance.h"
#include "llvm/BinaryFormat/ELF.h"
#include "llvm/DebugInfo/DWARF/DWARFContext.h"
#include "llvm/Object/ELFObjectFile.h"
#include "llvm/Support/TargetSelect.h"
#include "gtest/gtest.h"
#include <functional>

using namespace llvm;
using namespace llvm::object;
using namespace llvm::ELF;
using namespace bolt;

namespace {

/// The change that a test makes to the list of the functions of the output.
using ChangeTy =
    std::function<Error(BinaryContext &, BinaryFunctionListType &)>;

/// A pass that changes the list of the functions of the output.
class ChangeOutput final : public BinaryFunctionPass {
  ChangeTy Change;

public:
  explicit ChangeOutput(ChangeTy Change)
      : BinaryFunctionPass(false), Change(std::move(Change)) {}

  const char *getName() const override { return "change-output"; }

  Error runOnFunctions(BinaryContext &BC) override {
    BinaryFunctionListType Output = BC.getOutputBinaryFunctions();
    Error E = Change(BC, Output);
    BC.updateOutputBinaryFunctions(std::move(Output));
    return E;
  }
};

struct OutputSelectionTester : public testing::TestWithParam<Triple::ArchType> {
  void SetUp() override {
#define BOLT_TARGET(target)                                                    \
  LLVMInitialize##target##TargetInfo();                                        \
  LLVMInitialize##target##TargetMC();                                          \
  LLVMInitialize##target##AsmParser();                                         \
  LLVMInitialize##target##Disassembler();                                      \
  LLVMInitialize##target##Target();                                            \
  LLVMInitialize##target##AsmPrinter();

#include "bolt/Core/TargetConfig.def"

    memcpy(ElfBuf, "\177ELF", 4);
    ELF64LE::Ehdr *EHdr = reinterpret_cast<typename ELF64LE::Ehdr *>(ElfBuf);
    EHdr->e_ident[llvm::ELF::EI_CLASS] = llvm::ELF::ELFCLASS64;
    EHdr->e_ident[llvm::ELF::EI_DATA] = llvm::ELF::ELFDATA2LSB;
    EHdr->e_machine = GetParam() == Triple::aarch64 ? EM_AARCH64 : EM_X86_64;
    MemoryBufferRef Source(StringRef(ElfBuf, sizeof(ElfBuf)), "ELF");
    ObjFile = cantFail(ObjectFile::createObjectFile(Source));

    const Triple TT = ObjFile->makeTriple();
    BC = cantFail(BinaryContext::createBinaryContext(
        TT, TT, std::make_shared<orc::SymbolStringPool>(),
        ObjFile->getFileName(), nullptr, true, DWARFContext::create(*ObjFile),
        {llvm::outs(), llvm::errs()}));
    ASSERT_FALSE(!BC);
    BC->initializeTarget(std::unique_ptr<MCPlusBuilder>(
        createMCPlusBuilder(GetParam(), BC->MIA.get(), BC->MII.get(),
                            BC->MRI.get(), BC->STI.get())));

    // Three functions without code: the passes before the slot have
    // nothing to do, and the output has the three in address
    // order.
    BinarySection &Text = BC->registerOrUpdateSection(
        ".text", ELF::SHT_PROGBITS, ELF::SHF_ALLOC | ELF::SHF_EXECINSTR);
    for (uint64_t I = 0; I != 3; ++I)
      BC->createBinaryFunction(("f" + Twine(I)).str(), Text, 0x1000 + 0x10 * I,
                               0x10);
  }

  /// Run the standard pipeline with a pass that changes the list of output
  /// functions with \p Change. Return the text of the error, if any.
  std::string run(ChangeTy Change) {
    std::string Message;
    handleAllErrors(BinaryFunctionPassManager::runAllPasses(
                        *BC, std::make_unique<ChangeOutput>(std::move(Change))),
                    [&](const BOLTError &E) {
                      EXPECT_TRUE(E.isFatal());
                      Message = E.getMessage();
                    });
    return Message;
  }

  /// Give \p Function, which has no code, a block with one instruction. The
  /// function is one that the passes after the slot can process: if the pass
  /// manager does not reject it, the pipeline ends without an error.
  static void addInstruction(BinaryContext &BC, BinaryFunction &Function) {
    MCInst Return;
    BC.MIB->createReturn(Return);
    // A block can only be added to a function that has a graph.
    Function.updateState(BinaryFunction::State::CFG);
    BinaryBasicBlock *BB = Function.addBasicBlock();
    BB->setCFIState(0);
    BB->addInstruction(Return);
  }

  char ElfBuf[sizeof(typename ELF64LE::Ehdr)] = {};
  std::unique_ptr<ObjectFile> ObjFile;
  std::unique_ptr<BinaryContext> BC;
};

} // namespace

GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(OutputSelectionTester);

#ifdef X86_AVAILABLE
INSTANTIATE_TEST_SUITE_P(X86, OutputSelectionTester,
                         ::testing::Values(Triple::x86_64));
#endif

#ifdef AARCH64_AVAILABLE
INSTANTIATE_TEST_SUITE_P(AArch64, OutputSelectionTester,
                         ::testing::Values(Triple::aarch64));
#endif

TEST_P(OutputSelectionTester, AcceptsAPassThatRemovesFunctions) {
  BinaryFunctionListType Before;
  EXPECT_EQ(run([&](BinaryContext &, BinaryFunctionListType &Output) {
              Before = Output;
              if (Output.size() == 3)
                Output.erase(Output.begin() + 1);
              return Error::success();
            }),
            "");
  ASSERT_EQ(Before.size(), 3u);
  const BinaryFunctionListType Expected = {Before[0], Before[2]};
  EXPECT_EQ(BC->getOutputBinaryFunctions(), Expected);
}

TEST_P(OutputSelectionTester, AcceptsAPassThatChangesNothing) {
  EXPECT_EQ(run([](BinaryContext &, BinaryFunctionListType &) {
              return Error::success();
            }),
            "");
  EXPECT_EQ(BC->getOutputBinaryFunctions().size(), 3u);
}

TEST_P(OutputSelectionTester, RejectsAPassThatAddsAFunction) {
  EXPECT_EQ(run([](BinaryContext &BC, BinaryFunctionListType &Output) {
              Output.push_back(BC.createInjectedBinaryFunction("added"));
              return Error::success();
            }),
            "BOLT-ERROR: internal error: the pass change-output added the "
            "function added to the output or changed the order of the "
            "output\n");
}

TEST_P(OutputSelectionTester, RejectsAPassThatChangesTheOrder) {
  // The last function is first now: the one after it is not found after
  // it in the list of before.
  EXPECT_EQ(run([](BinaryContext &, BinaryFunctionListType &Output) {
              if (Output.size() == 3)
                std::swap(Output[0], Output[2]);
              return Error::success();
            }),
            "BOLT-ERROR: internal error: the pass change-output added the "
            "function f1 to the output or changed the order of the output\n");
}

TEST_P(OutputSelectionTester, RejectsAPassThatChangesTheCodeOfAFunction) {
  // The list of the functions is the same, but one of them has one more
  // instruction than before.
  EXPECT_EQ(run([](BinaryContext &BC, BinaryFunctionListType &Output) {
              if (Output.size() == 3)
                addInstruction(BC, *Output[1]);
              return Error::success();
            }),
            "BOLT-ERROR: internal error: the pass change-output changed the "
            "number of non-pseudo instructions of the function f1\n");
}

TEST_P(OutputSelectionTester, ReturnsTheErrorOfThePass) {
  // A pass that fails is not checked: its own error is the one to report.
  EXPECT_EQ(run([](BinaryContext &BC, BinaryFunctionListType &Output) {
              if (Output.size() == 3)
                std::swap(Output[0], Output[2]);
              return createFatalBOLTError("the pass failed\n");
            }),
            "the pass failed\n");
}
