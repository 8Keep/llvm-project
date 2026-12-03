//===- bolt/unittest/Core/BinaryContext.cpp -------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "bolt/Core/BinaryContext.h"
#include "../../lib/Rewrite/FunctionSelection.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Rewrite/RewriteInstance.h"
#include "bolt/Utils/CommandLineOpts.h"
#include "llvm/BinaryFormat/ELF.h"
#include "llvm/DebugInfo/DWARF/DWARFContext.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/TargetParser/SubtargetFeature.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace llvm::object;
using namespace llvm::ELF;
using namespace bolt;

namespace {
struct BinaryContextTester : public testing::TestWithParam<Triple::ArchType> {
  void SetUp() override {
    initalizeLLVM();
    prepareElf();
    initializeBOLT();
  }

protected:
  void initalizeLLVM() {
#define BOLT_TARGET(target)                                                    \
  LLVMInitialize##target##TargetInfo();                                        \
  LLVMInitialize##target##TargetMC();                                          \
  LLVMInitialize##target##AsmParser();                                         \
  LLVMInitialize##target##Disassembler();                                      \
  LLVMInitialize##target##Target();                                            \
  LLVMInitialize##target##AsmPrinter();

#include "bolt/Core/TargetConfig.def"
  }

  void prepareElf() {
    memcpy(ElfBuf, "\177ELF", 4);
    ELF64LE::Ehdr *EHdr = reinterpret_cast<typename ELF64LE::Ehdr *>(ElfBuf);
    EHdr->e_ident[llvm::ELF::EI_CLASS] = llvm::ELF::ELFCLASS64;
    EHdr->e_ident[llvm::ELF::EI_DATA] = llvm::ELF::ELFDATA2LSB;
    EHdr->e_machine = convertTripleArchTypeToEMachine(GetParam());
    MemoryBufferRef Source(StringRef(ElfBuf, sizeof(ElfBuf)), "ELF");
    ObjFile = cantFail(ObjectFile::createObjectFile(Source));
  }

  void initializeBOLT() {
    const Triple TheTriple = GetParam();
    // Minimal test ELFs have no RISC-V attributes. RISC-V needs an empty
    // feature set for +relax, while other targets reject a non-null one.
    SubtargetFeatures Features;
    BC = cantFail(BinaryContext::createBinaryContext(
        TheTriple, TheTriple, std::make_shared<orc::SymbolStringPool>(),
        ObjFile->getFileName(), TheTriple.isRISCV() ? &Features : nullptr, true,
        DWARFContext::create(*ObjFile), {llvm::outs(), llvm::errs()}));
    ASSERT_FALSE(!BC);
    BC->initializeRelocationHandler(
        createRelocationHandler(TheTriple.getArch()));
  }

  char ElfBuf[sizeof(typename ELF64LE::Ehdr)] = {};
  std::unique_ptr<ObjectFile> ObjFile;
  std::unique_ptr<BinaryContext> BC;
};

} // namespace

#ifdef X86_AVAILABLE

INSTANTIATE_TEST_SUITE_P(X86, BinaryContextTester,
                         ::testing::Values(Triple::x86_64));

#endif

#ifdef RISCV_AVAILABLE

INSTANTIATE_TEST_SUITE_P(RISCV, BinaryContextTester,
                         ::testing::Values(Triple::riscv64));

#endif

#ifdef AARCH64_AVAILABLE

INSTANTIATE_TEST_SUITE_P(AArch64, BinaryContextTester,
                         ::testing::Values(Triple::aarch64));

