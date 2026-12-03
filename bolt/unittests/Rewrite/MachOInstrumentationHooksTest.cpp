//===- bolt/unittests/Rewrite/MachOInstrumentationHooksTest.cpp -----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Tests of what the weak bind information and the rebase information of an
// image mean for the import that the startup stub registers the exit routine of
// the runtime with.
//
//===----------------------------------------------------------------------===//

#include "../../lib/Rewrite/MachOInstrumentationHooks.h"
#include "MachOTestUtils.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/BinaryFormat/MachO.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/LEB128.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Testing/Support/Error.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace llvm::bolt;
using namespace llvm::bolt::machotest;
using namespace llvm::bolt::macho_hooks;
using ::testing::Contains;
using ::testing::HasSubstr;
using ::testing::IsEmpty;

namespace {

/// A builder that encodes weak bind information the way linkers do: the address
/// of a bind is only given if it is not the address after the previous bind.
class WeakBinds {
  std::string Opcodes;
  bool HasType = false;

  void setSymbol(StringRef Name, uint8_t Flags) {
    Opcodes.push_back(MachO::BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM | Flags);
    Opcodes += Name;
    Opcodes.push_back('\0');
    if (!HasType && !Flags)
      Opcodes.push_back(MachO::BIND_OPCODE_SET_TYPE_IMM |
                        MachO::BIND_TYPE_POINTER);
    HasType |= !Flags;
  }

public:
  /// The image has a definition of \p Name that is not weak. This binds
  /// nothing.
  WeakBinds &strong(StringRef Name) {
    setSymbol(Name, MachO::BIND_SYMBOL_FLAGS_NON_WEAK_DEFINITION);
    return *this;
  }

  /// Bind \p Name at \p Offset of the segment with the index \p Segment, and
  /// continue \p SkippedPointers pointers after the address that follows.
  WeakBinds &bindAt(StringRef Name, unsigned Segment, uint64_t Offset,
                    unsigned SkippedPointers = 0) {
    setSymbol(Name, 0);
    Opcodes.push_back(MachO::BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | Segment);
    raw_string_ostream OS(Opcodes);
    encodeULEB128(Offset, OS);
    Opcodes.push_back(SkippedPointers
                          ? MachO::BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED |
                                SkippedPointers
                          : MachO::BIND_OPCODE_DO_BIND);
    return *this;
  }

  /// Bind \p Name at the address after the previous bind.
  WeakBinds &bindNext(StringRef Name) {
    setSymbol(Name, 0);
    Opcodes.push_back(MachO::BIND_OPCODE_DO_BIND);
    return *this;
  }

  /// Move the address of the next bind by \p Delta.
  WeakBinds &skip(uint64_t Delta) {
    Opcodes.push_back(MachO::BIND_OPCODE_ADD_ADDR_ULEB);
    raw_string_ostream OS(Opcodes);
    encodeULEB128(Delta, OS);
    return *this;
  }

