//===- JITLinkLinkerTest.cpp - Returning single-object link errors -------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "bolt/Rewrite/JITLinkLinker.h"
#include "bolt/Core/BinaryContext.h"
#include "llvm/BinaryFormat/ELF.h"
#include "llvm/DebugInfo/DWARF/DWARFContext.h"
#include "llvm/MC/MCParser/MCAsmParser.h"
#include "llvm/MC/MCParser/MCTargetAsmParser.h"
#include "llvm/Object/ObjectFile.h"
#include "llvm/ObjectYAML/yaml2obj.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/YAMLTraits.h"
#include "llvm/Testing/Support/Error.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace llvm::bolt;

namespace {

std::unique_ptr<BinaryContext> makeContext() {
  const Triple TT("aarch64-unknown-linux-gnu");
  return cantFail(BinaryContext::createBinaryContext(
      TT, TT, std::make_shared<orc::SymbolStringPool>(), "input", nullptr, true,
      nullptr, {outs(), errs()}));
}

std::unique_ptr<MemoryBuffer> assemble(StringRef Name, StringRef Asm) {
  auto BC = makeContext();
  SmallString<256> Bytes;
  raw_svector_ostream OS(Bytes);
  auto Streamer = BC->createStreamer(OS);
  SourceMgr SrcMgr;
  SrcMgr.AddNewSourceBuffer(MemoryBuffer::getMemBuffer(Asm, Name), SMLoc());
  std::unique_ptr<MCAsmParser> Parser(
      createMCAsmParser(SrcMgr, *BC->Ctx, *Streamer, *BC->AsmInfo));
  std::unique_ptr<MCTargetAsmParser> TargetParser(
      BC->TheTarget->createMCAsmParser(*BC->STI, *Parser, *BC->MII));
  Parser->setTargetParser(*TargetParser);
  if (Parser->Run(false))
    return nullptr;
  return MemoryBuffer::getMemBufferCopy(Bytes, Name);
}

/// Return the object that yaml2obj makes of \p Description.
std::unique_ptr<MemoryBuffer> objectFromYAML(StringRef Name,
                                             StringRef Description) {
  SmallString<0> Bytes;
  raw_svector_ostream OS(Bytes);
  yaml::Input YAML(Description);
  if (!yaml::convertYAML(YAML, OS, [](const Twine &) {}))
    return nullptr;
  return MemoryBuffer::getMemBufferCopy(Bytes, Name);
}

/// Return a relocatable object for x86-64.
std::unique_ptr<MemoryBuffer> otherTargetObject() {
  return objectFromYAML("other.o", "--- !ELF\n"
                                   "FileHeader:\n"
                                   "  Class: ELFCLASS64\n"
                                   "  Data: ELFDATA2LSB\n"
                                   "  Type: ET_REL\n"
                                   "  Machine: EM_X86_64\n"
                                   "Sections:\n"
                                   "  - Name: .text\n"
                                   "    Type: SHT_PROGBITS\n"
                                   "    Flags: [ SHF_ALLOC, SHF_EXECINSTR ]\n"
                                   "    AddressAlign: 1\n"
                                   "    Content: C3\n");
}

/// An error of a class of the caller.
struct NoRoomError : ErrorInfo<NoRoomError> {
  static char ID;
  void log(raw_ostream &OS) const override { OS << "no room for the sections"; }
  std::error_code convertToErrorCode() const override {
    return inconvertibleErrorCode();
  }
};
char NoRoomError::ID = 0;

class JITLinkLinkerTest : public ::testing::Test {
protected:
  void SetUp() override {
    LLVMInitializeAArch64TargetInfo();
    LLVMInitializeAArch64TargetMC();
    LLVMInitializeAArch64AsmParser();
    LLVMInitializeAArch64Disassembler();
    reset();
  }

  /// Start with a context without sections and a fresh linker. A section of
  /// an object whose name starts with \p OrgSecPrefix has the new contents
  /// of the section of the input with the rest of the name.
  void reset(StringRef OrgSecPrefix = "") {
    Linker.reset();
    BC = makeContext();
    auto Memory = std::make_unique<ExecutableFileMemoryManager>(*BC);
    Memory->setOrgSecPrefix(OrgSecPrefix);
    Linker = std::make_unique<JITLinkLinker>(*BC, std::move(Memory));
  }

  /// Return the eight bytes that the link wrote for \p Address, which is in
  /// the section \p Name that is mapped at \p SectionAddress.
  uint64_t read64(StringRef Name, uint64_t SectionAddress, uint64_t Address) {
    ErrorOr<BinarySection &> Section = BC->getUniqueSectionByName(Name);
    if (!Section || Address < SectionAddress ||
        Address - SectionAddress + 8 > Section->getOutputSize()) {
      ADD_FAILURE() << "no linked bytes for 0x" << Twine::utohexstr(Address);
      return 0;
    }
    return support::endian::read64le(Section->getOutputData() +
                                     (Address - SectionAddress));
  }