TEST(BinaryContextFormats, IndependentInputAndObjectFormat) {
  LLVMInitializeAArch64TargetInfo();
  LLVMInitializeAArch64TargetMC();
  LLVMInitializeAArch64Disassembler();
  const Triple Input("aarch64-apple-darwin");
  for (auto ObjectFormat : {Triple::MachO, Triple::ELF}) {
    Triple Emit = Input;
    Emit.setObjectFormat(ObjectFormat);
    auto BC = cantFail(BinaryContext::createBinaryContext(
        Input, Emit, std::make_shared<orc::SymbolStringPool>(), "input",
        nullptr, true, nullptr, {outs(), errs()}));
    EXPECT_TRUE(BC->isMachO());
    EXPECT_FALSE(BC->isELF());
    EXPECT_EQ(BC->emitsELF(), ObjectFormat == Triple::ELF);
    EXPECT_EQ(BC->Ctx->getTargetTriple(), Emit);
    EXPECT_EQ(BC->getCodeSection("__test")->getBeginSymbol() != nullptr,
              ObjectFormat == Triple::ELF);
  }
}

TEST_P(BinaryContextTester, FlushPendingRelocCALL26) {
  if (GetParam() != Triple::aarch64)
    GTEST_SKIP();

  // This test checks that AArch64 encodeValue used by flushPendingRelocations
  // returns correctly encoded values for CALL26 relocation for both backward
  // and forward branches.
  //
  // The offsets layout is:
  // 4:  func1
  // 8:  bl func1
  // 12: bl func2
  // 16: func2

  constexpr size_t DataSize = 20;
  uint8_t *Data = new uint8_t[DataSize];
  BinarySection &BS = BC->registerOrUpdateSection(
      ".text", ELF::SHT_PROGBITS, ELF::SHF_EXECINSTR | ELF::SHF_ALLOC, Data,
      DataSize, 4);
  MCSymbol *RelSymbol1 = BC->getOrCreateGlobalSymbol(4, "Func1");
  ASSERT_TRUE(RelSymbol1);
  BS.addPendingRelocation(
      Relocation{8, RelSymbol1, ELF::R_AARCH64_CALL26, 0, 0});
  MCSymbol *RelSymbol2 = BC->getOrCreateGlobalSymbol(16, "Func2");
  ASSERT_TRUE(RelSymbol2);
  BS.addPendingRelocation(
      Relocation{12, RelSymbol2, ELF::R_AARCH64_CALL26, 0, 0});

  SmallString<64> TempPath;
  int FD;
  sys::fs::createTemporaryFile("bolt-test-call26", "bin", FD, TempPath);
  raw_fd_ostream OS(FD, true);
  BS.flushPendingRelocations(OS, [&](const MCSymbol *S) {
    return S == RelSymbol1 ? 4 : S == RelSymbol2 ? 16 : 0;
  });
  auto MBOrErr = MemoryBuffer::getFile(TempPath);
  ASSERT_TRUE(MBOrErr);
  const char *Vect = MBOrErr.get()->getBufferStart();

  const uint8_t Func1Call[4] = {255, 255, 255, 151};
  const uint8_t Func2Call[4] = {1, 0, 0, 148};

  EXPECT_FALSE(memcmp(Func1Call, &Vect[8], 4)) << "Wrong backward call value\n";
  EXPECT_FALSE(memcmp(Func2Call, &Vect[12], 4)) << "Wrong forward call value\n";
  sys::fs::remove(TempPath);
}

