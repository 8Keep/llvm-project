//===- JITLinkLinkerTest.cpp - Linking several objects in one graph -------===//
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
  using Layout = std::vector<std::pair<StringRef, uint64_t>>;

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
    Mappings = 0;
  }

  /// Link the objects that are assembled from \p Sources. The mapper gives
  /// each section that \p Addresses names its address and maps no other.
  Error link(ArrayRef<StringRef> Sources, const Layout &Addresses,
             function_ref<Error(jitlink::LinkGraph &)> Prepare = nullptr) {
    std::vector<std::unique_ptr<MemoryBuffer>> Buffers;
    SmallVector<MemoryBufferRef> Objects;
    for (StringRef Source : Sources) {
      Buffers.push_back(
          assemble(("object" + Twine(Buffers.size())).str(), Source));
      if (!Buffers.back())
        return createStringError("the test object does not assemble");
      Objects.push_back(Buffers.back()->getMemBufferRef());
    }
    return Linker->loadObjects(
        Objects,
        [&](BOLTLinker::SectionMapper Assign) {
          ++Mappings;
          for (BinarySection &Section : BC->sections())
            if (Section.hasValidSectionID())
              for (const auto &[Name, Address] : Addresses)
                if (Section.getName() == Name)
                  Assign(Section, Address);
          return Error::success();
        },
        Prepare);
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
    EXPECT_EQ(toString(link({".data\nlater: .xword 1\n"}, {{".data", 0x1000}})),
              "expected objects and a fresh linker");
  }

  /// An input file. The context refers to its sections, so it is declared
  /// before the context and goes after it.
  std::unique_ptr<MemoryBuffer> InputBuffer;
  std::unique_ptr<object::ObjectFile> InputFile;
  std::unique_ptr<BinaryContext> BC;
  std::unique_ptr<JITLinkLinker> Linker;
  unsigned Mappings = 0;
};

constexpr uint64_t A = 0x10000, B = 0x20000;
const char *const First = ".data\n.globl first\nfirst: .xword second+8\n";
const char *const Second = ".data\n.globl second\nsecond: .xword first+4\n";

TEST_F(JITLinkLinkerTest, ResolvesBothDirectionsBeforeFixups) {
  ASSERT_THAT_ERROR(
      link({First, Second}, {{".data", A}, {".data.bolt.extra.1", B}}),
      Succeeded());
  EXPECT_EQ(Mappings, 1u);
  EXPECT_EQ(read64(".data", A, A), B + 8);
  EXPECT_EQ(read64(".data.bolt.extra.1", B, B), A + 4);
  std::optional<BOLTLinker::SymbolInfo> Symbol =
      Linker->lookupSymbolInfo("second");
  ASSERT_TRUE(Symbol);
  EXPECT_EQ(Symbol->Address, B);
}

TEST_F(JITLinkLinkerTest, RejectsASecondLinkIntoTheContext) {
  const Layout Addresses = {{".data", A}, {".data.bolt.extra.1", B}};
  ASSERT_THAT_ERROR(link({First, Second}, Addresses), Succeeded());
  EXPECT_EQ(toString(link({First, Second}, Addresses)),
            "expected objects and a fresh linker");
  // A failure of another linker would take the sections of the first link.
  JITLinkLinker Other(*BC, std::make_unique<ExecutableFileMemoryManager>(*BC));
  auto Object = assemble("object.o", ".data\nthird: .xword 3\n");
  ASSERT_TRUE(Object);
  Error E = Other.loadObjects(
      {Object->getMemBufferRef()},
      [](BOLTLinker::SectionMapper) { return Error::success(); });
  EXPECT_EQ(toString(std::move(E)), "expected objects and a fresh linker");
  EXPECT_EQ(read64(".data", A, A), B + 8);
}

TEST_F(JITLinkLinkerTest, ReturnsASectionThatIsNotMapped) {
  EXPECT_EQ(toString(link({First, Second}, {{".data", A}})),
            "unmapped section .data.bolt.extra.1");
  EXPECT_EQ(Mappings, 1u);
  expectNothingLinked("first");
}