  StringRef opcodes() const { return Opcodes; }
};

/// Rebase information for the pointer at \p Offset of the segment with the
/// index \p Segment.
std::string rebase(unsigned Segment, uint64_t Offset) {
  std::string Opcodes;
  Opcodes.push_back(MachO::REBASE_OPCODE_SET_TYPE_IMM |
                    MachO::REBASE_TYPE_POINTER);
  Opcodes.push_back(MachO::REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | Segment);
  raw_string_ostream OS(Opcodes);
  encodeULEB128(Offset, OS);
  Opcodes.push_back(MachO::REBASE_OPCODE_DO_REBASE_IMM_TIMES | 1);
  return Opcodes;
}

/// An executable that Apple's ld made without chained fixups, with an
/// import that the exit routine can be registered with: the image of
/// apple-ld-arm64-exe-dyld-info.yaml after its import of printf got the name
/// atexit. Like every stub of the image, the stub of the import uses a pointer
/// that dyld binds lazily.
class MachOExitHook : public ::testing::Test {
protected:
  /// The bytes of the image, and of the image of the linker.
  std::string Bytes;
  std::string Linked;
  /// The locations of the weak bind information and of the rebase information
  /// in Bytes.
  LinkEditPiece WeakBindPiece{};
  LinkEditPiece RebasePiece{};
  /// Address of the stub of atexit, and where the stub is in Bytes.
  uint64_t Stub = 0;
  uint64_t StubFileOffset = 0;
  /// The same for the header of the stub helper.
  uint64_t Helper = 0;
  uint64_t HelperFileOffset = 0;
  /// Addresses of the pointer that the stub uses and of the pointer to
  /// dyld_stub_binder.
  uint64_t Pointer = 0;
  uint64_t Binder = 0;
  /// Index of the segment of the pointer that the stub uses, and the offset
  /// of the pointer in that segment.
  unsigned PointerSegment = 0;
  uint64_t PointerOffset = 0;
  /// The offset of that pointer in Bytes.
  uint64_t PointerFileOffset = 0;
  /// Index of the segment of __got, and the offset of its last pointer in
  /// that segment.
  unsigned GotSegment = 0;
  uint64_t LastGotOffset = 0;
  /// The same for the pointer to dyld_stub_binder, which the stub helper of
  /// every lazy pointer loads.
  uint64_t BinderOffset = 0;

  void SetUp() override {
    std::unique_ptr<TestImage> Image =
        loadFixture("apple-ld-arm64-exe-dyld-info.yaml");
    ASSERT_TRUE(Image);
    Bytes = Image->data().str();
    Linked = Bytes;

    // The name is in the symbol table and in the lazy bind information.
    unsigned NumNames = 0;
    for (size_t Pos = Bytes.find(StringRef("_printf\0", 8));
         Pos != std::string::npos;
         Pos = Bytes.find(StringRef("_printf\0", 8), Pos)) {
      Bytes.replace(Pos, 7, "_atexit");
      ++NumNames;
    }
    ASSERT_EQ(NumNames, 2u);

    for (const LinkEditPiece &Piece : getLinkEditPieces(*Image))
      if (Piece.Kind == PieceKind::WeakBind)
        WeakBindPiece = Piece;
      else if (Piece.Kind == PieceKind::Rebase)
        RebasePiece = Piece;
    ASSERT_GE(WeakBindPiece.Size, 16u);
    // The linker rebases the lazy pointers with four bytes of opcodes; a
    // test adds a rebase after them.
    ASSERT_EQ(RebasePiece.Size, 8u);

    auto Renamed = TestImage::create(Bytes);
    ASSERT_THAT_EXPECTED(Renamed, Succeeded());
    Image = std::move(*Renamed);
    auto Symbols = readSymbols(*Image);
    ASSERT_THAT_EXPECTED(Symbols, Succeeded());
    auto Indirect = readIndirectSymbols(*Image);
    ASSERT_THAT_EXPECTED(Indirect, Succeeded());
    // Address of the entry of a symbol in a section of stubs or of pointers.
    auto entryOf = [&](const MachO::section_64 &Section, uint64_t EntrySize,
                       StringRef Name = "_atexit") {
      for (uint64_t I = 0; I < Section.size / EntrySize; ++I)
        if ((*Symbols)[(*Indirect)[Section.reserved1 + I]].Name == Name)
          return Section.addr + I * EntrySize;
      return uint64_t(0);
    };
    auto segmentIndex = [&](StringRef Name) {
      return unsigned(Image->findSegment(Name) - Image->segments().data());
    };

    const MachO::section_64 *Stubs = Image->findSection("__TEXT", "__stubs");
    ASSERT_TRUE(Stubs);
    Stub = entryOf(*Stubs, Stubs->reserved2);
    ASSERT_NE(Stub, 0u);
    StubFileOffset = Stubs->offset + (Stub - Stubs->addr);
    const MachO::section_64 *StubHelper =
        Image->findSection("__TEXT", "__stub_helper");
    ASSERT_TRUE(StubHelper);
    Helper = StubHelper->addr;
    HelperFileOffset = StubHelper->offset;

    const MachO::section_64 *Pointers =
        Image->findSection("__DATA", "__la_symbol_ptr");
    ASSERT_TRUE(Pointers);
    Pointer = entryOf(*Pointers, 8);
    ASSERT_NE(Pointer, 0u);
    PointerSegment = segmentIndex("__DATA");
    PointerOffset = Pointer - Image->findSegment("__DATA")->Cmd.vmaddr;
    PointerFileOffset =
        Image->findSegment("__DATA")->Cmd.fileoff + PointerOffset;
    // The tests bind the three pointers before the pointer.
    ASSERT_GE(Pointer - Pointers->addr, 24u);

    const MachO::section_64 *Got = Image->findSection("__DATA_CONST", "__got");
    ASSERT_TRUE(Got);
    ASSERT_GE(Got->size, 32u);
    GotSegment = segmentIndex("__DATA_CONST");
    LastGotOffset = Got->addr + Got->size - 8 -
                    Image->findSegment("__DATA_CONST")->Cmd.vmaddr;
    Binder = entryOf(*Got, 8, "dyld_stub_binder");
    ASSERT_NE(Binder, 0u);
    BinderOffset = Binder - Image->findSegment("__DATA_CONST")->Cmd.vmaddr;
  }