TEST_P(BinaryContextTester, FlushPendingRelocJUMP26) {
  if (GetParam() != Triple::aarch64)
    GTEST_SKIP();

  // This test checks that AArch64 encodeValue used by flushPendingRelocations
  // returns correctly encoded values for R_AARCH64_JUMP26 relocation for both
  // backward and forward branches.
  //
  // The offsets layout is:
  // 4:  func1
  // 8:  b func1
  // 12: b func2
  // 16: func2

  const uint64_t Size = 20;
  char *Data = new char[Size];
  BinarySection &BS = BC->registerOrUpdateSection(
      ".text", ELF::SHT_PROGBITS, ELF::SHF_EXECINSTR | ELF::SHF_ALLOC,
      (uint8_t *)Data, Size, 4);
  MCSymbol *RelSymbol1 = BC->getOrCreateGlobalSymbol(4, "Func1");
  ASSERT_TRUE(RelSymbol1);
  BS.addPendingRelocation(
      Relocation{8, RelSymbol1, ELF::R_AARCH64_JUMP26, 0, 0});
  MCSymbol *RelSymbol2 = BC->getOrCreateGlobalSymbol(16, "Func2");
  ASSERT_TRUE(RelSymbol2);
  BS.addPendingRelocation(
      Relocation{12, RelSymbol2, ELF::R_AARCH64_JUMP26, 0, 0});

  SmallString<64> TempPath;
  int FD;
  sys::fs::createTemporaryFile("bolt-test-jump26", "bin", FD, TempPath);
  raw_fd_ostream OS(FD, true);
  BS.flushPendingRelocations(OS, [&](const MCSymbol *S) {
    return S == RelSymbol1 ? 4 : S == RelSymbol2 ? 16 : 0;
  });
  auto MBOrErr = MemoryBuffer::getFile(TempPath);
  ASSERT_TRUE(MBOrErr);
  const char *Vect = MBOrErr.get()->getBufferStart();

  const uint8_t Func1Call[4] = {255, 255, 255, 23};
  const uint8_t Func2Call[4] = {1, 0, 0, 20};

  EXPECT_FALSE(memcmp(Func1Call, &Vect[8], 4))
      << "Wrong backward branch value\n";
  EXPECT_FALSE(memcmp(Func2Call, &Vect[12], 4))
      << "Wrong forward branch value\n";
  sys::fs::remove(TempPath);
}

TEST_P(BinaryContextTester,
       FlushOptionalOutOfRangePendingRelocCALL26_ForcePatchOn) {
  if (GetParam() != Triple::aarch64)
    GTEST_SKIP();

  // Tests that flushPendingRelocations can skip flushing any optional pending
  // relocations that cannot be encoded, given that PatchEntries runs.
  opts::ForcePatch = true;

  opts::Verbosity = 1;
  testing::internal::CaptureStdout();

  BinarySection &BS = BC->registerOrUpdateSection(
      ".text", ELF::SHT_PROGBITS, ELF::SHF_EXECINSTR | ELF::SHF_ALLOC);
  MCSymbol *RelSymbol = BC->getOrCreateGlobalSymbol(4, "Func");
  ASSERT_TRUE(RelSymbol);
  Relocation Reloc{8, RelSymbol, ELF::R_AARCH64_CALL26, 0, 0};
  Reloc.setOptional();
  BS.addPendingRelocation(Reloc);

  SmallString<64> TempPath;
  int FD;
  sys::fs::createTemporaryFile("bolt-test-outofrange", "bin", FD, TempPath);
  raw_fd_ostream OS(FD, true);
  // Resolve relocation symbol to a high value so encoding will be out of range.
  BS.flushPendingRelocations(OS, [&](const MCSymbol *S) { return 0x800000F; });
  outs().flush();
  std::string CapturedStdOut = testing::internal::GetCapturedStdout();
  EXPECT_EQ(CapturedStdOut,
            "BOLT-INFO: skipped 1 out-of-range optional relocations\n");
  sys::fs::remove(TempPath);
}

#endif

TEST_P(BinaryContextTester, SelectPseudoFunction) {
  BinarySection &Text = BC->registerOrUpdateSection(
      ".text", ELF::SHT_PROGBITS, ELF::SHF_EXECINSTR | ELF::SHF_ALLOC);
  BinaryFunction &Pseudo = *BC->createBinaryFunction("stub", Text, 0x1000, 4);
  Pseudo.setPseudo(true);
  ASSERT_TRUE(Pseudo.isSimple());
  ASSERT_FALSE(Pseudo.hasExternalRefRelocations());

  FunctionSelection::fromCommandLine(*BC, nullptr).selectPrimaryFunctions(*BC);

  // Ignore the pseudo function without making it non-simple.
  EXPECT_TRUE(Pseudo.isIgnored());
  EXPECT_TRUE(Pseudo.hasExternalRefRelocations());
  EXPECT_TRUE(Pseudo.isSimple());
}

