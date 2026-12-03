//===- bolt/unittests/Rewrite/BinarySectionMachOTest.cpp ------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Tests of how BinarySection describes a section of a Mach-O file: its name,
// where its bytes are, and the type and the flags in the terms of ELF that the
// rest of BOLT reads.
//
//===----------------------------------------------------------------------===//

#include "MachOTestUtils.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinarySection.h"
#include "llvm/BinaryFormat/ELF.h"
#include "llvm/BinaryFormat/MachO.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/TargetSelect.h"
#include "gtest/gtest.h"
#include <cstddef>

using namespace llvm;
using namespace llvm::bolt;
using namespace llvm::bolt::machotest;

namespace {

class BinarySectionMachO : public ::testing::Test {
protected:
  void SetUp() override {
    LLVMInitializeAArch64TargetInfo();
    LLVMInitializeAArch64TargetMC();
    LLVMInitializeAArch64AsmParser();
    LLVMInitializeAArch64Disassembler();
  }

  /// Set the flags, which are the type and the attributes, of the section
  /// \p Sect of the segment \p Seg in the image \p Bytes.
  static void setSectionFlags(std::string &Bytes, StringRef Seg, StringRef Sect,
                              uint32_t Flags) {
    setSectionField(Bytes, Seg, Sect, offsetof(MachO::section_64, flags),
                    Flags);
  }

  /// Set the file offset of the section \p Sect of the segment \p Seg
  /// in the image \p Bytes.
  static void setSectionOffset(std::string &Bytes, StringRef Seg,
                               StringRef Sect, uint32_t FileOffset) {
    setSectionField(Bytes, Seg, Sect, offsetof(MachO::section_64, offset),
                    FileOffset);
  }

  /// Set the 32-bit field at the offset \p Field of the header of the
  /// section \p Sect of the segment \p Seg in the image \p Bytes.
  static void setSectionField(std::string &Bytes, StringRef Seg, StringRef Sect,
                              size_t Field, uint32_t Value) {
    Expected<std::unique_ptr<TestImage>> ImageOrErr = TestImage::create(Bytes);
    ASSERT_TRUE(bool(ImageOrErr)) << toString(ImageOrErr.takeError());
    const Segment *S = (*ImageOrErr)->findSegment(Seg);
    ASSERT_TRUE(S) << "no segment " << Seg.str();
    // The headers of the sections follow the command of their segment.
    for (size_t I = 0; I != S->Sections.size(); ++I) {
      if (sectionName(S->Sections[I]) != Sect)
        continue;
      const uint64_t Offset =
          (*ImageOrErr)->commands()[S->CommandIndex].Offset +
          sizeof(MachO::segment_command_64) + I * sizeof(MachO::section_64) +
          Field;
      ASSERT_LE(Offset + sizeof(uint32_t), Bytes.size());
      support::endian::write32le(&Bytes[Offset], Value);
      return;
    }
    FAIL() << "no section " << Sect.str() << " in " << Seg.str();
  }

  /// Register the sections of the image \p Bytes with a context for it. The
  /// context emits ELF objects, as the rewriter of arm64 files does, or
  /// Mach-O objects if \p EmitsMachO is set.
  void load(const std::string &Bytes, bool EmitsMachO = false) {
    BC.reset();
    Image.reset();
    Expected<std::unique_ptr<TestImage>> ImageOrErr = TestImage::create(Bytes);
    ASSERT_TRUE(bool(ImageOrErr)) << toString(ImageOrErr.takeError());
    Image = std::move(*ImageOrErr);
    const Triple Input = Image->object().makeTriple();
    Triple Emit = Input;
    if (!EmitsMachO)
      Emit.setObjectFormat(Triple::ELF);
    BC = cantFail(BinaryContext::createBinaryContext(
        Input, Emit, std::make_shared<orc::SymbolStringPool>(), "input",
        nullptr, true, nullptr, {outs(), errs()}));
    for (const object::SectionRef &Section : Image->object().sections())
      BC->registerSection(Section);
  }