TEST_F(JITLinkLinkerTest, ReturnsSectionsThatOverlap) {
  EXPECT_EQ(toString(link({First, Second},
                          {{".data", A}, {".data.bolt.extra.1", A + 4}})),
            "overlapping sections");
  expectNothingLinked("second");
  reset();
  EXPECT_THAT_ERROR(
      link({First, Second}, {{".data", A}, {".data.bolt.extra.1", A + 8}}),
      Succeeded());
}

TEST_F(JITLinkLinkerTest, ReturnsAMappingThatIsNotAligned) {
  // The second object requires more alignment than the first one.
  const char *const Aligned =
      ".data\n.p2align 4\n.globl second\nsecond: .xword first+4\n";
  EXPECT_EQ(toString(link({First, Aligned},
                          {{".data", A}, {".data.bolt.extra.1", B + 8}})),
            "unaligned or overflowing mapping for .data.bolt.extra.1");
  expectNothingLinked("first");
  reset();
  EXPECT_THAT_ERROR(
      link({First, Aligned}, {{".data", A + 8}, {".data.bolt.extra.1", B}}),
      Succeeded());
  EXPECT_EQ(read64(".data", A + 8, A + 8), B + 8);
}

TEST_F(JITLinkLinkerTest, ReturnsASecondMappingOfASection) {
  EXPECT_EQ(toString(link(
                {First, Second},
                {{".data", A}, {".data", A + 16}, {".data.bolt.extra.1", B}})),
            "invalid or duplicate mapping for .data");
  expectNothingLinked("first");
}

TEST_F(JITLinkLinkerTest, ReturnsAMappingPastTheLastAddress) {
  EXPECT_EQ(toString(link({First, Second}, {{".data", UINT64_MAX - 7},
                                            {".data.bolt.extra.1", B}})),
            "unaligned or overflowing mapping for .data");
  expectNothingLinked("first");
}

TEST_F(JITLinkLinkerTest, AlignsThePartsOfASection) {
  // Two sections of one object with one name are two parts of one section.
  // The linker promises no order for them.
  const char *const Parts =
      ".section .rodata.parts,\"a\",@progbits,unique,1\n"
      ".p2align 2\n.globl small\nsmall: .long 0x11111111\n"
      ".section .rodata.parts,\"a\",@progbits,unique,2\n"
      ".p2align 4\n.globl large\nlarge: .xword 0x2222222222222222\n";
  // The section needs the alignment of its most aligned part.
  EXPECT_EQ(toString(link({Parts}, {{".rodata.parts", A + 4}})),
            "unaligned or overflowing mapping for .rodata.parts");
  reset();
  ASSERT_THAT_ERROR(link({Parts}, {{".rodata.parts", A}}), Succeeded());
  std::optional<BOLTLinker::SymbolInfo> Small =
      Linker->lookupSymbolInfo("small");
  std::optional<BOLTLinker::SymbolInfo> Large =
      Linker->lookupSymbolInfo("large");
  ASSERT_TRUE(Small && Large);
  EXPECT_EQ(Small->Address % 4, 0u);
  EXPECT_EQ(Large->Address % 16, 0u);
  EXPECT_TRUE(Small->Address + 4 <= Large->Address ||
              Large->Address + 8 <= Small->Address);
  EXPECT_EQ(read64(".rodata.parts", A, Large->Address), 0x2222222222222222u);
  ErrorOr<BinarySection &> Section =
      BC->getUniqueSectionByName(".rodata.parts");
  ASSERT_TRUE(Section);
  EXPECT_EQ(Section->getAlignment(), 16u);
  ASSERT_GE(Small->Address, A);
  ASSERT_LE(Small->Address - A + 4, Section->getOutputSize());
  EXPECT_EQ(
      support::endian::read32le(Section->getOutputData() + Small->Address - A),
      0x11111111u);
}