TEST_P(BinaryContextTester, CodeMovementMode) {
  // Code is rewritten in place unless the rewriter selects another mode.
  EXPECT_EQ(BC->getCodeMovementMode(), CodeMovementMode::InPlace);
  EXPECT_FALSE(BC->HasRelocations);
  EXPECT_FALSE(BC->relocatesFunctions());
  EXPECT_FALSE(BC->usesInputRelocations());

  // Functions get new addresses in the two other modes. Only one of them
  // has the relocations of the input.
  BC->setCodeMovementMode(CodeMovementMode::Relocations);
  EXPECT_EQ(BC->getCodeMovementMode(), CodeMovementMode::Relocations);
  EXPECT_TRUE(BC->HasRelocations);
  EXPECT_TRUE(BC->relocatesFunctions());
  EXPECT_TRUE(BC->usesInputRelocations());

  BC->setCodeMovementMode(CodeMovementMode::EntryRedirect);
  EXPECT_EQ(BC->getCodeMovementMode(), CodeMovementMode::EntryRedirect);
  EXPECT_TRUE(BC->HasRelocations);
  EXPECT_TRUE(BC->relocatesFunctions());
  EXPECT_FALSE(BC->usesInputRelocations());

  BC->setCodeMovementMode(CodeMovementMode::InPlace);
  EXPECT_EQ(BC->getCodeMovementMode(), CodeMovementMode::InPlace);
  EXPECT_FALSE(BC->HasRelocations);
  EXPECT_FALSE(BC->relocatesFunctions());
  EXPECT_FALSE(BC->usesInputRelocations());
}

TEST_P(BinaryContextTester, ExceptionTableConstraints) {
  BC->initializeTarget(std::unique_ptr<MCPlusBuilder>(createMCPlusBuilder(
      GetParam(), BC->MIA.get(), BC->MII.get(), BC->MRI.get(), BC->STI.get())));
  EXPECT_FALSE(BC->getExceptionTableConstraints().LandingPadsInOwnFragment);
  EXPECT_FALSE(BC->getExceptionTableConstraints().TableForEveryFragment);

  // A function with an exception table, split into a fragment with a call
  // and a fragment that starts with the landing pad and has no call site.
  BinaryFunction *BF = BC->createInjectedBinaryFunction("BF", true);
  BinaryBasicBlock *EntryBB = BF->addBasicBlock();
  BinaryBasicBlock *LandingPadBB = BF->addBasicBlock();
  MCInst Call;
  BC->MIB->createCall(Call, BF->getSymbol(), BC->Ctx.get());
  BC->MIB->addEHInfo(Call, MCPlus::MCLandingPad(LandingPadBB->getLabel(), 0));
  EntryBB->addInstruction(Call);
  BF->recomputeLandingPads();
  ASSERT_TRUE(LandingPadBB->isLandingPad());
  LandingPadBB->setFragmentNum(FragmentNum::cold());
  BF->getLayout().update({EntryBB, LandingPadBB});
  BF->setLSDAAddress(0x1000);
  const FunctionFragment &Main = BF->getLayout().getMainFragment();
  const FunctionFragment &Cold =
      BF->getLayout().getFragment(FragmentNum::cold());
  ASSERT_TRUE(Cold.isSplitFragment());

  EXPECT_FALSE(BF->hasLandingPadPadding(Main));
  EXPECT_FALSE(BF->hasLandingPadPadding(Cold));
  EXPECT_EQ(BF->getLSDASymbol(FragmentNum::cold()), nullptr);

  ExceptionTableConstraints Constraints;
  Constraints.LandingPadsInOwnFragment = true;
  BC->setExceptionTableConstraints(Constraints);
  EXPECT_FALSE(BF->hasLandingPadPadding(Main));
  EXPECT_TRUE(BF->hasLandingPadPadding(Cold));
  EXPECT_EQ(BF->getLSDASymbol(FragmentNum::cold()), nullptr);

  Constraints.TableForEveryFragment = true;
  BC->setExceptionTableConstraints(Constraints);
  EXPECT_NE(BF->getLSDASymbol(FragmentNum::cold()), nullptr);
}