  static constexpr uint32_t Nop = 0xd503201f;
  static constexpr uint32_t LdrX16 = 0x58000010;

  static uint32_t word(const std::string &Image, uint64_t Offset) {
    return support::endian::read32le(Image.data() + Offset);
  }

  static void setWord(std::string &Image, uint64_t Offset, uint32_t Word) {
    support::endian::write32le(&Image[Offset], Word);
  }

  /// Replace "adrp x16, Target@PAGE; ldr x16, [x16, Target@PAGEOFF]" at \p
  /// Offset of \p Image, the code at \p Address, with what Apple's classic
  /// linker (ld64) makes of it if the target is within 1 MiB: "nop; ldr x16,
  /// Target". \p Ldr is the load without its offset.
  static void relaxLoad(std::string &Image, uint64_t Offset, uint64_t Address,
                        uint64_t Target, uint32_t Ldr = LdrX16) {
    ASSERT_EQ(word(Image, Offset) & 0x9f00001f, 0x90000010u);
    ASSERT_EQ(word(Image, Offset + 4) & 0xffc003ff, 0xf9400210u);
    setWord(Image, Offset, Nop);
    setWord(Image, Offset + 4,
            Ldr | uint32_t((Target - (Address + 4)) >> 2 & 0x7ffff) << 5);
  }

  /// The same for "adrp x17, cache@PAGE; add x17, x17, cache@PAGEOFF" at the
  /// start of the stub helper: "adr x17, cache; nop".
  void relaxCache(std::string &Image) const {
    const uint32_t Adrp = word(Image, HelperFileOffset);
    const uint32_t Add = word(Image, HelperFileOffset + 4);
    ASSERT_EQ(Adrp & 0x9f00001f, 0x90000011u);
    ASSERT_EQ(Add & 0xffc003ff, 0x91000231u);
    const uint64_t Cache =
        (Helper & ~0xfffULL) +
        SignExtend64<21>((Adrp >> 5 & 0x7ffff) << 2 | (Adrp >> 29 & 3)) * 4096 +
        (Add >> 10 & 0xfff);
    const uint32_t Delta = Cache - Helper;
    setWord(Image, HelperFileOffset,
            0x10000011 | (Delta & 3) << 29 | (Delta >> 2 & 0x7ffff) << 5);
    setWord(Image, HelperFileOffset + 4, Nop);
  }

  /// Give the import of atexit the name exit: the symbol and the lazy bind
  /// record, whose shorter name leaves all later records at their offsets.
  static void renameToExit(std::string &Image) {
    size_t Pos = Image.find(StringRef("_atexit\0\x90", 9));
    ASSERT_NE(Pos, std::string::npos);
    Image.replace(Pos, 9, "_exit\0\x90\0\0", 9);
    Pos = Image.find(StringRef("_atexit\0", 8));
    ASSERT_NE(Pos, std::string::npos);
    Image.replace(Pos, 7, "_exit\0\0", 7);
  }