  /// Expect that a failed link left no symbol and no pointer into its
  /// memory, and that the context accepts no further link.
  void expectNothingLinked(StringRef Symbol) {
    for (BinarySection &Section : BC->sections()) {
      EXPECT_EQ(Section.getOutputData(), nullptr) << Section.getName().str();
      EXPECT_EQ(Section.getOutputSize(), 0u) << Section.getName().str();
      // A section of the input has the bytes of the input.
      if (!Section.hasSectionRef())
        EXPECT_EQ(Section.getData(), nullptr) << Section.getName().str();
    }
    EXPECT_FALSE(Linker->lookupSymbolInfo(Symbol));
    auto Later = assemble("later.o", ".text\nret\n");
    ASSERT_TRUE(Later);
    EXPECT_EQ(toString(Linker->linkObject(
                  Later->getMemBufferRef(),
                  [](BOLTLinker::SectionMapper) { return Error::success(); })),
              "expected a fresh linker");
  }

  std::unique_ptr<BinaryContext> BC;
  std::unique_ptr<JITLinkLinker> Linker;
};

constexpr uint64_t A = 0x10000, B = 0x20000;
TEST_F(JITLinkLinkerTest, LinksOneObjectAndReturnsItsFailure) {
  // The rules of loadObject(): a symbol that is not found is zero, and a
  // section does not have to be mapped.
  const char *const Source =
      ".text\n.globl code\ncode: adr x0, value\nret\n"
      ".data\n.globl value\nvalue: .xword code\n.xword unknown\n"
      ".section .rodata.unmapped,\"a\",@progbits\n.xword 1\n";
  auto Object = assemble("object.o", Source);
  ASSERT_TRUE(Object);
  auto map = [&](uint64_t Text, uint64_t Data) {
    return [&, Text, Data](BOLTLinker::SectionMapper Assign) {
      for (BinarySection &Section : BC->sections())
        if (Section.getName() == ".text")
          Assign(Section, Text);
        else if (Section.getName() == ".data")
          Assign(Section, Data);
      return Error::success();
    };
  };
  ASSERT_THAT_ERROR(Linker->linkObject(Object->getMemBufferRef(), map(A, B)),
                    Succeeded());
  EXPECT_EQ(read64(".data", B, B), A);
  EXPECT_EQ(read64(".data", B, B + 8), 0u);
  // One link for a linker.
  EXPECT_EQ(toString(Linker->linkObject(Object->getMemBufferRef(), map(A, B))),
            "expected a fresh linker");

  reset();
  auto Other = otherTargetObject();
  ASSERT_TRUE(Other);
  EXPECT_EQ(toString(Linker->linkObject(Other->getMemBufferRef(), map(A, B))),
            "incompatible target for other.o");

  // An adr instruction reaches one megabyte.
  EXPECT_THAT_ERROR(
      Linker->linkObject(Object->getMemBufferRef(), map(A, A + (2 << 20))),
      FailedWithMessage(testing::HasSubstr("out of range")));
  expectNothingLinked("code");

  reset();
  Error E = Linker->linkObject(Object->getMemBufferRef(),
                               [](BOLTLinker::SectionMapper) -> Error {
                                 return make_error<NoRoomError>();
                               });
  EXPECT_TRUE(E.isA<NoRoomError>());
  consumeError(std::move(E));
  expectNothingLinked("code");
}

TEST_F(JITLinkLinkerTest, RejectsASectionWithoutAName) {
  // A link gives such a section no ID, so the linker would not find it
  // after a failure, and the context would free its memory a second time.
  const std::string Nameless = "--- !ELF\n"
                               "FileHeader:\n"
                               "  Class: ELFCLASS64\n"
                               "  Data: ELFDATA2LSB\n"
                               "  Type: ET_REL\n"
                               "  Machine: EM_AARCH64\n"
                               "Sections:\n"
                               "  - Name: ''\n"
                               "    Type: SHT_PROGBITS\n"
                               "    AddressAlign: 4\n"
                               "    Content: C0035FD6\n";
  const std::string Loaded =
      Nameless + "    Flags: [ SHF_ALLOC, SHF_EXECINSTR ]\n";
  // A section of code gets memory also if it is not loaded: here it is
  // alive for its symbol, next to a section that is loaded.
  const std::string NotLoaded = Nameless +
                                "    Flags: [ SHF_EXECINSTR ]\n"
                                "  - Name: .text\n"
                                "    Type: SHT_PROGBITS\n"
                                "    Flags: [ SHF_ALLOC, SHF_EXECINSTR ]\n"
                                "    AddressAlign: 4\n"
                                "    Content: C0035FD6\n"
                                "Symbols:\n"
                                "  - Name: entry\n"
                                "    Index: 1\n"
                                "    Binding: STB_GLOBAL\n";
  for (const std::string &Description : {Loaded, NotLoaded}) {
    reset();
    auto Object = objectFromYAML("nameless.o", Description);
    ASSERT_TRUE(Object);
    Error E = Linker->linkObject(Object->getMemBufferRef(),
                                 [](BOLTLinker::SectionMapper) -> Error {
                                   return make_error<NoRoomError>();
                                 });
    EXPECT_EQ(toString(std::move(E)), "section without a name in nameless.o");
    for (BinarySection &Section : BC->sections())
      EXPECT_EQ(Section.getData(), nullptr) << Section.getName().str();
  }
}

} // namespace