TEST_P(BinaryContextTester, BaseAddress) {
  // Check that  base address calculation is correct for a binary with the
  // following segment layout:
  BC->SegmentMapInfo[0] =
      SegmentInfo{0, 0x10e8c2b4, 0, 0x10e8c2b4, 0x1000, true, false};
  BC->SegmentMapInfo[0x10e8d2b4] = SegmentInfo{
      0x10e8d2b4, 0x3952faec, 0x10e8c2b4, 0x3952faec, 0x1000, true, false};
  BC->SegmentMapInfo[0x4a3bddc0] = SegmentInfo{
      0x4a3bddc0, 0x148e828, 0x4a3bbdc0, 0x148e828, 0x1000, true, false};
  BC->SegmentMapInfo[0x4b84d5e8] = SegmentInfo{
      0x4b84d5e8, 0x294f830, 0x4b84a5e8, 0x3d3820, 0x1000, true, false};

  std::optional<uint64_t> BaseAddress =
      BC->getBaseAddressForMapping(0x7f13f5556000, 0x10e8c000);
  ASSERT_TRUE(BaseAddress.has_value());
  ASSERT_EQ(*BaseAddress, 0x7f13e46c9000ULL);

  BaseAddress = BC->getBaseAddressForMapping(0x7f13f5556000, 0x137a000);
  ASSERT_FALSE(BaseAddress.has_value());
}

TEST_P(BinaryContextTester, BaseAddress2) {
  // Check that base address calculation is correct for a binary if the
  // alignment in ELF file are different from pagesize.
  // The segment layout is as follows:
  BC->SegmentMapInfo[0] =
      SegmentInfo{0, 0x2177c, 0, 0x2177c, 0x10000, true, false};
  BC->SegmentMapInfo[0x31860] =
      SegmentInfo{0x31860, 0x370, 0x21860, 0x370, 0x10000, true, false};
  BC->SegmentMapInfo[0x41c20] =
      SegmentInfo{0x41c20, 0x1f8, 0x21c20, 0x1f8, 0x10000, true, false};
  BC->SegmentMapInfo[0x54e18] =
      SegmentInfo{0x54e18, 0x51, 0x24e18, 0x51, 0x10000, true, false};

  std::optional<uint64_t> BaseAddress =
      BC->getBaseAddressForMapping(0xaaaaea444000, 0x21000);
  ASSERT_TRUE(BaseAddress.has_value());
  ASSERT_EQ(*BaseAddress, 0xaaaaea413000ULL);

  BaseAddress = BC->getBaseAddressForMapping(0xaaaaea444000, 0x11000);
  ASSERT_FALSE(BaseAddress.has_value());
}

TEST_P(BinaryContextTester, BaseAddressSegmentsSmallerThanAlignment) {
  // Check that the correct segment is used to compute the base address
  // when multiple segments are close together in the ELF file (closer
  // than the required alignment in the process space).
  // See https://github.com/llvm/llvm-project/issues/109384
  BC->SegmentMapInfo[0] =
      SegmentInfo{0, 0x1d1c, 0, 0x1d1c, 0x10000, false, false};
  BC->SegmentMapInfo[0x11d40] =
      SegmentInfo{0x11d40, 0x11e0, 0x1d40, 0x11e0, 0x10000, true, false};
  BC->SegmentMapInfo[0x22f20] =
      SegmentInfo{0x22f20, 0x10e0, 0x2f20, 0x1f0, 0x10000, false, false};
  BC->SegmentMapInfo[0x33110] =
      SegmentInfo{0x33110, 0x89, 0x3110, 0x88, 0x10000, false, false};

  std::optional<uint64_t> BaseAddress =
      BC->getBaseAddressForMapping(0xaaaaaaab1000, 0x1000);
  ASSERT_TRUE(BaseAddress.has_value());
  ASSERT_EQ(*BaseAddress, 0xaaaaaaaa0000ULL);
}