  /// Plan the exit hook of \p Image with the rebase \p Extra after the
  /// rebases of the linker.
  ExitHookPlan planRebased(std::string Image, StringRef Extra) {
    EXPECT_LE(Extra.size(), 4u);
    Image.replace(RebasePiece.Offset + 4, Extra.size(), Extra.data(),
                  Extra.size());
    return plan(Image, Bytes.substr(WeakBindPiece.Offset, WeakBindPiece.Size));
  }

  /// Plan the exit hook of the image with the weak bind information \p Weak.
  ExitHookPlan plan(const WeakBinds &Weak) {
    return plan(Bytes, Weak.opcodes());
  }

  ExitHookPlan plan(std::string Image, StringRef WeakOpcodes) {
    // The rest of the space of the information is BIND_OPCODE_DONE.
    EXPECT_LE(WeakOpcodes.size(), WeakBindPiece.Size);
    Image.replace(WeakBindPiece.Offset, WeakBindPiece.Size, WeakBindPiece.Size,
                  '\0');
    Image.replace(WeakBindPiece.Offset, WeakOpcodes.size(), WeakOpcodes.data(),
                  WeakOpcodes.size());
    auto Changed = TestImage::create(Image);
    EXPECT_THAT_EXPECTED(Changed, Succeeded());
    if (!Changed)
      return ExitHookPlan();
    return planExitHook((*Changed)->object());
  }

  /// The exit routine is registered with atexit through the stub.
  void expectRegistration(const ExitHookPlan &Plan) {
    EXPECT_EQ(Plan.Mode, ExitHookMode::Registration);
    EXPECT_EQ(Plan.Import.Function, ExitFunction::AtExit);
    EXPECT_EQ(Plan.Import.Access, ImportAccess::Stub);
    EXPECT_EQ(Plan.Import.Address, Stub);
    EXPECT_EQ(Plan.Import.Symbol, "_atexit");
    EXPECT_EQ(Plan.Import.Library, "/usr/lib/libSystem.B.dylib");
    EXPECT_THAT(Plan.Import.Notes, IsEmpty());
    EXPECT_THAT(Plan.ExitStubs, IsEmpty());
  }

