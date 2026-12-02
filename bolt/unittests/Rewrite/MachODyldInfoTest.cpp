//===- bolt/unittests/Rewrite/MachODyldInfoTest.cpp -----------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Tests of what MachODyldInfo reads of an image. The lookup of a name in the
// exported symbols has to find what dyld finds for a pointer that is bound by
// name: BOLT skips the function that such a pointer points into. The reader of
// the bind and rebase opcodes has to read what linkers write, even where the
// reader of libObject does not, and to report what it cannot read. The stubs
// are what calls to the functions of other images go through, and the names
// that pointers are bound to identify the personality routine of a function.
//
//===----------------------------------------------------------------------===//

#include "bolt/Rewrite/MachODyldInfo.h"
#include "MachOTestUtils.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/BinaryFormat/MachO.h"
#include "llvm/Object/MachO.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/LEB128.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Testing/Support/Error.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include <cassert>
#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace llvm;
using namespace llvm::bolt;
using namespace llvm::bolt::machotest;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Pair;

namespace {

//===----------------------------------------------------------------------===//
// Exported symbols
//===----------------------------------------------------------------------===//

/// A trie whose nodes are 16 bytes apart: the node \p N is at offset 16 * N.
std::vector<uint8_t>
makeTrie(std::initializer_list<std::vector<uint8_t>> Nodes) {
  std::vector<uint8_t> Trie;
  for (const std::vector<uint8_t> &Node : Nodes) {
    assert(Node.size() <= 16 && "node does not fit");
    Trie.insert(Trie.end(), Node.begin(), Node.end());
    Trie.resize(alignTo(Trie.size(), 16));
  }
  return Trie;
}

std::optional<uint64_t> offsetOf(const std::vector<uint8_t> &Trie,
                                 StringRef Name) {
  if (const auto Symbol = MachODyldInfo::lookupExport(Trie, Name))
    return Symbol->Offset;
  return std::nullopt;
}

TEST(MachOExports, Names) {
  const std::vector<uint8_t> Trie = makeTrie({
      {0x00, 0x02, '_', 'f', 'o', 'o', 0x00, 0x10, '_', 'b', 'a', 'r', 0x00,
       0x20},
      {0x03, 0x00, 0xb4, 0x24, 0x00},
      {0x02, 0x00, 0x40, 0x01, 'x', 0x00, 0x30},
      {0x02, 0x00, 0x48, 0x00},
  });
  EXPECT_EQ(offsetOf(Trie, "_foo"), 0x1234u);
  EXPECT_EQ(offsetOf(Trie, "_bar"), 0x40u);
  // A node with a symbol on the path to a longer name.
  EXPECT_EQ(offsetOf(Trie, "_barx"), 0x48u);
  EXPECT_EQ(offsetOf(Trie, "_fo"), std::nullopt);
  EXPECT_EQ(offsetOf(Trie, "_foox"), std::nullopt);
  EXPECT_EQ(offsetOf(Trie, "_barxx"), std::nullopt);
  EXPECT_EQ(offsetOf(Trie, "_baz"), std::nullopt);
  EXPECT_EQ(offsetOf(Trie, ""), std::nullopt);
  EXPECT_EQ(offsetOf({}, "_foo"), std::nullopt);
}

TEST(MachOExports, EdgeWithoutLabel) {
  // The symbol of a name can be after an edge without a label.
  const std::vector<uint8_t> Last = makeTrie({
      {0x00, 0x01, '_', 'c', 0x00, 0x10},
      {0x00, 0x02, 'x', 0x00, 0x30, 0x00, 0x20},
      {0x02, 0x00, 0x50, 0x00},
      {0x02, 0x00, 0x60, 0x00},
  });
  EXPECT_EQ(offsetOf(Last, "_c"), 0x50u);
  EXPECT_EQ(offsetOf(Last, "_cx"), 0x60u);

  // The first edge that fits is taken, and an edge without a label fits
  // every name.
  const std::vector<uint8_t> First = makeTrie({
      {0x00, 0x01, '_', 'c', 0x00, 0x10},
      {0x00, 0x02, 0x00, 0x20, 'x', 0x00, 0x30},
      {0x02, 0x00, 0x50, 0x00},
      {0x02, 0x00, 0x60, 0x00},
  });
  EXPECT_EQ(offsetOf(First, "_c"), 0x50u);
  EXPECT_EQ(offsetOf(First, "_cx"), std::nullopt);
}

TEST(MachOExports, Kinds) {
  const std::vector<uint8_t> Trie = makeTrie({
      {0x00, 0x04, 'a', 0x00, 0x10, 'r', 0x00, 0x20, 'x', 0x00, 0x30, 't', 0x00,
       0x40},
      {0x02, MachO::EXPORT_SYMBOL_FLAGS_KIND_ABSOLUTE, 0x44, 0x00},
      {0x03, MachO::EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER, 0x48, 0x4c, 0x00},
      {0x04, MachO::EXPORT_SYMBOL_FLAGS_REEXPORT, 0x01, 'y', 0x00, 0x00},
      {0x02, MachO::EXPORT_SYMBOL_FLAGS_KIND_THREAD_LOCAL, 0x70, 0x00},
  });
  auto Absolute = MachODyldInfo::lookupExport(Trie, "a");
  ASSERT_TRUE(Absolute);
  EXPECT_EQ(Absolute->Flags,
            uint64_t(MachO::EXPORT_SYMBOL_FLAGS_KIND_ABSOLUTE));
  EXPECT_EQ(Absolute->Offset, 0x44u);

  // The offset of the stub; dyld calls the resolver for the address.
  auto Resolver = MachODyldInfo::lookupExport(Trie, "r");
  ASSERT_TRUE(Resolver);
  EXPECT_TRUE(Resolver->Flags & MachO::EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER);
  EXPECT_EQ(Resolver->Offset, 0x48u);

  // A symbol of another image.
  EXPECT_FALSE(MachODyldInfo::lookupExport(Trie, "x"));

  auto ThreadLocal = MachODyldInfo::lookupExport(Trie, "t");
  ASSERT_TRUE(ThreadLocal);
  EXPECT_EQ(ThreadLocal->Offset, 0x70u);
}

TEST(MachOExports, Damaged) {
  // Two nodes that lead to each other.
  EXPECT_EQ(offsetOf(makeTrie({
                         {0x00, 0x01, '_', 'c', 0x00, 0x10},
                         {0x00, 0x01, 0x00, 0x20},
                         {0x00, 0x01, 0x00, 0x10},
                     }),
                     "_c"),
            std::nullopt);
  // An edge to the first node.
  EXPECT_EQ(offsetOf(makeTrie({{0x00, 0x01, 'a', 0x00, 0x00}}), "a"),
            std::nullopt);
  // An edge that leaves the trie.
  EXPECT_EQ(offsetOf(makeTrie({{0x00, 0x01, 'a', 0x00, 0x7f}}), "a"),
            std::nullopt);
  // A symbol that does not fit.
  EXPECT_EQ(offsetOf(makeTrie({{0x7f}}), ""), std::nullopt);
  // A label and a node that end with the trie.
  EXPECT_EQ(offsetOf({0x00, 0x01, 'a'}, "a"), std::nullopt);
  EXPECT_EQ(offsetOf({0x00}, "a"), std::nullopt);
  EXPECT_EQ(offsetOf({0x00, 0x01, 'b', 0x00, 0x80}, "a"), std::nullopt);

  // The offset of a node that is not on the path is not read, as dyld
  // does it.
  std::vector<uint8_t> Unused = {0x00, 0x02, 'b', 0x00};
  Unused.insert(Unused.end(), 11, 0xff);
  Unused.insert(Unused.end(), {0x7f, 'a', 0x00, 0x20});
  Unused.resize(0x20);
  Unused.insert(Unused.end(), {0x02, 0x00, 0x40, 0x00});
  EXPECT_EQ(offsetOf(Unused, "a"), 0x40u);
}

//===----------------------------------------------------------------------===//
// Bind and rebase opcodes
//===----------------------------------------------------------------------===//

/// Segment, offset, name and addend of a pointer that is bound.
using Bind = std::tuple<unsigned, uint64_t, std::string, int64_t>;

/// Segment and offset of a pointer that is rebased.
using Rebase = std::pair<unsigned, uint64_t>;

std::vector<uint8_t> join(std::vector<uint8_t> Opcodes,
                          std::initializer_list<uint8_t> More) {
  Opcodes.insert(Opcodes.end(), More);
  return Opcodes;
}

using FixupStream = MachODyldInfo::FixupStream;

/// The sizes in the file of the segments of an image for opcodes that a test
/// writes out: 0x100 bytes of __TEXT, 0x40 bytes of __DATA, which are eight
/// pointers, and __LINKEDIT.
const uint64_t SmallImage[] = {0x100, 0x40, 0x20};

/// The same for opcodes with pointers in three segments after __TEXT and
/// with more of them: each segment has 0x100 bytes.
const uint64_t LargeImage[] = {0x100, 0x100, 0x100, 0x100, 0x20};

/// Return what forEachFixup() reports for the opcodes \p Opcodes of the stream
/// \p Kind of binds in an image with the segments \p FileSizes.
Expected<std::vector<Bind>>
bindFixups(FixupStream Kind, ArrayRef<uint8_t> Opcodes,
           ArrayRef<uint64_t> FileSizes = SmallImage) {
  std::vector<Bind> Binds;
  if (Error E = MachODyldInfo::forEachFixup(
          Kind, Opcodes, FileSizes, [&](const MachODyldInfo::Fixup &F) {
            Binds.emplace_back(F.Segment, F.Offset, F.Name.str(), F.Addend);
            return Error::success();
          }))
    return std::move(E);
  return Binds;
}

/// Return what forEachFixup() reports for the rebase opcodes \p Opcodes in an
/// image with the segments \p FileSizes.
Expected<std::vector<Rebase>>
rebaseFixups(ArrayRef<uint8_t> Opcodes,
             ArrayRef<uint64_t> FileSizes = SmallImage) {
  std::vector<Rebase> Rebases;
  if (Error E = MachODyldInfo::forEachFixup(
          FixupStream::Rebase, Opcodes, FileSizes,
          [&](const MachODyldInfo::Fixup &F) {
            Rebases.emplace_back(F.Segment, F.Offset);
            return Error::success();
          }))
    return std::move(E);
  return Rebases;
}

/// The bytes of \p Parts in a row.
std::vector<uint8_t> bytes(std::initializer_list<std::vector<uint8_t>> Parts) {
  std::vector<uint8_t> Bytes;
  for (const std::vector<uint8_t> &Part : Parts)
    Bytes.insert(Bytes.end(), Part.begin(), Part.end());
  return Bytes;
}

/// \p Value as a ULEB128 number. Linkers write a negative number as its
/// two's complement of 64 bits, which takes ten bytes.
std::vector<uint8_t> uleb(uint64_t Value) {
  uint8_t Bytes[10];
  return std::vector<uint8_t>(Bytes, Bytes + encodeULEB128(Value, Bytes));
}

/// The opcodes before a bind of pointers to "_x": that dyld finds the
/// symbol in the image itself, which requires no library, its name, and that
/// pointers are bound.
std::vector<uint8_t> symbolX() {
  using namespace MachO;
  return {BIND_OPCODE_SET_DYLIB_SPECIAL_IMM | BIND_SPECIAL_DYLIB_SELF,
          BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM,
          '_',
          'x',
          0,
          BIND_OPCODE_SET_TYPE_IMM | BIND_TYPE_POINTER};
}

TEST(MachOFixups, BindOpcodes) {
  using namespace MachO;
  const std::vector<uint8_t> Opcodes = {
      BIND_OPCODE_SET_DYLIB_ORDINAL_IMM | 1,
      BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM,
      '_',
      'a',
      0,
      BIND_OPCODE_SET_TYPE_IMM | BIND_TYPE_POINTER,
      BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 2,
      0x10,
      BIND_OPCODE_DO_BIND,
      BIND_OPCODE_DO_BIND,
      BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM,
      '_',
      'b',
      0,
      BIND_OPCODE_SET_ADDEND_SLEB,
      0x7c,
      // The pointer and the 8 bytes after it are passed.
      BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB,
      0x08,
      BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED | 1,
      BIND_OPCODE_ADD_ADDR_ULEB,
      0x10,
      BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB,
      0x03,
      0x08,
      BIND_OPCODE_DONE,
  };
  // The opcodes of lazy binds end after every pointer.
  const std::vector<uint8_t> LazyBind = {
      BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB,
      0x02,
      BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 3,
      0x80,
      0x01,
      BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM | BIND_SYMBOL_FLAGS_WEAK_IMPORT,
      '_',
      'c',
      0,
      BIND_OPCODE_SET_ADDEND_SLEB,
      0x00,
      BIND_OPCODE_DO_BIND,
  };
  EXPECT_THAT_EXPECTED(bindFixups(FixupStream::Bind, Opcodes, LargeImage),
                       HasValue(std::vector<Bind>{
                           {2, 0x10, "_a", 0},
                           {2, 0x18, "_a", 0},
                           {2, 0x20, "_b", -4},
                           {2, 0x30, "_b", -4},
                           {2, 0x50, "_b", -4},
                           {2, 0x60, "_b", -4},
                           {2, 0x70, "_b", -4},
                       }));
  // DONE ends the binds: the lazy bind after it is an error. It is read as
  // a record of the lazy binds, which ends with a DONE of its own.
  EXPECT_THAT_EXPECTED(
      bindFixups(FixupStream::Bind, bytes({Opcodes, LazyBind}), LargeImage),
      FailedWithMessage(
          HasSubstr("unexpected dyld opcode or data after DONE")));
  EXPECT_THAT_EXPECTED(
      bindFixups(FixupStream::LazyBind, LazyBind, LargeImage),
      FailedWithMessage(HasSubstr("unterminated lazy bind record")));
  EXPECT_THAT_EXPECTED(bindFixups(FixupStream::LazyBind,
                                  join(LazyBind, {BIND_OPCODE_DONE}),
                                  LargeImage),
                       HasValue(std::vector<Bind>{{3, 0x80, "_c", 0}}));
  EXPECT_THAT_EXPECTED(bindFixups(FixupStream::Bind, {}), HasValue(IsEmpty()));
}

TEST(MachOFixups, BindOpcodesThatCannotBeRead) {
  using namespace MachO;
  const std::vector<uint8_t> Prefix = {
      BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 1,
      0x08,
      BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM,
      '_',
      'a',
      0,
      BIND_OPCODE_DO_BIND,
  };
  const std::vector<Bind> First = {{1, 8, "_a", 0}};
  // The bind has no library and no type of pointer: it is an error. With
  // both before it, the bind is read.
  EXPECT_THAT_EXPECTED(
      bindFixups(FixupStream::Bind, Prefix),
      FailedWithMessage(
          HasSubstr("bind without symbol, ordinal, or 8-byte pointer type")));
  const std::vector<uint8_t> Complete =
      bytes({{BIND_OPCODE_SET_DYLIB_ORDINAL_IMM | 1,
              BIND_OPCODE_SET_TYPE_IMM | BIND_TYPE_POINTER},
             Prefix});
  EXPECT_THAT_EXPECTED(bindFixups(FixupStream::Bind, Complete),
                       HasValue(First));
  // The walk ends at what it cannot read with an error that names it.
  // A number that does not end.
  EXPECT_THAT_EXPECTED(
      bindFixups(FixupStream::Bind,
                 join(Complete,
                      {BIND_OPCODE_ADD_ADDR_ULEB, 0x80, BIND_OPCODE_DO_BIND})),
      FailedWithMessage(HasSubstr("invalid bind address increment")));
  // A name that does not end.
  EXPECT_THAT_EXPECTED(
      bindFixups(FixupStream::Bind,
                 join(Complete, {BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM, '_',
                                 'b', BIND_OPCODE_DO_BIND})),
      FailedWithMessage(HasSubstr("invalid bind symbol name")));
  // An opcode that is not one of the above: 0xD0 starts the threaded binds
  // of arm64e.
  EXPECT_THAT_EXPECTED(
      bindFixups(FixupStream::Bind,
                 join(Complete, {0xd0, BIND_OPCODE_DO_BIND})),
      FailedWithMessage(HasSubstr("unsupported bind opcode 208")));
  // 2^28 + 1 pointers: more than the segment has room for.
  EXPECT_THAT_EXPECTED(
      bindFixups(
          FixupStream::Bind,
          join(Complete, {BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB, 0x81,
                          0x80, 0x80, 0x80, 0x01, 0x00, BIND_OPCODE_DO_BIND})),
      FailedWithMessage(
          HasSubstr("fixup repetition exceeds file-backed extent")));
}

TEST(MachOFixups, RebaseOpcodes) {
  using namespace MachO;
  const std::vector<uint8_t> Opcodes = {
      REBASE_OPCODE_SET_TYPE_IMM | REBASE_TYPE_POINTER,
      REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 1,
      0x08,
      REBASE_OPCODE_DO_REBASE_IMM_TIMES | 2,
      REBASE_OPCODE_ADD_ADDR_IMM_SCALED | 1,
      REBASE_OPCODE_DO_REBASE_ULEB_TIMES,
      0x02,
      // The pointer and the 16 bytes after it are passed.
      REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB,
      0x10,
      REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB,
      0x02,
      0x08,
      REBASE_OPCODE_ADD_ADDR_ULEB,
      0x18,
      REBASE_OPCODE_DO_REBASE_IMM_TIMES | 0,
      REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 2,
      0x00,
      REBASE_OPCODE_DO_REBASE_IMM_TIMES | 1,
      REBASE_OPCODE_DONE,
  };
  EXPECT_THAT_EXPECTED(rebaseFixups(Opcodes, LargeImage),
                       HasValue(std::vector<Rebase>{
                           {1, 0x08},
                           {1, 0x10},
                           {1, 0x20},
                           {1, 0x28},
                           {1, 0x30},
                           {1, 0x48},
                           {1, 0x58},
                           {2, 0x00},
                       }));
  // Nothing after the end is read: an opcode there is an error.
  EXPECT_THAT_EXPECTED(
      rebaseFixups(join(Opcodes, {REBASE_OPCODE_DO_REBASE_IMM_TIMES | 1}),
                   LargeImage),
      FailedWithMessage(
          HasSubstr("unexpected dyld opcode or data after DONE")));
  EXPECT_THAT_EXPECTED(rebaseFixups({}), HasValue(IsEmpty()));
}

TEST(MachOFixups, RebaseOpcodesThatCannotBeRead) {
  using namespace MachO;
  const std::vector<uint8_t> Prefix = {
      REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 1,
      0x08,
      REBASE_OPCODE_DO_REBASE_IMM_TIMES | 1,
  };
  const std::vector<Rebase> First = {{1, 8}};
  // The rebase has no type of pointer: it is an error. With the type before
  // it, the rebase is read.
  EXPECT_THAT_EXPECTED(
      rebaseFixups(Prefix),
      FailedWithMessage(HasSubstr("rebase without an 8-byte pointer type")));
  const std::vector<uint8_t> Complete =
      bytes({{REBASE_OPCODE_SET_TYPE_IMM | REBASE_TYPE_POINTER}, Prefix});
  EXPECT_THAT_EXPECTED(rebaseFixups(Complete), HasValue(First));
  // A number that ends with the opcode after it, which has no bit for a
  // byte to follow: the cursor leaves the segment.
  EXPECT_THAT_EXPECTED(
      rebaseFixups(join(Complete, {REBASE_OPCODE_ADD_ADDR_ULEB, 0x80,
                                   REBASE_OPCODE_DO_REBASE_IMM_TIMES | 1})),
      FailedWithMessage(
          HasSubstr("fixup address increment outside segment: 0x2890")));
  // An opcode that is not one of the above.
  EXPECT_THAT_EXPECTED(
      rebaseFixups(
          join(Complete, {0x90, REBASE_OPCODE_DO_REBASE_IMM_TIMES | 1})),
      FailedWithMessage(HasSubstr("unsupported rebase opcode 144")));
  // 2^28 + 1 pointers: more than the segment has room for.
  EXPECT_THAT_EXPECTED(
      rebaseFixups(
          join(Complete, {REBASE_OPCODE_DO_REBASE_ULEB_TIMES, 0x81, 0x80, 0x80,
                          0x80, 0x01, REBASE_OPCODE_DO_REBASE_IMM_TIMES | 1})),
      FailedWithMessage(
          HasSubstr("fixup repetition exceeds file-backed extent")));
}

TEST(MachOFixups, OpcodesOfALinker) {
  // The fixups that libObject reads from the opcodes that Apple's ld and LLD
  // wrote: the rebases, the binds, the weak binds and the lazy binds of an
  // image of each. The opcodes of the other tests are written by hand.
  // Segment, offset, name, addend, ordinal of the library and flags.
  using Entry =
      std::tuple<unsigned, uint64_t, std::string, int64_t, int, unsigned>;
  using BindTable = iterator_range<object::bind_iterator> (
      object::MachOObjectFile::*)(Error &);
  const std::pair<FixupStream, BindTable> BindTables[] = {
      {FixupStream::Bind, &object::MachOObjectFile::bindTable},
      {FixupStream::WeakBind, &object::MachOObjectFile::weakBindTable},
      {FixupStream::LazyBind, &object::MachOObjectFile::lazyBindTable},
  };
  for (StringRef Name :
       {"apple-ld-arm64-exe-dyld-info.yaml", "lld-arm64-dylib.yaml"}) {
    SCOPED_TRACE(Name);
    std::unique_ptr<TestImage> Image = loadFixture(Name);
    ASSERT_TRUE(Image);
    object::MachOObjectFile &Obj = Image->object();
    const MachODyldInfo Info(Obj);
    auto Read = [&](FixupStream Kind) {
      std::vector<Entry> Entries;
      auto Add = [&](const MachODyldInfo::Fixup &F) {
        Entries.emplace_back(F.Segment, F.Offset, F.Name.str(), F.Addend,
                             F.Ordinal, F.Flags);
        return Error::success();
      };
      EXPECT_THAT_ERROR(Info.forEachFixup(Kind, Add), Succeeded());
      return Entries;
    };

    Error Err = Error::success();
    std::vector<Entry> Rebases;
    for (const object::MachORebaseEntry &Entry : Obj.rebaseTable(Err))
      Rebases.emplace_back(Entry.segmentIndex(), Entry.segmentOffset(), "", 0,
                           0, 0);
    ASSERT_THAT_ERROR(std::move(Err), Succeeded());
    EXPECT_FALSE(Rebases.empty());
    EXPECT_EQ(Read(FixupStream::Rebase), Rebases);

    for (const auto &[Kind, Table] : BindTables) {
      std::vector<Entry> Binds;
      for (const object::MachOBindEntry &Entry : (Obj.*Table)(Err))
        Binds.emplace_back(Entry.segmentIndex(), Entry.segmentOffset(),
                           Entry.symbolName().str(), Entry.addend(),
                           Entry.ordinal(), Entry.flags());
      ASSERT_THAT_ERROR(std::move(Err), Succeeded());
      EXPECT_FALSE(Binds.empty());
      EXPECT_EQ(Read(Kind), Binds);
    }
  }
}

// Old versions of Apple's classic linker (ld64) write a negative addend like
// a number without a sign: ten bytes whose last one is 0x01, where a signed
// number has 0x7f.
TEST(MachOFixups, BindAddendWithoutSign) {
  using namespace MachO;
  // A weak bind of the fourth pointer of __DATA to "_x" plus the addend.
  auto WithAddend = [](const std::vector<uint8_t> &Addend) {
    return bytes({{BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM, '_', 'x', 0,
                   BIND_OPCODE_SET_TYPE_IMM | BIND_TYPE_POINTER,
                   BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 1, 0x18,
                   BIND_OPCODE_SET_ADDEND_SLEB},
                  Addend,
                  {BIND_OPCODE_DO_BIND}});
  };
  const std::vector<uint8_t> Zeros(9, 0x80), Ones(9, 0xff);
  // The first two addends have their sign, the others have none.
  const std::pair<std::vector<uint8_t>, int64_t> Read[] = {
      {{0x7e}, -2},
      {bytes({Zeros, {0x7f}}), INT64_MIN},
      {bytes({Zeros, {0x01}}), INT64_MIN},
      {bytes({Ones, {0x01}}), -1},
      {{0xf8, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01}, -8},
  };
  for (const auto &[Addend, Value] : Read) {
    SCOPED_TRACE(toHex(Addend));
    EXPECT_THAT_EXPECTED(bindFixups(FixupStream::WeakBind, WithAddend(Addend)),
                         HasValue(ElementsAre(Bind(1, 0x18, "_x", Value))));
  }
  // Not a number of 64 bits either way: a bit above bit 63, and eleven
  // bytes.
  for (const std::vector<uint8_t> &Addend :
       {bytes({Zeros, {0x02}}), bytes({Zeros, {0x80, 0x01}})}) {
    SCOPED_TRACE(toHex(Addend));
    EXPECT_THAT_EXPECTED(bindFixups(FixupStream::WeakBind, WithAddend(Addend)),
                         FailedWithMessage(HasSubstr("invalid bind addend")));
  }
}

// Apple's classic linker (ld64) binds a pointer and steps back in one opcode:
// with -8 after BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB the next bind is of the same
// pointer again, with -16 of the one before it.
TEST(MachOFixups, BindThatStepsBack) {
  using namespace MachO;
  auto BindAndStep = [](uint8_t Offset, uint64_t Step) {
    return bytes({symbolX(),
                  {BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 1, Offset,
                   BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB},
                  uleb(Step),
                  {BIND_OPCODE_DO_BIND}});
  };
  EXPECT_THAT_EXPECTED(
      bindFixups(FixupStream::Bind, BindAndStep(0x18, uint64_t(-8))),
      HasValue(ElementsAre(Bind(1, 0x18, "_x", 0), Bind(1, 0x18, "_x", 0))));
  EXPECT_THAT_EXPECTED(
      bindFixups(FixupStream::Bind, BindAndStep(0x18, uint64_t(-16))),
      HasValue(ElementsAre(Bind(1, 0x18, "_x", 0), Bind(1, 0x10, "_x", 0))));

  // A step to an address before the segment.
  EXPECT_THAT_EXPECTED(
      bindFixups(FixupStream::Bind, BindAndStep(0x00, uint64_t(-16))),
      FailedWithMessage(HasSubstr("bind cursor increment outside")));
  // Only a single bind steps back: not one that is repeated, and no rebase.
  EXPECT_THAT_EXPECTED(
      bindFixups(FixupStream::Bind,
                 bytes({symbolX(),
                        {BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 1, 0x18,
                         BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB, 0x02},
                        uleb(uint64_t(-8))})),
      FailedWithMessage(HasSubstr("invalid skip in counted fixup")));
  EXPECT_THAT_EXPECTED(
      rebaseFixups(bytes({{REBASE_OPCODE_SET_TYPE_IMM | REBASE_TYPE_POINTER,
                           REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 1, 0x18,
                           REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB},
                          uleb(uint64_t(-8))})),
      FailedWithMessage(HasSubstr("overflowing rebase skip")));
}

// Apple's ld moves to a pointer before the last one with
// BIND_OPCODE_ADD_ADDR_ULEB and a number that wraps around.
TEST(MachOFixups, BindCursorThatMovesBack) {
  using namespace MachO;
  auto BindMoveBind = [](uint64_t Move) {
    return bytes({symbolX(),
                  {BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 1, 0x18,
                   BIND_OPCODE_DO_BIND, BIND_OPCODE_ADD_ADDR_ULEB},
                  uleb(Move),
                  {BIND_OPCODE_DO_BIND}});
  };
  // The first bind leaves the cursor at 0x20.
  EXPECT_THAT_EXPECTED(
      bindFixups(FixupStream::Bind, BindMoveBind(uint64_t(-24))),
      HasValue(ElementsAre(Bind(1, 0x18, "_x", 0), Bind(1, 0x08, "_x", 0))));
  EXPECT_THAT_EXPECTED(
      bindFixups(FixupStream::Bind, BindMoveBind(uint64_t(-40))),
      FailedWithMessage(HasSubstr("fixup address increment outside segment")));
}

// Only the pointers have to be in the segment. ld64.lld skips bytes after
// the last pointer as it does after the others, which leaves the cursor
// after the segment.
TEST(MachOFixups, RebaseThatEndsAfterItsSegment) {
  using namespace MachO;
  // The sixth and the eighth pointer of __DATA: the second skip ends at
  // 0x48, the segment at 0x40.
  const std::vector<uint8_t> Skipping = {
      REBASE_OPCODE_SET_TYPE_IMM | REBASE_TYPE_POINTER,
      REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 1,
      0x28,
      REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB,
      0x02,
      0x08};
  EXPECT_THAT_EXPECTED(rebaseFixups(bytes({Skipping, {REBASE_OPCODE_DONE}})),
                       HasValue(ElementsAre(Rebase(1, 0x28), Rebase(1, 0x38))));
  // Opcodes that name a segment anew may follow.
  EXPECT_THAT_EXPECTED(
      rebaseFixups(bytes({Skipping,
                          {REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 1, 0x00,
                           REBASE_OPCODE_DO_REBASE_IMM_TIMES | 1}})),
      HasValue(ElementsAre(Rebase(1, 0x28), Rebase(1, 0x38), Rebase(1, 0x00))));
  // A pointer where the cursor was left is not in the file.
  EXPECT_THAT_EXPECTED(
      rebaseFixups(bytes({Skipping, {REBASE_OPCODE_DO_REBASE_IMM_TIMES | 1}})),
      FailedWithMessage(
          HasSubstr("fixup site outside file-backed segment: offset 0x48")));
}

// DONE ends the opcodes and zero bytes may follow it. Opcodes that fill
// their room end without it.
TEST(MachOFixups, OpcodesWithoutDone) {
  using namespace MachO;
  const std::vector<uint8_t> Rebases = {
      REBASE_OPCODE_SET_TYPE_IMM | REBASE_TYPE_POINTER,
      REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 1, 0x00,
      REBASE_OPCODE_DO_REBASE_IMM_TIMES | 2};
  for (const std::vector<uint8_t> &End :
       {std::vector<uint8_t>{}, std::vector<uint8_t>{0, 0, 0}}) {
    SCOPED_TRACE(End.empty() ? "without DONE" : "DONE and padding");
    EXPECT_THAT_EXPECTED(
        rebaseFixups(bytes({Rebases, End})),
        HasValue(ElementsAre(Rebase(1, 0x00), Rebase(1, 0x08))));
  }
}

// A record of the lazy binds is all that dyld reads when a stub is called
// for the first time: it names its segment, library and symbol, binds one
// pointer and ends with DONE. Zero bytes between the records and after the
// last one are padding.
TEST(MachOFixups, LazyBindRecords) {
  using namespace MachO;
  const std::vector<uint8_t> Pointer = {
      BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 1, 0x00};
  const std::vector<uint8_t> Symbol = {
      BIND_OPCODE_SET_DYLIB_SPECIAL_IMM | BIND_SPECIAL_DYLIB_SELF,
      BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM, '_', 'a', 0};
  const std::vector<uint8_t> DoBind = {BIND_OPCODE_DO_BIND};
  const std::vector<uint8_t> Done = {BIND_OPCODE_DONE};
  const std::vector<uint8_t> Second = {
      BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 1, 0x08};
  const std::vector<uint8_t> First = bytes({Pointer, Symbol, DoBind, Done});
  // The first and the second pointer of __DATA.
  EXPECT_THAT_EXPECTED(
      bindFixups(
          FixupStream::LazyBind,
          bytes({First, {0, 0}, Second, Symbol, DoBind, Done, {0, 0, 0}})),
      HasValue(ElementsAre(Bind(1, 0x00, "_a", 0), Bind(1, 0x08, "_a", 0))));

  // A record takes nothing from the one before it: not the symbol and
  // not the segment.
  EXPECT_THAT_EXPECTED(
      bindFixups(FixupStream::LazyBind, bytes({First, Second, DoBind, Done})),
      FailedWithMessage(HasSubstr("bind without symbol, ordinal")));
  EXPECT_THAT_EXPECTED(
      bindFixups(FixupStream::LazyBind, bytes({First, Symbol, DoBind, Done})),
      FailedWithMessage(HasSubstr("fixup without a segment")));
  // And not the addend: a record that has none binds the symbol itself.
  EXPECT_THAT_EXPECTED(
      bindFixups(FixupStream::LazyBind,
                 bytes({Pointer,
                        Symbol,
                        {BIND_OPCODE_SET_ADDEND_SLEB, 0x10},
                        DoBind,
                        Done,
                        Second,
                        Symbol,
                        DoBind,
                        Done})),
      HasValue(ElementsAre(Bind(1, 0x00, "_a", 0x10), Bind(1, 0x08, "_a", 0))));
  // One bind, then DONE.
  EXPECT_THAT_EXPECTED(
      bindFixups(FixupStream::LazyBind,
                 bytes({Pointer, Symbol, DoBind, DoBind})),
      FailedWithMessage(HasSubstr("expected DONE after lazy bind")));
  EXPECT_THAT_EXPECTED(
      bindFixups(FixupStream::LazyBind, bytes({Pointer, Symbol, DoBind})),
      FailedWithMessage(HasSubstr("unterminated lazy bind record")));
  EXPECT_THAT_EXPECTED(
      bindFixups(FixupStream::LazyBind, bytes({Pointer, Symbol, Done})),
      FailedWithMessage(HasSubstr("incomplete lazy bind record")));
}

// The weak binds also list the symbols that the image defines and that are
// not weak, for dyld to prefer them: a name with a flag and no bind. Only
// this stream has the flag.
TEST(MachOFixups, WeakBindThatOnlyDeclares) {
  using namespace MachO;
  const std::vector<uint8_t> Declared = {
      BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM |
          BIND_SYMBOL_FLAGS_NON_WEAK_DEFINITION,
      '_', 's', 0};
  EXPECT_THAT_EXPECTED(
      bindFixups(FixupStream::WeakBind,
                 bytes({Declared,
                        {BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM, '_', 'w', 0,
                         BIND_OPCODE_SET_TYPE_IMM | BIND_TYPE_POINTER,
                         BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 1, 0x10,
                         BIND_OPCODE_DO_BIND, BIND_OPCODE_DONE}})),
      HasValue(ElementsAre(Bind(1, 0x10, "_w", 0))));
  EXPECT_THAT_EXPECTED(bindFixups(FixupStream::WeakBind, Declared),
                       HasValue(IsEmpty()));
  // A non-weak definition between two binds neither binds a pointer nor
  // advances the address of the next bind.
  EXPECT_THAT_EXPECTED(
      bindFixups(FixupStream::WeakBind,
                 bytes({{BIND_OPCODE_SET_TYPE_IMM | BIND_TYPE_POINTER,
                         BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 2, 0x10,
                         BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM, '_', 'a', 0,
                         BIND_OPCODE_DO_BIND},
                        {BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM |
                             BIND_SYMBOL_FLAGS_NON_WEAK_DEFINITION,
                         '_', 'n', 0},
                        {BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM, '_', 'w', 0,
                         BIND_OPCODE_DO_BIND, BIND_OPCODE_DONE}}),
                 LargeImage),
      HasValue(ElementsAre(Bind(2, 0x10, "_a", 0), Bind(2, 0x18, "_w", 0))));
  EXPECT_THAT_EXPECTED(
      bindFixups(FixupStream::Bind, Declared),
      FailedWithMessage(HasSubstr("unsupported bind symbol flags")));
}

// The library of a symbol is one that the image loads, named by its ordinal,
// or one of four special ones, which are 0 and negative numbers. The flags
// of a symbol follow it to its pointers.
TEST(MachOFixups, LibrariesAndFlags) {
  using namespace MachO;
  // The ordinal of the library and the flags of a bind of the first pointer
  // of __DATA to "_x", a weak import, after the opcodes \p Library.
  auto Named = [](const std::vector<uint8_t> &Library)
      -> Expected<std::vector<std::pair<int, unsigned>>> {
    const std::vector<uint8_t> Opcodes =
        bytes({Library,
               {BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM |
                    BIND_SYMBOL_FLAGS_WEAK_IMPORT,
                '_', 'x', 0, BIND_OPCODE_SET_TYPE_IMM | BIND_TYPE_POINTER,
                BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 1, 0x00,
                BIND_OPCODE_DO_BIND}});
    std::vector<std::pair<int, unsigned>> Libraries;
    auto Add = [&](const MachODyldInfo::Fixup &F) {
      Libraries.emplace_back(F.Ordinal, F.Flags);
      return Error::success();
    };
    if (Error E = MachODyldInfo::forEachFixup(FixupStream::Bind, Opcodes,
                                              SmallImage, Add))
      return std::move(E);
    return Libraries;
  };
  const std::pair<std::vector<uint8_t>, int> Libraries[] = {
      {{BIND_OPCODE_SET_DYLIB_ORDINAL_IMM | 2}, 2},
      {{BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB, 0x91, 0x02}, 0x111},
      {{BIND_OPCODE_SET_DYLIB_SPECIAL_IMM | 0x00}, BIND_SPECIAL_DYLIB_SELF},
      {{BIND_OPCODE_SET_DYLIB_SPECIAL_IMM | 0x0f},
       BIND_SPECIAL_DYLIB_MAIN_EXECUTABLE},
      {{BIND_OPCODE_SET_DYLIB_SPECIAL_IMM | 0x0e},
       BIND_SPECIAL_DYLIB_FLAT_LOOKUP},
      {{BIND_OPCODE_SET_DYLIB_SPECIAL_IMM | 0x0d},
       BIND_SPECIAL_DYLIB_WEAK_LOOKUP},
  };
  for (const auto &[Library, Ordinal] : Libraries) {
    SCOPED_TRACE(toHex(Library));
    EXPECT_THAT_EXPECTED(
        Named(Library),
        HasValue(ElementsAre(
            Pair(Ordinal, unsigned(BIND_SYMBOL_FLAGS_WEAK_IMPORT)))));
  }
  // A special library that is not defined, and an ordinal that no number of
  // load commands reaches.
  EXPECT_THAT_EXPECTED(
      Named({BIND_OPCODE_SET_DYLIB_SPECIAL_IMM | 0x0c}),
      FailedWithMessage(HasSubstr("unsupported special bind ordinal")));
  EXPECT_THAT_EXPECTED(
      Named(bytes({{BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB},
                   uleb(uint64_t(INT32_MAX) + 1)})),
      FailedWithMessage(HasSubstr("dylib ordinal out of range: 2147483648")));

  // Whether the image loads a library is not known here: the caller checks
  // the ordinal of each pointer. Opcodes that name libraries and bind no
  // pointer are read, and nothing is reported for them.
  EXPECT_THAT_EXPECTED(
      bindFixups(FixupStream::Bind, {BIND_OPCODE_SET_DYLIB_ORDINAL_IMM | 2,
                                     BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB, 0x03,
                                     BIND_OPCODE_SET_DYLIB_ORDINAL_IMM | 1}),
      HasValue(IsEmpty()));
}

// The opcodes that end a walk with an error.
TEST(MachOFixups, RejectedOpcodes) {
  using namespace MachO;
  const uint8_t Pointers = REBASE_OPCODE_SET_TYPE_IMM | REBASE_TYPE_POINTER;
  const uint8_t InData = REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 1;
  const uint8_t Once = REBASE_OPCODE_DO_REBASE_IMM_TIMES | 1;
  auto Binds = [](const std::vector<uint8_t> &Opcodes) {
    return bindFixups(FixupStream::Bind, Opcodes);
  };

  // A number that does not end.
  EXPECT_THAT_EXPECTED(
      rebaseFixups({Pointers, InData, 0x80}),
      FailedWithMessage(HasSubstr("invalid rebase segment offset")));
  // A name that does not end.
  EXPECT_THAT_EXPECTED(
      Binds({BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM, '_', 'x'}),
      FailedWithMessage(HasSubstr("invalid bind symbol name")));
  // An opcode that is not defined, and the first of the threaded binds of
  // arm64e.
  EXPECT_THAT_EXPECTED(
      rebaseFixups({Pointers, 0x90}),
      FailedWithMessage(HasSubstr("unsupported rebase opcode 144")));
  EXPECT_THAT_EXPECTED(
      Binds(bytes({symbolX(), {0xd0}})),
      FailedWithMessage(HasSubstr("unsupported bind opcode 208")));
  // A fixup of 32 bits in the code of another architecture.
  EXPECT_THAT_EXPECTED(
      rebaseFixups({REBASE_OPCODE_SET_TYPE_IMM | REBASE_TYPE_TEXT_ABSOLUTE32}),
      FailedWithMessage(HasSubstr("unsupported rebase type")));
  // A segment that the image does not have, and __LINKEDIT.
  EXPECT_THAT_EXPECTED(
      rebaseFixups(
          {Pointers, REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 3, 0x00}),
      FailedWithMessage(HasSubstr("fixup segment index out of range")));
  EXPECT_THAT_EXPECTED(
      rebaseFixups(
          {Pointers, REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 2, 0x00}),
      FailedWithMessage(HasSubstr("fixup segment is __LINKEDIT")));
  // A pointer past the end of the contents of __DATA in the file.
  EXPECT_THAT_EXPECTED(
      rebaseFixups({Pointers, InData, 0x40, Once}),
      FailedWithMessage(
          HasSubstr("fixup site outside file-backed segment: offset 0x40")));
  // Nine pointers in a segment of eight.
  EXPECT_THAT_EXPECTED(rebaseFixups({Pointers, InData, 0x00,
                                     REBASE_OPCODE_DO_REBASE_ULEB_TIMES, 0x09}),
                       FailedWithMessage(HasSubstr(
                           "fixup repetition exceeds file-backed extent")));
  // Opcodes can name a pointer again and again, and it is reported each
  // time: here the eight pointers of __DATA six times. A caller that has to
  // bound the work counts the pointers.
  std::vector<uint8_t> Again = {Pointers};
  for (unsigned I = 0; I != 6; ++I)
    Again =
        bytes({Again, {InData, 0x00, REBASE_OPCODE_DO_REBASE_IMM_TIMES | 8}});
  Expected<std::vector<Rebase>> Rebases = rebaseFixups(Again);
  ASSERT_THAT_EXPECTED(Rebases, Succeeded());
  EXPECT_EQ(Rebases->size(), 48u);
  // A fixup before its type or its symbol is known.
  EXPECT_THAT_EXPECTED(
      rebaseFixups({InData, 0x00, Once}),
      FailedWithMessage(HasSubstr("rebase without an 8-byte pointer type")));
  EXPECT_THAT_EXPECTED(
      Binds({BIND_OPCODE_SET_TYPE_IMM | BIND_TYPE_POINTER,
             BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 1, 0x00,
             BIND_OPCODE_DO_BIND}),
      FailedWithMessage(HasSubstr("bind without symbol, ordinal")));
  // An opcode after DONE.
  EXPECT_THAT_EXPECTED(
      rebaseFixups({Pointers, InData, 0x00, Once, REBASE_OPCODE_DONE, Once}),
      FailedWithMessage(
          HasSubstr("unexpected dyld opcode or data after DONE")));

  // The pointers before what ends the walk have been reported by then: two
  // before an opcode that is not defined, one before a pointer for which the
  // callback returns an error.
  const uint8_t Twice = REBASE_OPCODE_DO_REBASE_IMM_TIMES | 2;
  const std::vector<uint8_t> Opcodes = {Pointers, InData, 0x00,
                                        Twice,    0x90,   Twice};
  std::vector<uint64_t> Seen;
  auto See = [&](const MachODyldInfo::Fixup &F) {
    Seen.push_back(F.Offset);
    return Error::success();
  };
  EXPECT_THAT_ERROR(MachODyldInfo::forEachFixup(FixupStream::Rebase, Opcodes,
                                                SmallImage, See),
                    FailedWithMessage(HasSubstr("unsupported rebase opcode")));
  EXPECT_THAT(Seen, ElementsAre(0x00, 0x08));
  Seen.clear();
  auto SeeOne = [&](const MachODyldInfo::Fixup &F) -> Error {
    if (!Seen.empty())
      return createStringError(inconvertibleErrorCode(), "one is enough");
    Seen.push_back(F.Offset);
    return Error::success();
  };
  EXPECT_THAT_ERROR(MachODyldInfo::forEachFixup(FixupStream::Rebase, Opcodes,
                                                SmallImage, SeeOne),
                    FailedWithMessage("one is enough"));
  EXPECT_THAT(Seen, ElementsAre(0x00));
}

//===----------------------------------------------------------------------===//
// Segments and stubs
//===----------------------------------------------------------------------===//

const char *const Fixtures[] = {
    "apple-ld-arm64-exe.yaml",
    "apple-ld-arm64-exe-dyld-info.yaml",
    "lld-arm64-exe.yaml",
    "lld-arm64-dylib.yaml",
};

TEST(MachODyldInfo, Segments) {
  for (StringRef Name : Fixtures) {
    SCOPED_TRACE(Name);
    std::unique_ptr<TestImage> Image = loadFixture(Name);
    ASSERT_TRUE(Image);
    const MachODyldInfo Info(Image->object());
    const ArrayRef<std::pair<uint64_t, uint64_t>> Ranges =
        Info.getSegmentFileRanges();
    ASSERT_EQ(Ranges.size(), Image->segments().size());
    for (size_t I = 0; I != Ranges.size(); ++I) {
      const MachO::segment_command_64 &Segment = Image->segments()[I].Cmd;
      EXPECT_EQ(Ranges[I].first, Segment.fileoff);
      EXPECT_EQ(Ranges[I].second, Segment.filesize);
      EXPECT_EQ(Info.getFixupAddress(I, 0x18), Segment.vmaddr + 0x18);
    }
    // The image has no such segment.
    EXPECT_EQ(Info.getFixupAddress(Ranges.size(), 0x18), 0u);
    EXPECT_EQ(Info.getFixupAddress(-1, 0x18), 0u);
  }
}

/// The pointers at \p Addresses that \p Image binds, with the names of their
/// symbols, sorted.
using BoundNames = std::vector<std::pair<uint64_t, std::string>>;

BoundNames boundNamesOf(const TestImage &Image,
                        std::initializer_list<uint64_t> Addresses) {
  const MachODyldInfo Info(Image.object());
  DenseSet<uint64_t> Set;
  Set.insert(Addresses.begin(), Addresses.end());
  Expected<DenseMap<uint64_t, StringRef>> Names = Info.getBoundNames(Set);
  BoundNames Sorted;
  if (!Names) {
    ADD_FAILURE() << toString(Names.takeError());
    return Sorted;
  }
  for (const auto &[Address, Name] : *Names)
    Sorted.emplace_back(Address, Name.str());
  llvm::sort(Sorted);
  return Sorted;
}

TEST(MachODyldInfo, BoundNames) {
  // Chained fixups: two pointers that are bound, a pointer that is rebased
  // and an address in the middle of a pointer. The pointer at 0x100004008 is
  // bound and not requested.
  std::unique_ptr<TestImage> Image = loadFixture("lld-arm64-exe.yaml");
  ASSERT_TRUE(Image);
  EXPECT_EQ(boundNamesOf(*Image,
                         {0x100004000, 0x100004010, 0x100008000, 0x100008004}),
            (BoundNames{{0x100004000, "_abort"}, {0x100008000, "_puts"}}));
  EXPECT_TRUE(boundNamesOf(*Image, {}).empty());

  // A weak symbol is in the chain of the others.
  Image = loadFixture("apple-ld-arm64-exe.yaml");
  ASSERT_TRUE(Image);
  EXPECT_EQ(boundNamesOf(*Image, {0x100004058, 0x100004070}),
            (BoundNames{{0x100004058, "___gxx_personality_v0"},
                        {0x100004070, "__ZdlPv"}}));

  // Bind opcodes. The pointer at 0x10000c048 is the lazy pointer of _printf.
  Image = loadFixture("apple-ld-arm64-exe-dyld-info.yaml");
  ASSERT_TRUE(Image);
  EXPECT_EQ(boundNamesOf(*Image, {0x100008018, 0x100008020, 0x10000c048}),
            (BoundNames{{0x100008018, "___gxx_personality_v0"},
                        {0x100008020, "dyld_stub_binder"}}));

  // The pointer at 0x8000 is the lazy pointer of _puts, the one at 0x8018 is
  // bound to a weak symbol.
  Image = loadFixture("lld-arm64-dylib.yaml");
  ASSERT_TRUE(Image);
  EXPECT_EQ(boundNamesOf(*Image, {0x4000, 0x8000, 0x8018, 0x8020}),
            (BoundNames{{0x4000, "dyld_stub_binder"}, {0x8020, "_puts"}}));
}

TEST(MachODyldInfo, BoundNamesOfFixupsThatCannotBeRead) {
  std::unique_ptr<TestImage> Image = loadFixture("lld-arm64-exe.yaml");
  ASSERT_TRUE(Image);
  const LoadCommand *Fixups = Image->findCommand(MachO::LC_DYLD_CHAINED_FIXUPS);
  ASSERT_TRUE(Fixups);
  // The fixups start with their version.
  const uint32_t Offset = support::endian::read32le(
      Fixups->Data.data() + offsetof(MachO::linkedit_data_command, dataoff));
  std::string Bytes = Image->data().str();
  ASSERT_EQ(support::endian::read32le(Bytes.data() + Offset), 0u);
  support::endian::write32le(Bytes.data() + Offset, 7);
  auto Damaged = TestImage::create(Bytes);
  ASSERT_THAT_EXPECTED(Damaged, Succeeded());
  const MachODyldInfo Info((*Damaged)->object());
  DenseSet<uint64_t> Addresses;
  Addresses.insert(0x100004000);
  EXPECT_THAT_EXPECTED(Info.getBoundNames(Addresses),
                       FailedWithMessage(testing::HasSubstr("version")));
}

TEST(MachODyldInfo, BoundNamesOfOpcodesThatCannotBeRead) {
  std::unique_ptr<TestImage> Image =
      loadFixture("apple-ld-arm64-exe-dyld-info.yaml");
  ASSERT_TRUE(Image);
  const LoadCommand *DyldInfo = Image->findCommand(MachO::LC_DYLD_INFO_ONLY);
  ASSERT_TRUE(DyldInfo);
  // The bind opcodes start with the library of the first symbol. 0xD0 is
  // none of them.
  const uint32_t Offset = support::endian::read32le(
      DyldInfo->Data.data() + offsetof(MachO::dyld_info_command, bind_off));
  std::string Bytes = Image->data().str();
  ASSERT_EQ(uint8_t(Bytes[Offset]),
            MachO::BIND_OPCODE_SET_DYLIB_ORDINAL_IMM | 1);
  Bytes[Offset] = char(0xd0);
  auto Damaged = TestImage::create(Bytes);
  ASSERT_THAT_EXPECTED(Damaged, Succeeded());
  const MachODyldInfo Info((*Damaged)->object());
  DenseSet<uint64_t> Addresses;
  Addresses.insert(0x100008018);
  EXPECT_THAT_EXPECTED(
      Info.getBoundNames(Addresses),
      FailedWithMessage(HasSubstr("unsupported bind opcode 208")));
}

/// Address, size, symbol and "is of a system library" of a stub.
using Stub = std::tuple<uint64_t, uint64_t, std::string, bool>;

std::vector<Stub> stubsOf(const TestImage &Image) {
  std::vector<Stub> Stubs;
  const MachODyldInfo Info(Image.object());
  Info.forEachImportStub([&](const MachODyldInfo::ImportStub &S) {
    Stubs.emplace_back(S.Address, S.Size, S.Name ? S.Name->str() : "(none)",
                       S.IsSystemImport);
  });
  return Stubs;
}

TEST(MachODyldInfo, ImportStubs) {
  for (StringRef Name : Fixtures) {
    SCOPED_TRACE(Name);
    std::unique_ptr<TestImage> Image = loadFixture(Name);
    ASSERT_TRUE(Image);
    // The stubs as the section and the indirect symbols give them.
    auto Symbols = readSymbols(*Image);
    ASSERT_THAT_EXPECTED(Symbols, Succeeded());
    auto Indirect = readIndirectSymbols(*Image);
    ASSERT_THAT_EXPECTED(Indirect, Succeeded());
    const MachO::section_64 *Section = Image->findSection("__TEXT", "__stubs");
    ASSERT_TRUE(Section);
    ASSERT_EQ(Section->reserved2, 12u);
    // A symbol of a system library: the fixtures are linked against
    // libraries in /usr/lib only.
    const unsigned NumLibraries = Image->countCommands(MachO::LC_LOAD_DYLIB);
    std::vector<Stub> Expected;
    for (uint64_t I = 0; I != Section->size / 12; ++I) {
      const Symbol &S = (*Symbols)[(*Indirect)[Section->reserved1 + I]];
      const unsigned Ordinal = MachO::GET_LIBRARY_ORDINAL(S.Desc);
      Expected.emplace_back(Section->addr + 12 * I, 12, S.Name,
                            (S.Type & MachO::N_TYPE) == MachO::N_UNDF &&
                                Ordinal >= 1 && Ordinal <= NumLibraries);
    }
    EXPECT_FALSE(Expected.empty());
    EXPECT_EQ(stubsOf(*Image), Expected);

    // Each of them starts with the code that linkers write, and nothing else
    // in the section does.
    const StringRef Contents =
        Image->data().substr(Section->offset, Section->size);
    for (uint64_t Offset = 0; Offset != Section->size; Offset += 4)
      EXPECT_EQ(MachODyldInfo::isImportStubCode(Contents, Offset),
                Offset % 12 == 0)
          << Offset;
  }
}

TEST(MachODyldInfo, ImportStubsOfADylib) {
  std::unique_ptr<TestImage> Image = loadFixture("lld-arm64-dylib.yaml");
  ASSERT_TRUE(Image);
  // The last stub is for a weak function that the image defines itself:
  // another image can have the function that is called.
  const std::vector<Stub> Expected = {
      {0x88c, 12, "_puts", true},
      {0x898, 12, "_printf", true},
      {0x8a4, 12, "_weak_fn", false},
  };
  EXPECT_EQ(stubsOf(*Image), Expected);

  // A symbol that the image defines has no library, also if the bits that
  // name the library of an undefined symbol are set.
  auto Symbols = readSymbols(*Image);
  ASSERT_THAT_EXPECTED(Symbols, Succeeded());
  const auto WeakFn = llvm::find_if(
      *Symbols, [](const Symbol &S) { return S.Name == "_weak_fn"; });
  ASSERT_NE(WeakFn, Symbols->end());
  ASSERT_EQ(WeakFn->Type & MachO::N_TYPE, MachO::N_SECT);
  ASSERT_EQ(MachO::GET_LIBRARY_ORDINAL(WeakFn->Desc), 0);
  const LoadCommand *SymbolTable = Image->findCommand(MachO::LC_SYMTAB);
  ASSERT_TRUE(SymbolTable);
  const size_t DescOffset =
      support::endian::read32le(SymbolTable->Data.data() +
                                offsetof(MachO::symtab_command, symoff)) +
      (WeakFn - Symbols->begin()) * sizeof(MachO::nlist_64) +
      offsetof(MachO::nlist_64, n_desc);
  std::string Bytes = Image->data().str();
  support::endian::write16le(Bytes.data() + DescOffset, WeakFn->Desc | 1 << 8);
  auto Patched = TestImage::create(Bytes);
  ASSERT_THAT_EXPECTED(Patched, Succeeded());
  EXPECT_EQ(stubsOf(**Patched), Expected);
}

TEST(MachODyldInfo, ImportStubsOfAnExecutable) {
  std::unique_ptr<TestImage> Image = loadFixture("lld-arm64-exe.yaml");
  ASSERT_TRUE(Image);
  EXPECT_EQ(stubsOf(*Image), (std::vector<Stub>{
                                 {0x1000008b0, 12, "_abort", true},
                                 {0x1000008bc, 12, "_printf", true},
                             }));

  // The same image with its library outside of the directories of the
  // system: what a function with one of these names does is not known.
  std::string Bytes = Image->data().str();
  const size_t Path = Bytes.find("/usr/lib/libSystem.B.dylib");
  ASSERT_NE(Path, std::string::npos);
  Bytes.replace(Path, 9, "/opt/lib/");
  auto Other = TestImage::create(Bytes);
  ASSERT_THAT_EXPECTED(Other, Succeeded());
  EXPECT_EQ(stubsOf(**Other), (std::vector<Stub>{
                                  {0x1000008b0, 12, "_abort", false},
                                  {0x1000008bc, 12, "_printf", false},
                              }));

  // An image with a flat namespace does not name the libraries of its
  // symbols.
  Bytes = Image->data().str();
  MachO::mach_header_64 Header;
  memcpy(&Header, Bytes.data(), sizeof(Header));
  ASSERT_TRUE(Header.flags & MachO::MH_TWOLEVEL);
  Header.flags &= ~MachO::MH_TWOLEVEL;
  memcpy(Bytes.data(), &Header, sizeof(Header));
  auto Flat = TestImage::create(Bytes);
  ASSERT_THAT_EXPECTED(Flat, Succeeded());
  EXPECT_EQ(stubsOf(**Flat), (std::vector<Stub>{
                                 {0x1000008b0, 12, "_abort", false},
                                 {0x1000008bc, 12, "_printf", false},
                             }));
}

TEST(MachODyldInfo, ImportStubCode) {
  auto code = [](std::initializer_list<uint32_t> Words) {
    std::string Bytes;
    for (uint32_t Word : Words) {
      char Buffer[4];
      support::endian::write32le(Buffer, Word);
      Bytes.append(Buffer, sizeof(Buffer));
    }
    return Bytes;
  };
  constexpr uint32_t Nop = 0xd503201f;
  constexpr uint32_t AdrpX16 = 0x90000030;
  constexpr uint32_t AdrpX17 = 0x90000031;
  constexpr uint32_t LoadX16 = 0xf9400210;
  constexpr uint32_t LoadLiteralX16 = 0x58000050;
  constexpr uint32_t BranchX16 = 0xd61f0200;

  // adrp x16; ldr x16, [x16]; br x16
  const std::string Stub = code({AdrpX16, LoadX16, BranchX16});
  EXPECT_TRUE(MachODyldInfo::isImportStubCode(Stub, 0));
  EXPECT_FALSE(MachODyldInfo::isImportStubCode(Stub, 4));
  EXPECT_FALSE(MachODyldInfo::isImportStubCode(Stub, 8));
  // Not an instruction, and not in the section.
  EXPECT_FALSE(MachODyldInfo::isImportStubCode(Stub, 2));
  EXPECT_FALSE(MachODyldInfo::isImportStubCode(Stub, 12));
  EXPECT_FALSE(MachODyldInfo::isImportStubCode(Stub, 16));

  // ldr x16, <literal>; br x16
  EXPECT_TRUE(
      MachODyldInfo::isImportStubCode(code({LoadLiteralX16, BranchX16}), 0));

  // The stubs of older linkers start with a nop.
  const std::string Old = code({Nop, LoadLiteralX16, BranchX16});
  EXPECT_TRUE(MachODyldInfo::isImportStubCode(Old, 0));
  EXPECT_TRUE(MachODyldInfo::isImportStubCode(Old, 4));
  EXPECT_FALSE(MachODyldInfo::isImportStubCode(code({Nop, Nop, AdrpX16}), 0));
  EXPECT_FALSE(MachODyldInfo::isImportStubCode(code({Nop}), 0));

  // Another register.
  EXPECT_FALSE(
      MachODyldInfo::isImportStubCode(code({AdrpX17, LoadX16, BranchX16}), 0));
}

} // namespace