  /// Return the section \p Name, or null after a test failure.
  const BinarySection *find(StringRef Name) {
    ErrorOr<BinarySection &> Section = BC->getUniqueSectionByName(Name);
    EXPECT_TRUE(bool(Section)) << "no section " << Name.str();
    return Section ? &*Section : nullptr;
  }

  // The sections of the context refer to the image: the context goes first.
  std::unique_ptr<TestImage> Image;
  std::unique_ptr<BinaryContext> BC;
};

TEST_F(BinarySectionMachO, NamesASectionWithItsSegmentForELFObjects) {
  ImageLayout Layout;
  load(buildImage(ImageSpec(), &Layout));
  ASSERT_TRUE(BC);

  const BinarySection *Text = find("__TEXT,__text");
  ASSERT_TRUE(Text);
  EXPECT_EQ(Text->getName(), "__TEXT,__text");
  EXPECT_EQ(Text->getAddress(), Layout.ImageBase + Layout.TextOffset);
  EXPECT_EQ(Text->getSize(), Layout.TextSize);
  EXPECT_EQ(Text->getInputFileOffset(), Layout.TextOffset);
  EXPECT_EQ(Text->getContents(),
            Image->data().substr(Layout.TextOffset, Layout.TextSize));
  // The section name alone is not a name of a section.
  EXPECT_FALSE(BC->getUniqueSectionByName("__text"));
}

TEST_F(BinarySectionMachO, NamesASectionWithoutItsSegmentForMachOObjects) {
  load(buildImage(ImageSpec()), /*EmitsMachO=*/true);
  ASSERT_TRUE(BC);

  const BinarySection *Text = find("__text");
  ASSERT_TRUE(Text);
  EXPECT_EQ(Text->getName(), "__text");
  EXPECT_FALSE(BC->getUniqueSectionByName("__TEXT,__text"));
}

TEST_F(BinarySectionMachO, ASectionIsCodeByItsAttribute) {
  std::string Bytes = buildImage(ImageSpec());
  load(Bytes);
  ASSERT_TRUE(BC);
  const BinarySection *Text = find("__TEXT,__text");
  const BinarySection *UnwindInfo = find("__TEXT,__unwind_info");
  ASSERT_TRUE(Text && UnwindInfo);
  EXPECT_TRUE(Text->isText());
  EXPECT_EQ(Text->getELFType(), unsigned(ELF::SHT_PROGBITS));
  EXPECT_EQ(Text->getELFFlags(), unsigned(ELF::SHF_ALLOC | ELF::SHF_EXECINSTR));
  EXPECT_FALSE(UnwindInfo->isText());
  EXPECT_EQ(UnwindInfo->getELFFlags(), unsigned(ELF::SHF_ALLOC));

  // The name __text does not make code, and another name does not prevent
  // it.
  setSectionFlags(Bytes, "__TEXT", "__text", MachO::S_REGULAR);
  setSectionFlags(Bytes, "__TEXT", "__unwind_info",
                  MachO::S_REGULAR | MachO::S_ATTR_PURE_INSTRUCTIONS);
  load(Bytes);
  ASSERT_TRUE(BC);
  Text = find("__TEXT,__text");
  UnwindInfo = find("__TEXT,__unwind_info");
  ASSERT_TRUE(Text && UnwindInfo);
  EXPECT_FALSE(Text->isText());
  EXPECT_TRUE(UnwindInfo->isText());
}

TEST_F(BinarySectionMachO, ASectionIsWritableByTheMaximumProtection) {
  // The initial protection of a segment decides if the segment cannot get
  // more later.
  load(buildImage(ImageSpec()));
  ASSERT_TRUE(BC);

  const BinarySection *Text = find("__TEXT,__text");
  const BinarySection *UnwindInfo = find("__TEXT,__unwind_info");
  const BinarySection *GOT = find("__DATA,__got");
  ASSERT_TRUE(Text && UnwindInfo && GOT);
  EXPECT_FALSE(Text->isWritable());
  EXPECT_FALSE(UnwindInfo->isWritable());
  EXPECT_TRUE(GOT->isWritable());
  EXPECT_FALSE(GOT->isText());
  EXPECT_EQ(GOT->getELFFlags(), unsigned(ELF::SHF_ALLOC | ELF::SHF_WRITE));

  // Every segment of this image may get every protection later, as in an
  // x86-64 image of an older linker: the program may write all of it.
  ImageSpec Spec;
  Spec.MaxProt =
      MachO::VM_PROT_READ | MachO::VM_PROT_WRITE | MachO::VM_PROT_EXECUTE;
  load(buildImage(Spec));
  ASSERT_TRUE(BC);

  Text = find("__TEXT,__text");
  UnwindInfo = find("__TEXT,__unwind_info");
  GOT = find("__DATA,__got");
  ASSERT_TRUE(Text && UnwindInfo && GOT);
  EXPECT_TRUE(Text->isWritable());
  EXPECT_TRUE(Text->isText());
  EXPECT_TRUE(UnwindInfo->isWritable());
  EXPECT_TRUE(GOT->isWritable());
}

TEST_F(BinarySectionMachO, ASegmentThatDyldProtectsLaterIsWritable) {
  // The segment is loaded writable, and dyld takes that away when it has
  // applied the fixups: the contents of the file are not the contents at
  // run time.
  ImageSpec Spec;
  Spec.DataConstFlags = MachO::SG_READ_ONLY;
  load(buildImage(Spec));
  ASSERT_TRUE(BC);

  const BinarySection *GOT = find("__DATA_CONST,__got");
  ASSERT_TRUE(GOT);
  EXPECT_TRUE(GOT->isWritable());
}

TEST_F(BinarySectionMachO, AZeroFillSectionIsVirtual) {
  // The three zero-fill types; the last one is the type of the section of the
  // thread-local variables without initial values. A linker gives such a
  // section the file offset 0: the section has no bytes in the file, and the
  // first bytes of the file are not its contents. A header that names a file
  // offset does not give the section bytes either.
  for (uint32_t Type : {MachO::S_ZEROFILL, MachO::S_GB_ZEROFILL,
                        MachO::S_THREAD_LOCAL_ZEROFILL}) {
    for (bool HasFileOffset : {false, true}) {
      // libObject does not read a file in which a section of this type has the
      // file offset of the Mach-O header.
      if (Type == MachO::S_GB_ZEROFILL && !HasFileOffset)
        continue;
      std::string Bytes = buildImage(ImageSpec());
      setSectionFlags(Bytes, "__DATA", "__data", Type);
      if (!HasFileOffset)
        setSectionOffset(Bytes, "__DATA", "__data", 0);
      load(Bytes);
      ASSERT_TRUE(BC);

      const BinarySection *Data = find("__DATA,__data");
      ASSERT_TRUE(Data);
      EXPECT_TRUE(Data->isVirtual()) << "type " << Type;
      EXPECT_EQ(Data->getELFType(), unsigned(ELF::SHT_NOBITS));
      EXPECT_TRUE(Data->isWritable());
      EXPECT_TRUE(Data->getContents().empty()) << "type " << Type;
      EXPECT_EQ(Data->getData(), nullptr) << "type " << Type;
      EXPECT_EQ(Data->getInputFileOffset() == 0, !HasFileOffset);
    }
  }
}

TEST_F(BinarySectionMachO, ASectionWithSomeInstructionsCanHaveInstructions) {
  std::string Bytes = buildImage(ImageSpec());
  setSectionFlags(Bytes, "__TEXT", "__unwind_info",
                  MachO::S_REGULAR | MachO::S_ATTR_SOME_INSTRUCTIONS);
  load(Bytes);
  ASSERT_TRUE(BC);

  const BinarySection *Text = find("__TEXT,__text");
  const BinarySection *Some = find("__TEXT,__unwind_info");
  const BinarySection *Data = find("__DATA,__data");
  ASSERT_TRUE(Text && Some && Data);
  EXPECT_TRUE(Text->isText());
  EXPECT_TRUE(Text->canHaveInstructions());
  EXPECT_FALSE(Some->isText());
  EXPECT_TRUE(Some->canHaveInstructions());
  EXPECT_FALSE(Data->isText());
  EXPECT_FALSE(Data->canHaveInstructions());
}

} // namespace