  /// The image has nothing else that makes the exit routine run.
  void expectNoImport(const ExitHookPlan &Plan, StringRef Reason) {
    EXPECT_EQ(Plan.Mode, ExitHookMode::ReturnFromMain);
    EXPECT_FALSE(Plan.Import.isUsable());
    EXPECT_THAT(Plan.Import.Notes, Contains(HasSubstr(Reason.str())));
    EXPECT_THAT(Plan.ExitStubs, IsEmpty());
  }
};

constexpr const char *NotBoundOnly = "dyld does not bind the pointer at";

// What Apple's ld wrote: one weak bind, of a pointer of __got.
TEST_F(MachOExitHook, WeakBindOfTheLinker) {
  expectRegistration(
      plan(Bytes, Bytes.substr(WeakBindPiece.Offset, WeakBindPiece.Size)));
}

TEST_F(MachOExitHook, NoWeakBinds) { expectRegistration(plan(WeakBinds())); }

// An entry that says that the image has a definition of a symbol that is not
// weak has no address and does not move the address of the next bind. Apple's
// ld sorts the entries by name, which puts such entries between binds. Here
// the next bind is the pointer before the pointer of the stub.
TEST_F(MachOExitHook, StrongDefinitionBetweenWeakBinds) {
  expectRegistration(plan(WeakBinds()
                              .bindAt("a", PointerSegment, PointerOffset - 16)
                              .strong("b")
                              .bindNext("c")));
}

// The same when the previous bind ends before the pointer of the stub.
TEST_F(MachOExitHook, StrongDefinitionAfterWeakBind) {
  expectRegistration(plan(
      WeakBinds().bindAt("a", PointerSegment, PointerOffset - 8).strong("b")));
}

// The last pointer of a section follows such an entry: an address that is
// one increment too far is in no section. The previous bind skips a pointer.
TEST_F(MachOExitHook, StrongDefinitionBeforeLastPointerOfSection) {
  expectRegistration(plan(WeakBinds()
                              .bindAt("a", GotSegment, LastGotOffset - 16,
                                      /*SkippedPointers=*/1)
                              .strong("b")
                              .bindNext("c")));
}

// ld64.lld puts these entries before all binds.
TEST_F(MachOExitHook, StrongDefinitionsFirst) {
  expectRegistration(plan(WeakBinds().strong("b").strong("c").bindAt(
      "a", PointerSegment, PointerOffset - 8)));
}

// A weak bind replaces a pointer with a definition of any image.
TEST_F(MachOExitHook, WeakBindOfThePointer) {
  expectNoImport(plan(WeakBinds().bindAt("a", PointerSegment, PointerOffset)),
                 NotBoundOnly);
}

TEST_F(MachOExitHook, WeakBindOfThePointerAfterStrongDefinition) {
  expectNoImport(plan(WeakBinds()
                          .bindAt("a", PointerSegment, PointerOffset - 8)
                          .strong("b")
                          .bindNext("c")),
                 NotBoundOnly);
}

// The address of the bind is given relative to the bind before the entry
// that binds nothing.
TEST_F(MachOExitHook, WeakBindOfThePointerAfterStrongDefinitionAndGap) {
  expectNoImport(plan(WeakBinds()
                          .bindAt("a", PointerSegment, PointerOffset - 24)
                          .strong("b")
                          .skip(16)
                          .bindNext("c")),
                 NotBoundOnly);
}

TEST_F(MachOExitHook, InvalidWeakBinds) {
  // A bind without an address.
  expectNoImport(plan(WeakBinds().bindNext("a")),
                 "cannot read the weak bind information");
  // An opcode that only the bind information of other images has.
  expectNoImport(plan(Bytes, "\xd0"), "cannot read the weak bind information");
}

// The other bind information is read as before: here the lazy bind of the
// pointer of the stub names the other library of the image.
TEST_F(MachOExitHook, LazyBindToAnotherLibrary) {
  std::string Record;
  Record.push_back(MachO::BIND_OPCODE_SET_DYLIB_ORDINAL_IMM | 2);
  Record.push_back(MachO::BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM);
  Record += "_atexit";
  const size_t Pos = Bytes.find(Record);
  ASSERT_NE(Pos, std::string::npos);
  std::string Image = Bytes;
  Image[Pos] = MachO::BIND_OPCODE_SET_DYLIB_ORDINAL_IMM | 1;
  expectNoImport(
      plan(Image, Bytes.substr(WeakBindPiece.Offset, WeakBindPiece.Size)),
      NotBoundOnly);
}

// The linker rebases the lazy pointer of the stub once: it has the address of
// its entry of the stub helper until dyld binds it. Rebases of the pointers
// next to it do not change that.
TEST_F(MachOExitHook, RebaseOfNeighbors) {
  expectRegistration(planRebased(Bytes, ""));
  expectRegistration(
      planRebased(Bytes, rebase(PointerSegment, PointerOffset + 8)));
  expectRegistration(planRebased(Bytes, rebase(GotSegment, BinderOffset - 8)));
}

// dyld would add the slide of the image to the pointer twice, or to a part of
// it.
TEST_F(MachOExitHook, SecondRebaseOfLazyPointer) {
  for (uint64_t Offset : {PointerOffset, PointerOffset + 4, PointerOffset - 4})
    expectNoImport(planRebased(Bytes, rebase(PointerSegment, Offset)),
                   "to that symbol of /usr/lib/libSystem.B.dylib only, it "
                   "also rebases it");
}

// The pointer is rebased once, but what the file has there is the entry of
// the stub helper of the pointer before it.
TEST_F(MachOExitHook, RebaseOfLazyPointerToAnotherEntry) {
  std::string Image = Bytes;
  Image.replace(PointerFileOffset, 8, Bytes, PointerFileOffset - 8, 8);
  expectNoImport(planRebased(Image, ""),
                 "points to a stub helper that binds something else");
}

// The stub helper loads the pointer to dyld_stub_binder, which dyld binds
// when it loads the image.
TEST_F(MachOExitHook, RebaseOfPointerToBinder) {
  const char *Reason = "dyld_stub_binder that dyld rebases";
  for (uint64_t Offset : {BinderOffset, BinderOffset - 4})
    expectNoImport(planRebased(Bytes, rebase(GotSegment, Offset)), Reason);
  // The helper still uses the competing binder slot when its own pointer
  // has no rebase record.
  std::string Image = Bytes;
  Image.replace(RebasePiece.Offset, RebasePiece.Size, RebasePiece.Size, '\0');
  auto Binder = rebase(GotSegment, BinderOffset);
  Image.replace(RebasePiece.Offset, Binder.size(), Binder);
  expectNoImport(planRebased(Image, ""), Reason);
}

TEST_F(MachOExitHook, SecondRebasePreventsExitStubWrapping) {
  std::string Image = Bytes;
  renameToExit(Image);

  const auto Good = planRebased(Image, "");
  ASSERT_EQ(Good.Mode, ExitHookMode::ExitWrappers);
  ASSERT_EQ(Good.ExitStubs.size(), 1u);
  EXPECT_EQ(Good.ExitStubs.front().Address, Stub);
  EXPECT_TRUE(Good.ExitStubs.front().IsLazy);
  const auto Bad = planRebased(Image, rebase(PointerSegment, PointerOffset));
  EXPECT_EQ(Bad.Mode, ExitHookMode::ReturnFromMain);
  EXPECT_THAT(Bad.ExitStubs, IsEmpty());
  EXPECT_THAT(Bad.Notes, Contains(HasSubstr("also rebases it")));
}

TEST_F(MachOExitHook, InvalidRebases) {
  // A rebase of four bytes.
  std::string Image = Bytes;
  Image[RebasePiece.Offset] =
      MachO::REBASE_OPCODE_SET_TYPE_IMM | MachO::REBASE_TYPE_TEXT_ABSOLUTE32;
  expectNoImport(planRebased(Image, ""), "cannot read the rebase information");
}

// A pointer that dyld binds when it loads the image: the pointer to
// dyld_stub_binder, here with the name of a function that the exit routine
// can be registered with. It is the last bind of the linker, which makes room
// for the shorter name. A rebase of the pointer or of a part of it is not one
// that linkers emit.
TEST_F(MachOExitHook, RebaseOfNonLazyPointer) {
  std::string Image = Linked;
  // The name in the symbol table, and the name and BIND_OPCODE_DO_BIND.
  const StringRef Names[][2] = {{StringRef("\0dyld_stub_binder\0", 18),
                                 StringRef("\0___cxa_atexit\0\0\0\0", 18)},
                                {StringRef("dyld_stub_binder\0\x90", 18),
                                 StringRef("___cxa_atexit\0\x90\0\0\0", 18)}};
  for (const auto &[Old, New] : Names) {
    const size_t Pos = Image.find(Old);
    ASSERT_NE(Pos, std::string::npos);
    Image.replace(Pos, Old.size(), New.data(), New.size());
  }

  const ExitHookPlan Plan = planRebased(Image, "");
  EXPECT_EQ(Plan.Mode, ExitHookMode::Registration);
  EXPECT_EQ(Plan.Import.Function, ExitFunction::CxaAtExit);
  EXPECT_EQ(Plan.Import.Access, ImportAccess::NonLazyPointer);
  EXPECT_EQ(Plan.Import.Section, "__DATA_CONST,__got");
  EXPECT_THAT(Plan.Import.Notes, IsEmpty());
  for (uint64_t Offset : {BinderOffset, BinderOffset + 4, BinderOffset - 4})
    expectNoImport(planRebased(Image, rebase(GotSegment, Offset)),
                   "it also rebases it");
}

// The stub that Apple's classic linker (ld64) emits if the pointer is within 1
// MiB of it: "nop; ldr x16, pointer; br x16".
TEST_F(MachOExitHook, LiteralLoadStub) {
  std::string Image = Bytes;
  relaxLoad(Image, StubFileOffset, Stub, Pointer);
  expectRegistration(planRebased(Image, ""));

  // Code that looks alike and does not load the pointer of the stub into
  // x16: a load of 32 bits, with a sign, into x17, relative to the stub and
  // not to the load, of the preceding pointer, and without the nop.
  const char *NoStub = "does not have the code of a stub that loads";
  struct {
    uint32_t Ldr;
    uint64_t Address;
    uint64_t Target;
    const char *Reason;
  } const NearMisses[] = {
      {0x18000010, Stub, Pointer, NoStub},
      {0x98000010, Stub, Pointer, NoStub},
      {0x58000011, Stub, Pointer, NoStub},
      {LdrX16, Stub - 4, Pointer, NoStub},
      {LdrX16, Stub, Pointer - 8, "loads the pointer of another symbol"},
  };
  for (const auto &Miss : NearMisses) {
    Image = Bytes;
    relaxLoad(Image, StubFileOffset, Miss.Address, Miss.Target, Miss.Ldr);
    expectNoImport(planRebased(Image, ""), Miss.Reason);
  }
  setWord(Image, StubFileOffset, word(Bytes, StubFileOffset));
  expectNoImport(planRebased(Image, ""), NoStub);
}

// The headers of the stub helper of Apple's classic linker (ld64): the pointer
// to dyld_stub_binder is within 1 MiB (ripgrep 12.1.1 of nixpkgs), and the
// cache of dyld is too (a C program, llvm-bcanalyzer 11.1.0).
TEST_F(MachOExitHook, LiteralLoadStubHelper) {
  std::string Image = Bytes;
  relaxLoad(Image, HelperFileOffset + 12, Helper + 12, Binder);
  expectRegistration(planRebased(Image, ""));
  relaxCache(Image);
  expectRegistration(planRebased(Image, ""));

  // With an exit stub of the same shape instead of a registration.
  std::string Exit = Image;
  renameToExit(Exit);
  relaxLoad(Exit, StubFileOffset, Stub, Pointer);
  const ExitHookPlan Plan = planRebased(Exit, "");
  EXPECT_EQ(Plan.Mode, ExitHookMode::ExitWrappers);
  ASSERT_EQ(Plan.ExitStubs.size(), 1u);
  EXPECT_EQ(Plan.ExitStubs.front().Address, Stub);
  EXPECT_EQ(Plan.ExitStubs.front().Pointer, Pointer);
  EXPECT_TRUE(Plan.ExitStubs.front().IsLazy);

  const char *NoHeader = "without the code that calls dyld_stub_binder";
  // x16 instead of x17, and something else than the nop.
  std::string Miss = Image;
  setWord(Miss, HelperFileOffset, word(Miss, HelperFileOffset) ^ 1);
  expectNoImport(planRebased(Miss, ""), NoHeader);
  Miss = Image;
  setWord(Miss, HelperFileOffset + 4, word(Bytes, HelperFileOffset + 4));
  expectNoImport(planRebased(Miss, ""), NoHeader);
  // No linker is known to shorten the code for the cache only.
  Miss = Bytes;
  relaxCache(Miss);
  expectNoImport(planRebased(Miss, ""), NoHeader);
  // A load of 32 bits, and loads of the pointer after the one to
  // dyld_stub_binder and of its second half.
  Miss = Bytes;
  relaxLoad(Miss, HelperFileOffset + 12, Helper + 12, Binder, 0x18000010);
  expectNoImport(planRebased(Miss, ""), NoHeader);
  for (uint64_t Target : {Binder + 8, Binder + 4}) {
    Miss = Bytes;
    relaxLoad(Miss, HelperFileOffset + 12, Helper + 12, Target);
    expectNoImport(planRebased(Miss, ""),
                   "does not call the system library's dyld_stub_binder");
  }
}

} // namespace