TEST_F(JITLinkLinkerTest, ClearsTheBytesBetweenThePartsOfASection) {
  // Two parts of one byte, each aligned to 16 bytes: whichever comes first,
  // 15 bytes of the section lie between them. The writer copies them too.
  const char *const Parts = ".section .rodata.parts,\"a\",@progbits,unique,1\n"
                            ".p2align 4\n.byte 0x11\n"
                            ".section .rodata.parts,\"a\",@progbits,unique,2\n"
                            ".p2align 4\n.byte 0x22\n";
  ASSERT_THAT_ERROR(link({Parts}, {{".rodata.parts", A}}), Succeeded());
  ErrorOr<BinarySection &> Section =
      BC->getUniqueSectionByName(".rodata.parts");
  ASSERT_TRUE(Section);
  ASSERT_EQ(Section->getOutputSize(), 17u);
  for (unsigned I = 1; I != 16; ++I)
    EXPECT_EQ(Section->getOutputData()[I], 0) << "byte " << I;
}

TEST_F(JITLinkLinkerTest, ReturnsASymbolThatIsDefinedTwice) {
  const char *const Again = ".data\n.globl first\nfirst: .xword 0\n";
  EXPECT_EQ(
      toString(link({First, Again}, {{".data", A}, {".data.bolt.extra.1", B}})),
      "duplicate symbol: first");
  // The link has not started, and the linker is still fresh.
  EXPECT_EQ(Mappings, 0u);
  EXPECT_THAT_ERROR(
      link({First, Second}, {{".data", A}, {".data.bolt.extra.1", B}}),
      Succeeded());
}

TEST_F(JITLinkLinkerTest, DropsTheNewContentsOfAnInputSection) {
  InputBuffer = assemble("input.o", ".data\nold: .xword 7\n");
  ASSERT_TRUE(InputBuffer);
  auto File =
      object::ObjectFile::createObjectFile(InputBuffer->getMemBufferRef());
  ASSERT_THAT_EXPECTED(File, Succeeded());
  InputFile = std::move(*File);
  // Start again with the section .data of the input.
  auto registerInput = [&]() -> BinarySection * {
    reset(".bolt.org");
    for (const object::SectionRef &Section : InputFile->sections())
      if (cantFail(Section.getName()) == ".data")
        return &BC->registerSection(Section);
    return nullptr;
  };
  const char *const Good =
      ".section .bolt.org.data,\"aw\",@progbits\n.xword 8\n";
  const char *const Bad =
      ".section .bolt.org.data,\"aw\",@progbits\n.xword missing\n";

  BinarySection *Data = registerInput();
  ASSERT_TRUE(Data);
  EXPECT_TRUE(Data->getOutputContents().empty());
  ASSERT_THAT_ERROR(link({Good}, {{".data", A}}), Succeeded());
  ASSERT_EQ(Data->getOutputSize(), 8u);
  EXPECT_EQ(support::endian::read64le(Data->getOutputData()), 8u);

  Data = registerInput();
  ASSERT_TRUE(Data);
  EXPECT_EQ(toString(link({Bad}, {{".data", A}})),
            "unresolved symbol: missing");
  // The section of the input stays; what the link gave it is gone.
  EXPECT_TRUE(Data->hasSectionRef());
  EXPECT_TRUE(Data->getOutputContents().empty());
  EXPECT_EQ(Data->getOutputSize(), 0u);
  EXPECT_EQ(Data->getContents().size(), 8u);
}

TEST_F(JITLinkLinkerTest, LeavesNoPointerIntoAFailedLink) {
  const unsigned Writable = BinarySection::getFlags(
      /*IsReadOnly=*/false, /*IsText=*/false, /*IsAllocatable=*/true);
  const unsigned ReadOnly = BinarySection::getFlags(
      /*IsReadOnly=*/true, /*IsText=*/false, /*IsAllocatable=*/true);
  // The link registers .rodata. A pass registered .data before and holds a
  // pointer to it; the link gives it the flags that the object has. Another
  // pass gave its section .own a buffer, which the link replaces and frees.
  const char *const Object = ".section .rodata,\"a\",@progbits\n.xword 1\n"
                             ".data\n.globl first\nfirst: .xword 2\n"
                             ".section .own,\"aw\",@progbits\n.xword 3\n";
  auto Later = assemble("later.o", ".text\nret\n");
  ASSERT_TRUE(Later);
  for (unsigned Flags : {Writable, ReadOnly}) {
    reset();
    BinarySection *Data =
        &BC->registerOrUpdateSection(".data", ELF::SHT_PROGBITS, Flags);
    BC->registerOrUpdateSection(".own", ELF::SHT_PROGBITS, Writable,
                                new uint8_t[8](), 8, 8);
    EXPECT_EQ(
        toString(link({Object, ".text\nret\n"},
                      {{".data", A}, {".rodata", B}, {".own", B + 0x1000}})),
        "unmapped section .text.bolt.extra.1");
    // No section is deleted: that of the pass is where it was.
    ErrorOr<BinarySection &> Found = BC->getUniqueSectionByName(".data");
    ASSERT_TRUE(Found);
    EXPECT_EQ(&*Found, Data);
    EXPECT_TRUE(BC->getUniqueSectionByName(".rodata"));
    EXPECT_TRUE(BC->getUniqueSectionByName(".own"));
    EXPECT_TRUE(BC->getUniqueSectionByName(".text.bolt.extra.1"));
    expectNothingLinked("first");
    // The sections do not need the linker: it can go before them, and
    // what they have can be read afterwards.
    Linker.reset();
    for (BinarySection &Section : BC->sections()) {
      EXPECT_TRUE(Section.getContents().empty()) << Section.getName().str();
      EXPECT_TRUE(Section.getOutputContents().empty())
          << Section.getName().str();
    }
    // They keep the ID of the link, so the context accepts no other link.
    JITLinkLinker Other(*BC,
                        std::make_unique<ExecutableFileMemoryManager>(*BC));
    Error E = Other.loadObjects(
        {Later->getMemBufferRef()},
        [](BOLTLinker::SectionMapper) { return Error::success(); });
    EXPECT_EQ(toString(std::move(E)), "expected objects and a fresh linker");
  }
}

TEST_F(JITLinkLinkerTest, StaysFreshIfTheLinkDoesNotStart) {
  auto Map = [](BOLTLinker::SectionMapper) { return Error::success(); };
  EXPECT_EQ(toString(Linker->loadObjects({}, Map)),
            "expected objects and a fresh linker");
  auto Text = MemoryBuffer::getMemBuffer("not an object", "text");
  EXPECT_THAT_ERROR(Linker->loadObjects({Text->getMemBufferRef()}, Map),
                    Failed());
  auto Other = otherTargetObject();
  ASSERT_TRUE(Other);
  EXPECT_EQ(toString(Linker->loadObjects({Other->getMemBufferRef()}, Map)),
            "incompatible target for other.o");
  const Layout Addresses = {{".data", A}, {".data.bolt.extra.1", B}};
  EXPECT_EQ(toString(link({First, Second}, Addresses,
                          [](jitlink::LinkGraph &) -> Error {
                            return createStringError("not prepared");
                          })),
            "not prepared");
  EXPECT_EQ(Mappings, 0u);
  EXPECT_THAT_ERROR(link({First, Second}, Addresses), Succeeded());
}

TEST_F(JITLinkLinkerTest, ReturnsALayoutThatCannotBeRepresented) {
  // Two parts of one section that do not fit into the address space of the
  // host together, after a section that has its memory by then. The sum of
  // their sizes wraps to 2: a sum of 0 would be treated as an empty section.
  const std::string Part = "    Type: SHT_NOBITS\n"
                           "    Flags: [ SHF_ALLOC, SHF_WRITE ]\n"
                           "    AddressAlign: 1\n"
                           "    Size: 0x" +
                           utohexstr(SIZE_MAX / 2 + 2) + "\n";
  const std::string Description = "--- !ELF\n"
                                  "FileHeader:\n"
                                  "  Class: ELFCLASS64\n"
                                  "  Data: ELFDATA2LSB\n"
                                  "  Type: ET_REL\n"
                                  "  Machine: EM_AARCH64\n"
                                  "Sections:\n"
                                  "  - Name: .data\n"
                                  "    Type: SHT_PROGBITS\n"
                                  "    Flags: [ SHF_ALLOC, SHF_WRITE ]\n"
                                  "    AddressAlign: 8\n"
                                  "    Content: '0200000000000000'\n"
                                  "  - Name: .bss.huge\n" +
                                  Part + "  - Name: '.bss.huge (1)'\n" + Part +
                                  "Symbols:\n"
                                  "  - Name: first\n"
                                  "    Section: .data\n"
                                  "    Binding: STB_GLOBAL\n";
  auto Huge = objectFromYAML("huge.o", Description);
  ASSERT_TRUE(Huge);
  Error E = Linker->loadObjects({Huge->getMemBufferRef()},
                                [&](BOLTLinker::SectionMapper) {
                                  ++Mappings;
                                  return Error::success();
                                });
  EXPECT_EQ(toString(std::move(E)),
            "unrepresentable section layout: .bss.huge");
  EXPECT_EQ(Mappings, 0u);
  // The section before it got memory, which is released too.
  EXPECT_TRUE(BC->getUniqueSectionByName(".data"));
  expectNothingLinked("first");
}

TEST_F(JITLinkLinkerTest, ReturnsASymbolThatIsNotFound) {
  EXPECT_EQ(toString(link({First}, {{".data", A}})),
            "unresolved symbol: second");
  expectNothingLinked("first");
}

TEST_F(JITLinkLinkerTest, LeavesAbsoluteSymbolsToTheCaller) {
  // The graph of an object has no definition for its absolute symbols.
  const char *const Definition =
      ".globl constant\nconstant = 0x1234\n.data\n.globl first\nfirst: .xword "
      "0\n";
  const char *const Use = ".data\n.globl second\nsecond: .xword constant\n";
  const Layout Addresses = {{".data", A}, {".data.bolt.extra.1", B}};
  EXPECT_EQ(toString(link({Definition, Use}, Addresses)),
            "unresolved symbol: constant");
  expectNothingLinked("second");
  reset();
  auto Define = [](jitlink::LinkGraph &G) -> Error {
    jitlink::Symbol *Constant =
        G.findExternalSymbolByName(G.intern("constant"));
    if (!Constant)
      return createStringError("the graph does not refer to the constant");
    G.makeAbsolute(*Constant, orc::ExecutorAddr(0x1234));
    return Error::success();
  };
  ASSERT_THAT_ERROR(link({Definition, Use}, Addresses, Define), Succeeded());
  EXPECT_EQ(read64(".data.bolt.extra.1", B, B), 0x1234u);
}

TEST_F(JITLinkLinkerTest, KeepsAReferenceWeakIfAllOfThemAre) {
  const char *const Weak = ".data\n.weak maybe\nfirst: .xword maybe\n";
  const char *const Strong = ".data\nsecond: .xword maybe\n";
  const Layout Addresses = {{".data", A}, {".data.bolt.extra.1", B}};
  ASSERT_THAT_ERROR(link({Weak, Weak}, Addresses), Succeeded());
  EXPECT_EQ(read64(".data", A, A), 0u);
  reset();
  EXPECT_EQ(toString(link({Weak, Strong}, Addresses)),
            "unresolved symbol: maybe");
  reset();
  EXPECT_EQ(toString(link({Strong, Weak}, Addresses)),
            "unresolved symbol: maybe");
}

TEST_F(JITLinkLinkerTest, ReturnsAReferenceToASectionThatIsNotLoaded) {
  const char *const Source =
      ".section .unloaded,\"\",@progbits\nlocal: .xword 1\n"
      ".data\nfirst: .xword local\n";
  EXPECT_EQ(toString(link({Source}, {{".data", A}})),
            "allocated section references discarded section .unloaded");
  EXPECT_EQ(Mappings, 0u);
}

TEST_F(JITLinkLinkerTest, ReturnsAFixupThatDoesNotReach) {
  const char *const Code = ".text\n.globl code\ncode: adr x0, second\nret\n";
  const char *const Data = ".data\n.globl second\nsecond: .xword 0\n";
  // An adr instruction reaches one megabyte.
  EXPECT_THAT_ERROR(
      link({Code, Data}, {{".text", A}, {".data.bolt.extra.1", A + (2 << 20)}}),
      FailedWithMessage(testing::HasSubstr("out of range")));
  expectNothingLinked("code");
  reset();
  EXPECT_THAT_ERROR(
      link({Code, Data}, {{".text", A}, {".data.bolt.extra.1", A + 0x1000}}),
      Succeeded());
}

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

TEST_F(JITLinkLinkerTest, ReturnsTheErrorOfTheMapper) {
  auto FirstObject = assemble("first.o", First);
  auto SecondObject = assemble("second.o", Second);
  ASSERT_TRUE(FirstObject && SecondObject);
  Error E = Linker->loadObjects(
      {FirstObject->getMemBufferRef(), SecondObject->getMemBufferRef()},
      [](BOLTLinker::SectionMapper) -> Error {
        return make_error<NoRoomError>();
      });
  // The caller gets its own error back, not a text.
  EXPECT_TRUE(E.isA<NoRoomError>());
  EXPECT_EQ(toString(std::move(E)), "no room for the sections");
  expectNothingLinked("first");
}

TEST_F(JITLinkLinkerTest, DoesNotLinkAfterAFailedLink) {
  // A section with the name of a relocation section is not registered, so
  // this link fails and leaves no section. The linker knows that it failed.
  EXPECT_EQ(
      toString(link({".section .rela.none,\"a\",@progbits\n.xword 1\n"}, {})),
      "unmapped section .rela.none");
  EXPECT_TRUE(BC->sections().empty());
  EXPECT_EQ(toString(link({First, Second},
                          {{".data", A}, {".data.bolt.extra.1", B}})),
            "expected objects and a fresh linker");
  reset();
  EXPECT_EQ(toString(link({First, Second}, {{".data", A}})),
            "unmapped section .data.bolt.extra.1");
  // Not with a layout that the objects could be linked with either.
  EXPECT_EQ(toString(link({First, Second},
                          {{".data", A}, {".data.bolt.extra.1", B}})),
            "expected objects and a fresh linker");
  auto Object = assemble("object.o", ".text\nret\n");
  ASSERT_TRUE(Object);
  Error E = Linker->linkObject(
      Object->getMemBufferRef(),
      [](BOLTLinker::SectionMapper) { return Error::success(); });
  EXPECT_EQ(toString(std::move(E)), "expected a fresh linker");
}

#if GTEST_HAS_DEATH_TEST
using JITLinkLinkerDeathTest = JITLinkLinkerTest;

TEST_F(JITLinkLinkerDeathTest, PrintsTheFailureOfOneObjectAndExits) {
  // An adr instruction reaches one megabyte.
  auto Object = assemble(
      "object.o", ".text\ncode: adr x0, value\nret\n.data\nvalue: .xword 0\n");
  ASSERT_TRUE(Object);
  auto Map = [&](BOLTLinker::SectionMapper Assign) {
    for (BinarySection &Section : BC->sections())
      if (Section.hasValidSectionID())
        Assign(Section, Section.getName() == ".text" ? A : A + (2 << 20));
  };
  EXPECT_EXIT(Linker->loadObject(Object->getMemBufferRef(), Map),
              testing::ExitedWithCode(1),
              "BOLT-ERROR: JITLink failed: .* out of range");
}

#ifndef NDEBUG
TEST_F(JITLinkLinkerDeathTest, AssertsOnOneObjectAfterAFailedLink) {
  EXPECT_EQ(toString(link({First, Second}, {{".data", A}})),
            "unmapped section .data.bolt.extra.1");
  auto Object = assemble("object.o", ".text\nret\n");
  ASSERT_TRUE(Object);
  // loadObject() has no error to return.
  EXPECT_DEATH(Linker->loadObject(Object->getMemBufferRef(),
                                  [](BOLTLinker::SectionMapper) {}),
               "a linker cannot be used after a failed link");
}
#endif
#endif

} // namespace
