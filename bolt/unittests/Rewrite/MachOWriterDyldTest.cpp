//===- bolt/unittests/Rewrite/MachOWriterDyldTest.cpp ---------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Tests of what MachOWriterDyld accepts and reports of the metadata that dyld
// reads: the chained fixups, to which it adds segments, the rebase and bind
// opcodes and the exported symbols. For images of two linkers the sites and
// targets are compared with what llvm::object or a decoder in this file
// reads. The forms that only some linkers write, and what has to be rejected,
// are opcodes and tries that the tests write out. The reader of the rebase
// and bind opcodes is MachODyldInfo::forEachFixup(), which has its own tests:
// here are the sites and targets that the writer makes of its pointers, and
// what the writer rejects of them.
//
//===----------------------------------------------------------------------===//

#include "../../lib/Rewrite/MachOWriterDyld.h"
#include "MachOTestUtils.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/BinaryFormat/MachO.h"
#include "llvm/Object/MachO.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/LEB128.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Testing/Support/Error.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

using namespace llvm;
using namespace llvm::bolt::machotest;
using namespace llvm::bolt::macho_writer;
using namespace llvm::support::endian;
using ::testing::ElementsAre;
using ::testing::ElementsAreArray;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::UnorderedElementsAre;
using ::testing::UnorderedElementsAreArray;

// The streams of LC_DYLD_INFO_ONLY by the names that collectDyldInfo() has
// for them: the offsets of the fields of the load command.
static constexpr uint32_t RebaseKind =
    offsetof(MachO::dyld_info_command, rebase_off);
static constexpr uint32_t BindKind =
    offsetof(MachO::dyld_info_command, bind_off);
static constexpr uint32_t WeakBindKind =
    offsetof(MachO::dyld_info_command, weak_bind_off);
static constexpr uint32_t LazyBindKind =
    offsetof(MachO::dyld_info_command, lazy_bind_off);
static constexpr uint32_t ExportKind =
    offsetof(MachO::dyld_info_command, export_off);

static const char *const ChainedFixtures[] = {"lld-arm64-exe.yaml",
                                              "apple-ld-arm64-exe.yaml"};
static const char *const ClassicFixtures[] = {
    "apple-ld-arm64-exe-dyld-info.yaml", "lld-arm64-dylib.yaml"};

//===----------------------------------------------------------------------===//
// Images and calls
//===----------------------------------------------------------------------===//

namespace {

/// The input of the functions for an image: its bytes, the extents of its
/// segments in the order of the load commands, and the address of its header.
struct ImageInput {
  std::string File;
  std::vector<SegmentInfo> Segments;
  uint64_t Base;
};

/// The result of rewriteChainedFixups() and the references it added.
struct RewrittenFixups {
  std::string Blob;
  DyldReferences Refs;
};

/// The result of collectExportTrie() and the targets it added.
struct TrieUse {
  uint32_t Length = 0;
  std::vector<uint64_t> Targets;
};

} // namespace

static ImageInput inputOf(const TestImage &Image) {
  ImageInput Input{Image.data().str(), {}, Image.imageBase()};
  for (const Segment &S : Image.segments())
    Input.Segments.push_back(
        {S.Cmd.vmaddr, S.Cmd.vmsize, S.Cmd.fileoff, S.Cmd.filesize});
  return Input;
}

/// An image for opcodes and tries that a test writes out. __TEXT is 0x100
/// bytes at the address 0x1000. __DATA follows with 0x40 bytes of the file,
/// which are eight pointers, and 0x20 bytes of zero-fill. __LINKEDIT starts
/// where __DATA ends. The byte at the offset X of the file is at the address
/// 0x1000 + X in both segments. The functions take the extents as they are:
/// none has to be a page.
static ImageInput smallImage() {
  return {std::string(0x160, '\0'),
          {{0x1000, 0x100, 0x000, 0x100},  // __TEXT
           {0x1100, 0x060, 0x100, 0x040},  // __DATA
           {0x1160, 0x020, 0x140, 0x020}}, // __LINKEDIT
          0x1000};
}

/// Call \p Collect with references that have entries already and return the
/// entries it added. The functions only add to the references they are
/// given, and add nothing when they fail.
template <typename CollectT>
static Expected<DyldReferences> addedReferences(CollectT Collect) {
  const DyldReferences Earlier = {{0x11, 0x22}, {0x33}};
  DyldReferences Refs = Earlier;
  if (Error E = Collect(Refs)) {
    EXPECT_EQ(Refs.Sites, Earlier.Sites);
    EXPECT_EQ(Refs.Targets, Earlier.Targets);
    return std::move(E);
  }
  DyldReferences Added;
  auto Split = [](const std::vector<uint64_t> &All,
                  const std::vector<uint64_t> &Before,
                  std::vector<uint64_t> &After) {
    ASSERT_GE(All.size(), Before.size());
    EXPECT_THAT(ArrayRef(All).take_front(Before.size()),
                ElementsAreArray(Before));
    After.assign(All.begin() + Before.size(), All.end());
  };
  Split(Refs.Sites, Earlier.Sites, Added.Sites);
  Split(Refs.Targets, Earlier.Targets, Added.Targets);
  return Added;
}

static Expected<RewrittenFixups>
rewriteFixups(const ImageInput &Image, StringRef Blob, uint32_t AddedSegments) {
  RewrittenFixups Result;
  Expected<DyldReferences> Refs =
      addedReferences([&](DyldReferences &Out) -> Error {
        Expected<std::string> NewBlob = rewriteChainedFixups(
            Blob, Image.File, Image.Segments, Image.Base, AddedSegments, Out);
        if (!NewBlob)
          return NewBlob.takeError();
        Result.Blob = std::move(*NewBlob);
        return Error::success();
      });
  if (!Refs)
    return Refs.takeError();
  Result.Refs = std::move(*Refs);
  return Result;
}

static Expected<DyldReferences> collectOpcodes(const ImageInput &Image,
                                               uint32_t Kind,
                                               ArrayRef<uint8_t> Opcodes) {
  return addedReferences([&](DyldReferences &Out) {
    return collectDyldInfo(Kind, toStringRef(Opcodes), Image.File,
                           Image.Segments, Image.Base, Out);
  });
}

static Expected<TrieUse> collectExports(const ImageInput &Image,
                                        ArrayRef<uint8_t> Trie) {
  TrieUse Use;
  Expected<DyldReferences> Refs =
      addedReferences([&](DyldReferences &Out) -> Error {
        Expected<uint32_t> Length = collectExportTrie(
            toStringRef(Trie), Image.File, Image.Segments, Image.Base, Out);
        if (!Length)
          return Length.takeError();
        Use.Length = *Length;
        return Error::success();
      });
  if (!Refs)
    return Refs.takeError();
  // A trie names addresses; dyld writes no pointer for it.
  EXPECT_THAT(Refs->Sites, IsEmpty());
  Use.Targets = std::move(Refs->Targets);
  return Use;
}

/// The bytes of \p Parts in a row.
static std::vector<uint8_t>
bytes(std::initializer_list<std::vector<uint8_t>> Parts) {
  std::vector<uint8_t> Bytes;
  for (const std::vector<uint8_t> &Part : Parts)
    Bytes.insert(Bytes.end(), Part.begin(), Part.end());
  return Bytes;
}

/// \p Value as a ULEB128 number. Linkers write a negative number as its
/// two's complement of 64 bits, which takes ten bytes.
static std::vector<uint8_t> uleb(uint64_t Value) {
  uint8_t Bytes[10];
  return std::vector<uint8_t>(Bytes, Bytes + encodeULEB128(Value, Bytes));
}

//===----------------------------------------------------------------------===//
// Chained fixups
//===----------------------------------------------------------------------===//

namespace {

/// The contents of LC_DYLD_CHAINED_FIXUPS and what its chains lead to in the
/// segments.
struct FixupsContents {
  MachO::dyld_chained_fixups_header Header;
  /// seg_info_offset of each entry of the table of segments.
  std::vector<uint32_t> SegInfoOffsets;
  /// Bytes of the dyld_chained_starts_in_segment of each segment; empty for
  /// a segment without one.
  std::vector<std::string> SegInfos;
  /// pointer_format of the segments.
  uint16_t PointerFormat = 0;
  /// Bytes of the imports table.
  std::string Imports;
  /// Name of each import.
  std::vector<std::string> Names;
  /// Offset and size of the header, the table of segments, the record of
  /// each segment, the imports and their names.
  std::vector<std::pair<uint64_t, uint64_t>> Parts;
  /// File offset of each pointer, in the order of the chains.
  std::vector<uint64_t> Sites;
  /// File offset of each pointer that is rebased and the address it points
  /// to.
  std::vector<uint64_t> RebasedSites;
  std::vector<uint64_t> Targets;
  /// One line for each pointer: its file offset and the import it is bound
  /// to or the address it is rebased to.
  std::vector<std::string> Fixups;
};

} // namespace

static bool isInside(uint64_t Offset, uint64_t Size, uint64_t Limit) {
  return Offset <= Limit && Size <= Limit - Offset;
}

/// Decode \p Blob, the contents of LC_DYLD_CHAINED_FIXUPS of an image with
/// \p Segments, from the format, and follow its chains through \p File.
/// Reads the pointer formats DYLD_CHAINED_PTR_64 and
/// DYLD_CHAINED_PTR_64_OFFSET.
static void decodeFixups(StringRef Blob, StringRef File,
                         ArrayRef<SegmentInfo> Segments, uint64_t ImageBase,
                         FixupsContents &C) {
  // The header: seven fields of 32 bits.
  MachO::dyld_chained_fixups_header &H = C.Header;
  ASSERT_GE(Blob.size(), sizeof(H));
  H.fixups_version = read32le(Blob.data());
  H.starts_offset = read32le(Blob.data() + 4);
  H.imports_offset = read32le(Blob.data() + 8);
  H.symbols_offset = read32le(Blob.data() + 12);
  H.imports_count = read32le(Blob.data() + 16);
  H.imports_format = read32le(Blob.data() + 20);
  H.symbols_format = read32le(Blob.data() + 24);
  C.Parts.push_back({0, sizeof(H)});
  ASSERT_EQ(H.symbols_format, MachO::DYLD_CHAINED_SYMBOL_UNCOMPRESSED);

  // An import is 32 bits: the ordinal of its library in the low 8, a flag,
  // and the offset of its name in the upper 23. An addend of 32 bits follows
  // in the format DYLD_CHAINED_IMPORT_ADDEND.
  ASSERT_TRUE(H.imports_format == MachO::DYLD_CHAINED_IMPORT ||
              H.imports_format == MachO::DYLD_CHAINED_IMPORT_ADDEND);
  const unsigned EntrySize =
      H.imports_format == MachO::DYLD_CHAINED_IMPORT ? 4 : 8;
  const uint64_t ImportsSize = uint64_t(H.imports_count) * EntrySize;
  ASSERT_TRUE(isInside(H.imports_offset, ImportsSize, Blob.size()));
  C.Imports = Blob.substr(H.imports_offset, ImportsSize).str();
  C.Parts.push_back({H.imports_offset, ImportsSize});
  ASSERT_LE(H.symbols_offset, Blob.size());
  const StringRef Strings = Blob.substr(H.symbols_offset);
  uint64_t StringsSize = 0;
  for (uint32_t I = 0; I != H.imports_count; ++I) {
    const uint32_t Name = read32le(C.Imports.data() + I * EntrySize) >> 9;
    const size_t End =
        Name < Strings.size() ? Strings.find('\0', Name) : StringRef::npos;
    ASSERT_NE(End, StringRef::npos) << "name of import " << I;
    C.Names.push_back(Strings.slice(Name, End).str());
    StringsSize = std::max<uint64_t>(StringsSize, End + 1);
  }
  C.Parts.push_back({H.symbols_offset, StringsSize});

  // The table of segments: their number and for each one the offset of its
  // record from the start of the table, 0 for a segment without fixups.
  ASSERT_TRUE(isInside(H.starts_offset, 4, Blob.size()));
  const uint32_t Count = read32le(Blob.data() + H.starts_offset);
  ASSERT_EQ(Count, Segments.size());
  const uint64_t TableSize = 4 + 4 * uint64_t(Count);
  ASSERT_TRUE(isInside(H.starts_offset, TableSize, Blob.size()));
  C.Parts.push_back({H.starts_offset, TableSize});
  for (uint32_t I = 0; I != Count; ++I) {
    SCOPED_TRACE("segment " + Twine(I));
    const uint32_t Offset = read32le(Blob.data() + H.starts_offset + 4 + 4 * I);
    C.SegInfoOffsets.push_back(Offset);
    C.SegInfos.emplace_back();
    if (!Offset)
      continue;

    // The record of a segment: size (32 bits), page_size (16),
    // pointer_format (16), segment_offset (64), max_valid_pointer (32),
    // page_count (16), and for each page the offset of its first pointer
    // (16).
    const uint64_t Position = uint64_t(H.starts_offset) + Offset;
    ASSERT_TRUE(isInside(Position, 22, Blob.size()));
    const char *Record = Blob.data() + Position;
    const uint32_t Size = read32le(Record);
    const uint16_t PageSize = read16le(Record + 4);
    const uint16_t Format = read16le(Record + 6);
    const uint16_t PageCount = read16le(Record + 20);
    ASSERT_GE(Size, 22 + 2u * PageCount);
    ASSERT_TRUE(isInside(Position, Size, Blob.size()));
    C.SegInfos.back() = Blob.substr(Position, Size).str();
    C.Parts.push_back({Position, Size});
    ASSERT_TRUE(Format == MachO::DYLD_CHAINED_PTR_64 ||
                Format == MachO::DYLD_CHAINED_PTR_64_OFFSET);
    C.PointerFormat = Format;
    const SegmentInfo &S = Segments[I];
    EXPECT_EQ(read64le(Record + 8), S.VMAddr - ImageBase);

    for (unsigned Page = 0; Page != PageCount; ++Page) {
      const uint16_t Start = read16le(Record + 22 + 2 * Page);
      if (Start == MachO::DYLD_CHAINED_PTR_START_NONE)
        continue;
      // A pointer of both formats: bit 63 distinguishes a bind from a rebase,
      // and bits 51 to 62 are the distance to the next pointer of the page in
      // units of 4 bytes, 0 in the last one. A bind has the index of its
      // import in the low 24 bits. A rebase has its target in the low 36:
      // an address, or in DYLD_CHAINED_PTR_64_OFFSET an offset from the start
      // of the image.
      for (uint64_t At = uint64_t(Page) * PageSize + Start;;) {
        ASSERT_TRUE(isInside(At, 8, S.FileSize));
        const uint64_t Site = S.FileOff + At;
        ASSERT_TRUE(isInside(Site, 8, File.size()));
        const uint64_t Raw = read64le(File.data() + Site);
        C.Sites.push_back(Site);
        if (Raw >> 63) {
          const uint32_t Import = Raw & 0xffffff;
          ASSERT_LT(Import, C.Names.size());
          C.Fixups.push_back(
              formatv("{0:x} bind {1}", Site, C.Names[Import]).str());
        } else {
          uint64_t Target = Raw & maskTrailingOnes<uint64_t>(36);
          if (Format == MachO::DYLD_CHAINED_PTR_64_OFFSET)
            Target += ImageBase;
          C.RebasedSites.push_back(Site);
          C.Targets.push_back(Target);
          C.Fixups.push_back(formatv("{0:x} rebase {1:x}", Site, Target).str());
        }
        const uint64_t Next = (Raw >> 51) & 0xfff;
        if (!Next)
          break;
        At += 4 * Next;
      }
    }
  }
}

/// Make the pointer of a chain at \p Site of \p File a rebase: bit 63 clear,
/// \p High8 in the bits 36 to 43 and \p Target in the low 36 bits. The
/// pointer keeps its distance to the next one.
static void setChainedRebase(std::string &File, uint64_t Site, uint64_t Target,
                             uint8_t High8 = 0) {
  const uint64_t Next = read64le(&File[Site]) & (uint64_t(0xfff) << 51);
  write64le(&File[Site], Next | uint64_t(High8) << 36 | Target);
}

// Without a new segment the fixups stay as they are. The sites are the
// pointers of the chains, the targets what the rebased ones point to: the
// fixture of ld64.lld rebases 4 of its 7 pointers to strings in __TEXT, the
// one of Apple's ld binds all 15.
TEST(MachOWriterDyld, ChainedFixupsOfTheInput) {
  struct {
    const char *Fixture;
    size_t NumSites;
    size_t NumTargets;
  } Cases[] = {{"lld-arm64-exe.yaml", 7, 4},
               {"apple-ld-arm64-exe.yaml", 15, 0}};
  for (const auto &Case : Cases) {
    SCOPED_TRACE(Case.Fixture);
    std::unique_ptr<TestImage> Image = loadFixture(Case.Fixture);
    ASSERT_TRUE(Image);
    const ImageInput Input = inputOf(*Image);
    const StringRef Blob = Image->linkEditBytes(MachO::LC_DYLD_CHAINED_FIXUPS);
    FixupsContents Old;
    ASSERT_NO_FATAL_FAILURE(
        decodeFixups(Blob, Input.File, Input.Segments, Input.Base, Old));
    ASSERT_EQ(Old.Sites.size(), Case.NumSites);
    ASSERT_EQ(Old.Targets.size(), Case.NumTargets);

    Expected<RewrittenFixups> Same = rewriteFixups(Input, Blob, 0);
    ASSERT_THAT_EXPECTED(Same, Succeeded());
    EXPECT_EQ(toHex(Same->Blob), toHex(Blob));
    EXPECT_EQ(Same->Refs.Sites, Old.Sites);
    EXPECT_EQ(Same->Refs.Targets, Old.Targets);
  }
}

// With new segments before __LINKEDIT the table of segments gets an
// entry for each of them. What follows the table moves when the entries need
// more room than the linker left unused.
TEST(MachOWriterDyld, ChainedFixupsWithNewSegments) {
  struct {
    const char *Fixture;
    uint32_t Added;
    uint64_t Growth;
  } Cases[] = {
      // ld64.lld puts the record of the first segment right after the
      // table.
      {"lld-arm64-exe.yaml", 1, 8},
      {"lld-arm64-exe.yaml", 3, 16},
      // Apple's ld leaves four bytes unused there: room for one entry.
      {"apple-ld-arm64-exe.yaml", 1, 0},
      {"apple-ld-arm64-exe.yaml", 3, 8},
  };
  for (const auto &Case : Cases) {
    SCOPED_TRACE(Twine(Case.Fixture) + ", new segments: " + Twine(Case.Added));
    std::unique_ptr<TestImage> Image = loadFixture(Case.Fixture);
    ASSERT_TRUE(Image);
    const ImageInput Input = inputOf(*Image);
    const StringRef Blob = Image->linkEditBytes(MachO::LC_DYLD_CHAINED_FIXUPS);
    FixupsContents Old;
    ASSERT_NO_FATAL_FAILURE(
        decodeFixups(Blob, Input.File, Input.Segments, Input.Base, Old));

    Expected<RewrittenFixups> Rewritten =
        rewriteFixups(Input, Blob, Case.Added);
    ASSERT_THAT_EXPECTED(Rewritten, Succeeded());
    ASSERT_EQ(Rewritten->Blob.size(), Blob.size() + Case.Growth);

    // Decode what was returned for the segments of the output: those of the
    // input, the new ones, __LINKEDIT.
    std::vector<SegmentInfo> Segments = Input.Segments;
    Segments.insert(Segments.end() - 1, Case.Added, SegmentInfo{});
    FixupsContents New;
    ASSERT_NO_FATAL_FAILURE(
        decodeFixups(Rewritten->Blob, Input.File, Segments, Input.Base, New));
    EXPECT_EQ(New.Header.fixups_version, Old.Header.fixups_version);
    EXPECT_EQ(New.Header.starts_offset, Old.Header.starts_offset);
    EXPECT_EQ(New.Header.imports_count, Old.Header.imports_count);
    EXPECT_EQ(New.Header.imports_format, Old.Header.imports_format);
    EXPECT_EQ(New.Header.symbols_format, Old.Header.symbols_format);

    // The table leads to the record of each segment of the input again. A
    // new segment has no record, and neither has __LINKEDIT.
    const size_t NumOld = Input.Segments.size() - 1;
    for (size_t I = 0, E = Segments.size(); I != E; ++I) {
      SCOPED_TRACE("segment " + Twine(I));
      if (I >= NumOld) {
        EXPECT_EQ(New.SegInfoOffsets[I], 0u);
        continue;
      }
      EXPECT_EQ(toHex(New.SegInfos[I]), toHex(Old.SegInfos[I]));
      EXPECT_EQ((New.Header.starts_offset + New.SegInfoOffsets[I]) % 8, 0u);
    }
    EXPECT_EQ(toHex(New.Imports), toHex(Old.Imports));
    EXPECT_EQ(New.Names, Old.Names);
    EXPECT_EQ(New.Fixups, Old.Fixups);

    llvm::sort(New.Parts);
    for (size_t I = 0, E = New.Parts.size(); I != E; ++I)
      EXPECT_LE(New.Parts[I].first + New.Parts[I].second,
                I + 1 == E ? Rewritten->Blob.size() : New.Parts[I + 1].first)
          << "the part at " << New.Parts[I].first << " overlaps what follows";

    EXPECT_EQ(Rewritten->Refs.Sites, Old.Sites);
    EXPECT_EQ(Rewritten->Refs.Targets, Old.Targets);
  }
}

// A rebased pointer in the format DYLD_CHAINED_PTR_64_OFFSET holds an offset
// from the start of the image, where DYLD_CHAINED_PTR_64 holds an address.
// The fixture of Apple's ld has the format but rebases no pointer: here its
// last pointer is made one that points to __text.
TEST(MachOWriterDyld, ChainedRebaseFromTheStartOfTheImage) {
  std::unique_ptr<TestImage> Image = loadFixture("apple-ld-arm64-exe.yaml");
  ASSERT_TRUE(Image);
  ImageInput Input = inputOf(*Image);
  const StringRef Blob = Image->linkEditBytes(MachO::LC_DYLD_CHAINED_FIXUPS);
  FixupsContents Old;
  ASSERT_NO_FATAL_FAILURE(
      decodeFixups(Blob, Input.File, Input.Segments, Input.Base, Old));
  ASSERT_EQ(Old.PointerFormat, MachO::DYLD_CHAINED_PTR_64_OFFSET);
  ASSERT_FALSE(Old.Sites.empty());
  const MachO::section_64 *Text = Image->findSection("__TEXT", "__text");
  ASSERT_TRUE(Text);

  setChainedRebase(Input.File, Old.Sites.back(), Text->addr - Input.Base);
  Expected<RewrittenFixups> Rewritten = rewriteFixups(Input, Blob, 0);
  ASSERT_THAT_EXPECTED(Rewritten, Succeeded());
  EXPECT_EQ(Rewritten->Refs.Sites, Old.Sites);
  EXPECT_THAT(Rewritten->Refs.Targets, ElementsAre(Text->addr));
}

// The bits 36 to 43 of a rebased pointer are the top byte of the pointer that
// dyld writes, a tag, and no part of the address it points to.
TEST(MachOWriterDyld, ChainedRebaseWithATag) {
  std::unique_ptr<TestImage> Image = loadFixture("lld-arm64-exe.yaml");
  ASSERT_TRUE(Image);
  ImageInput Input = inputOf(*Image);
  const StringRef Blob = Image->linkEditBytes(MachO::LC_DYLD_CHAINED_FIXUPS);
  FixupsContents Old;
  ASSERT_NO_FATAL_FAILURE(
      decodeFixups(Blob, Input.File, Input.Segments, Input.Base, Old));
  ASSERT_EQ(Old.PointerFormat, MachO::DYLD_CHAINED_PTR_64);
  ASSERT_FALSE(Old.Targets.empty());

  setChainedRebase(Input.File, Old.RebasedSites.front(), Old.Targets.front(),
                   0x80);
  Expected<RewrittenFixups> Rewritten = rewriteFixups(Input, Blob, 0);
  ASSERT_THAT_EXPECTED(Rewritten, Succeeded());
  EXPECT_EQ(Rewritten->Refs.Sites, Old.Sites);
  EXPECT_EQ(Rewritten->Refs.Targets, Old.Targets);
}

// The imports of both linkers have no addend or one of 32 bits. The format
// with addends of 64 bits is rejected.
TEST(MachOWriterDyld, ChainedImportsWith64BitAddends) {
  const size_t Format =
      offsetof(MachO::dyld_chained_fixups_header, imports_format);
  for (StringRef Name : ChainedFixtures) {
    SCOPED_TRACE(Name);
    std::unique_ptr<TestImage> Image = loadFixture(Name);
    ASSERT_TRUE(Image);
    const ImageInput Input = inputOf(*Image);
    std::string Blob =
        Image->linkEditBytes(MachO::LC_DYLD_CHAINED_FIXUPS).str();
    ASSERT_GE(Blob.size(), sizeof(MachO::dyld_chained_fixups_header));
    ASSERT_EQ(read32le(&Blob[Format]), MachO::DYLD_CHAINED_IMPORT);
    EXPECT_THAT_EXPECTED(rewriteFixups(Input, Blob, 1), Succeeded());

    write32le(&Blob[Format], MachO::DYLD_CHAINED_IMPORT_ADDEND64);
    EXPECT_THAT_EXPECTED(
        rewriteFixups(Input, Blob, 1),
        FailedWithMessage(HasSubstr(
            "chained imports with 64-bit addends are not supported")));
  }
}

//===----------------------------------------------------------------------===//
// Rebase and bind opcodes
//===----------------------------------------------------------------------===//

/// File offsets of the pointers that a table of llvm::object lists, in the
/// order of the opcodes.
template <typename TableT>
static std::vector<uint64_t> fileOffsetsOf(const TestImage &Image,
                                           TableT Table) {
  std::vector<uint64_t> Offsets;
  for (const auto &Entry : Table)
    Offsets.push_back(Image.segments()[Entry.segmentIndex()].Cmd.fileoff +
                      Entry.segmentOffset());
  return Offsets;
}

// llvm::object reads the opcodes of the four streams of both fixtures: its
// tables show which pointers the opcodes name. What a rebased pointer points
// to is the value it has in the file.
TEST(MachOWriterDyld, RebaseOpcodesOfLinkers) {
  for (StringRef Name : ClassicFixtures) {
    SCOPED_TRACE(Name);
    std::unique_ptr<TestImage> Image = loadFixture(Name);
    ASSERT_TRUE(Image);
    const ImageInput Input = inputOf(*Image);
    object::MachOObjectFile &Obj = Image->object();
    Error Err = Error::success();
    const std::vector<uint64_t> Sites =
        fileOffsetsOf(*Image, Obj.rebaseTable(Err));
    ASSERT_THAT_ERROR(std::move(Err), Succeeded());
    ASSERT_FALSE(Sites.empty());
    // Every one of these pointers points into a segment before
    // __LINKEDIT, which makes its value a target.
    std::vector<uint64_t> Targets;
    for (uint64_t Site : Sites) {
      Targets.push_back(read64le(&Input.File[Site]));
      ASSERT_GE(Targets.back(), Input.Base);
      ASSERT_LT(Targets.back(), Input.Segments.back().VMAddr);
    }

    Expected<DyldReferences> Refs =
        collectOpcodes(Input, RebaseKind, Obj.getDyldInfoRebaseOpcodes());
    ASSERT_THAT_EXPECTED(Refs, Succeeded());
    EXPECT_EQ(Refs->Sites, Sites);
    EXPECT_EQ(Refs->Targets, Targets);
  }
}

/// Compare the sites that collectDyldInfo() reports for the stream \p Kind
/// of the two fixtures with the pointers of the table of llvm::object. A
/// bind names a symbol and no address of the image: it has no target.
static void
checkBindsOfLinkers(uint32_t Kind,
                    ArrayRef<uint8_t> (object::MachOObjectFile::*Opcodes)()
                        const,
                    iterator_range<object::bind_iterator> (
                        object::MachOObjectFile::*Table)(Error &)) {
  for (StringRef Name : ClassicFixtures) {
    SCOPED_TRACE(Name);
    std::unique_ptr<TestImage> Image = loadFixture(Name);
    ASSERT_TRUE(Image);
    object::MachOObjectFile &Obj = Image->object();
    Error Err = Error::success();
    const std::vector<uint64_t> Sites =
        fileOffsetsOf(*Image, (Obj.*Table)(Err));
    ASSERT_THAT_ERROR(std::move(Err), Succeeded());
    ASSERT_FALSE(Sites.empty());

    Expected<DyldReferences> Refs =
        collectOpcodes(inputOf(*Image), Kind, (Obj.*Opcodes)());
    ASSERT_THAT_EXPECTED(Refs, Succeeded());
    EXPECT_EQ(Refs->Sites, Sites);
    EXPECT_THAT(Refs->Targets, IsEmpty());
  }
}

// The binds of Apple's ld are not in address order: its
// opcodes go back to a pointer with BIND_OPCODE_ADD_ADDR_ULEB and a number
// that wraps around.
TEST(MachOWriterDyld, BindOpcodesOfLinkers) {
  checkBindsOfLinkers(BindKind,
                      &object::MachOObjectFile::getDyldInfoBindOpcodes,
                      &object::MachOObjectFile::bindTable);
}

TEST(MachOWriterDyld, WeakBindOpcodesOfLinkers) {
  checkBindsOfLinkers(WeakBindKind,
                      &object::MachOObjectFile::getDyldInfoWeakBindOpcodes,
                      &object::MachOObjectFile::weakBindTable);
}

TEST(MachOWriterDyld, LazyBindOpcodesOfLinkers) {
  checkBindsOfLinkers(LazyBindKind,
                      &object::MachOObjectFile::getDyldInfoLazyBindOpcodes,
                      &object::MachOObjectFile::lazyBindTable);
}

/// Return what collectDyldInfo() reports for a rebase of the first pointer of
/// __DATA of \p Image, a small image, when the pointer holds \p Value.
static Expected<DyldReferences> rebaseOfValue(ImageInput Image,
                                              uint64_t Value) {
  using namespace MachO;
  write64le(&Image.File[0x100], Value);
  return collectOpcodes(Image, RebaseKind,
                        {REBASE_OPCODE_SET_TYPE_IMM | REBASE_TYPE_POINTER,
                         REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 1, 0x00,
                         REBASE_OPCODE_DO_REBASE_IMM_TIMES | 1,
                         REBASE_OPCODE_DONE});
}

// The top byte of a rebased pointer can be a tag. The address the pointer
// points to is in the 56 bits below it.
TEST(MachOWriterDyld, RebaseWithATag) {
  const ImageInput Image = smallImage();
  const uint64_t Tag = uint64_t(0x80) << 56;
  Expected<DyldReferences> Refs = rebaseOfValue(Image, Tag | 0x1010);
  ASSERT_THAT_EXPECTED(Refs, Succeeded());
  EXPECT_THAT(Refs->Sites, ElementsAre(0x100));
  EXPECT_THAT(Refs->Targets, ElementsAre(0x1010));

  // The message has the address without the tag.
  EXPECT_THAT_EXPECTED(
      rebaseOfValue(Image, Tag | 0x1161),
      FailedWithMessage(HasSubstr(
          "rebase at file offset 0x100 targets __LINKEDIT at 0x1161")));

  // In an image that reaches up to 2^56 the top byte is a part of the
  // addresses.
  ImageInput High = smallImage();
  High.Segments.back().VMAddr = uint64_t(1) << 56;
  Refs = rebaseOfValue(High, 0x1010);
  ASSERT_THAT_EXPECTED(Refs, Succeeded());
  EXPECT_THAT(Refs->Targets, ElementsAre(0x1010));
  EXPECT_THAT_EXPECTED(rebaseOfValue(High, Tag | 0x1010),
                       FailedWithMessage(HasSubstr(
                           "has a tagged target in a high-address image")));
}

//===----------------------------------------------------------------------===//
// Exported symbols
//===----------------------------------------------------------------------===//

/// The end of the last node of \p Trie, a trie of a linker that llvm::object
/// has read. Each node is read from the format: the size of its terminal,
/// the terminal, the number of its edges and for each edge a name and the
/// offset of a node.
static uint64_t endOfLastNode(ArrayRef<uint8_t> Trie) {
  const StringRef Bytes = toStringRef(Trie);
  uint64_t End = 0;
  std::vector<uint64_t> Nodes = {0};
  for (size_t I = 0; I != Nodes.size(); ++I) {
    StringRef In = Bytes.substr(Nodes[I]);
    auto Number = [&In] {
      unsigned Size = 0;
      const uint64_t Value =
          decodeULEB128(In.bytes_begin(), &Size, In.bytes_end());
      In = In.substr(Size);
      return Value;
    };
    In = In.substr(Number());
    unsigned Edges = In.empty() ? 0 : In.bytes_begin()[0];
    In = In.substr(1);
    for (; Edges; --Edges) {
      In = In.substr(In.find('\0')).substr(1);
      Nodes.push_back(Number());
    }
    End = std::max<uint64_t>(End, Bytes.size() - In.size());
  }
  return End;
}

/// A trie with one symbol, "e", at \p Offset from the start of the image.
static std::vector<uint8_t> oneExport(uint64_t Offset) {
  const std::vector<uint8_t> Value = uleb(Offset);
  return bytes({{0x00, 0x01, 'e', 0x00, 0x05, uint8_t(1 + Value.size()), 0x00},
                Value,
                {0x00}});
}

// The targets are the addresses of the symbols that llvm::object lists; all
// symbols of the fixtures are regular ones. The length in use ends at the
// last node, before the padding that every fixture has. The tries of
// Apple's ld have edges to nodes before their parents and zero bytes
// between nodes.
TEST(MachOWriterDyld, ExportsOfLinkers) {
  for (StringRef Name :
       {"lld-arm64-exe.yaml", "apple-ld-arm64-exe.yaml",
        "apple-ld-arm64-exe-dyld-info.yaml", "lld-arm64-dylib.yaml"}) {
    SCOPED_TRACE(Name);
    std::unique_ptr<TestImage> Image = loadFixture(Name);
    ASSERT_TRUE(Image);
    const ImageInput Input = inputOf(*Image);
    object::MachOObjectFile &Obj = Image->object();
    const ArrayRef<uint8_t> Trie =
        Image->findCommand(MachO::LC_DYLD_EXPORTS_TRIE)
            ? Obj.getDyldExportsTrie()
            : Obj.getDyldInfoExportsTrie();
    std::vector<uint64_t> Addresses;
    Error Err = Error::success();
    for (const object::ExportEntry &Entry : Obj.exports(Err)) {
      EXPECT_EQ(Entry.flags() & ~MachO::EXPORT_SYMBOL_FLAGS_WEAK_DEFINITION, 0u)
          << Entry.name();
      Addresses.push_back(Input.Base + Entry.address());
    }
    ASSERT_THAT_ERROR(std::move(Err), Succeeded());
    ASSERT_FALSE(Addresses.empty());

    Expected<TrieUse> Use = collectExports(Input, Trie);
    ASSERT_THAT_EXPECTED(Use, Succeeded());
    EXPECT_THAT(Use->Targets, UnorderedElementsAreArray(Addresses));
    EXPECT_EQ(Use->Length, endOfLastNode(Trie));
    EXPECT_LT(Use->Length, Trie.size());

    // collectDyldInfo() takes the trie as the fifth stream.
    Expected<DyldReferences> Refs = collectOpcodes(Input, ExportKind, Trie);
    ASSERT_THAT_EXPECTED(Refs, Succeeded());
    EXPECT_THAT(Refs->Sites, IsEmpty());
    EXPECT_EQ(Refs->Targets, Use->Targets);
  }
}

// Apple's classic linker (ld64) can put the terminal of a symbol whose name
// is the start of other names after an edge without a label. "a" and "ab" in
// two forms: the edge next to that of "b", and the node after the edge as the
// parent of "b".
TEST(MachOWriterDyld, ExportAfterAnEdgeWithoutLabel) {
  const ImageInput Image = smallImage();
  const std::vector<uint8_t> Sibling = {
      0x00, 0x01, 'a',  0x00, 0x05,             //  0: "a" at 5
      0x00, 0x02, 'b',  0x00, 0x0c, 0x00, 0x10, //  5: "ab" at 12, "a" at 16
      0x02, 0x00, 0x04, 0x00,                   // 12: "ab" is at offset 4
      0x02, 0x00, 0x00, 0x00,                   // 16: "a" is at offset 0
  };
  const std::vector<uint8_t> Parent = {
      0x00, 0x01, 'a',  0x00, 0x05,             //  0: "a" at 5
      0x00, 0x01, 0x00, 0x09,                   //  5: "a" at 9
      0x02, 0x00, 0x00, 0x01, 'b',  0x00, 0x10, //  9: at offset 0; "ab" at 16
      0x02, 0x00, 0x04, 0x00,                   // 16: "ab" is at offset 4
  };
  for (const std::vector<uint8_t> &Trie : {Sibling, Parent}) {
    Expected<TrieUse> Use = collectExports(Image, Trie);
    ASSERT_THAT_EXPECTED(Use, Succeeded());
    EXPECT_THAT(Use->Targets, UnorderedElementsAre(0x1000, 0x1004));
    EXPECT_EQ(Use->Length, Trie.size());
  }

  // The edge has to lead to a terminal.
  EXPECT_THAT_EXPECTED(
      collectExports(Image,
                     {0x00, 0x01, 'a', 0x00, 0x05, 0x00, 0x01, 0x00, 0x09, 0x00,
                      0x01, 'b', 0x00, 0x0e, 0x02, 0x00, 0x04, 0x00}),
      FailedWithMessage(
          HasSubstr("empty export edge does not name a terminal")));
  // Its node and the node it comes from cannot both be "a".
  EXPECT_THAT_EXPECTED(
      collectExports(Image, {0x00, 0x01, 'a', 0x00, 0x05, 0x02, 0x00, 0x00,
                             0x01, 0x00, 0x0b, 0x02, 0x00, 0x04, 0x00}),
      FailedWithMessage(HasSubstr("duplicate export name")));
  // The names after it are names of the node it comes from as well: "ab"
  // cannot be after both.
  EXPECT_THAT_EXPECTED(
      collectExports(Image,
                     {0x00, 0x01, 'a',  0x00, 0x05, 0x00, 0x02, 'b',  0x00,
                      0x0c, 0x00, 0x10, 0x02, 0x00, 0x04, 0x00, 0x02, 0x00,
                      0x00, 0x01, 'b',  0x00, 0x17, 0x02, 0x00, 0x00, 0x00}),
      FailedWithMessage(HasSubstr("duplicate export edge")));
}

// strip writes a shorter trie over the old one and leaves the load command
// and the bytes after the new trie as they are. The length in use is what
// the edges lead to.
TEST(MachOWriterDyld, ExportTrieThatStripShortened) {
  const ImageInput Image = smallImage();
  std::vector<uint8_t> Trie = {
      0x00, 0x01, 'x',  0x00, 0x05,             // 0: "x" at 5
      0x02, 0x00, 0x00, 0x00,                   // 5: "x" is at offset 0
      0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, // 9: what strip left
  };
  Expected<TrieUse> Use = collectExports(Image, Trie);
  ASSERT_THAT_EXPECTED(Use, Succeeded());
  EXPECT_THAT(Use->Targets, ElementsAre(0x1000));
  EXPECT_EQ(Use->Length, 9u);

  // An edge to the bytes after makes them a node.
  Trie[4] = 0x09;
  EXPECT_THAT_EXPECTED(
      collectExports(Image, Trie),
      FailedWithMessage(HasSubstr("truncated or overlapping export node")));
}

// Apple's ld writes nodes before their parents.
TEST(MachOWriterDyld, ExportTrieWithBackwardEdges) {
  const ImageInput Image = smallImage();
  std::vector<uint8_t> Trie = {
      0x00, 0x01, '_',  0x00, 0x09, // 0: "_" at 9
      0x02, 0x00, 0x08, 0x00,       // 5: "_a" is at offset 8
      0x00, 0x01, 'a',  0x00, 0x05, // 9: "_a" at 5
  };
  Expected<TrieUse> Use = collectExports(Image, Trie);
  ASSERT_THAT_EXPECTED(Use, Succeeded());
  EXPECT_THAT(Use->Targets, ElementsAre(0x1008));
  EXPECT_EQ(Use->Length, Trie.size());

  // Not into the bytes of another node.
  Trie[13] = 0x03;
  EXPECT_THAT_EXPECTED(
      collectExports(Image, Trie),
      FailedWithMessage(HasSubstr("export edge into another node")));
}

// Apple's ld leaves zero bytes between nodes.
TEST(MachOWriterDyld, ExportTrieWithPadding) {
  const ImageInput Image = smallImage();
  std::vector<uint8_t> Trie = {
      0x00, 0x01, '_',  0x00, 0x08, // 0: "_" at 8
      0x00, 0x00, 0x00,             // 5: padding
      0x02, 0x00, 0x08, 0x00,       // 8: "_" is at offset 8
  };
  Expected<TrieUse> Use = collectExports(Image, Trie);
  ASSERT_THAT_EXPECTED(Use, Succeeded());
  EXPECT_THAT(Use->Targets, ElementsAre(0x1008));
  EXPECT_EQ(Use->Length, Trie.size());

  Trie[6] = 0x01;
  EXPECT_THAT_EXPECTED(
      collectExports(Image, Trie),
      FailedWithMessage(HasSubstr("unreferenced nonzero bytes")));
}

// The values that terminals name: a regular symbol an offset from the start
// of the image; an absolute symbol a number, which is a target if it is an
// address of a segment; a symbol with a resolver the offsets of its stub and
// of the resolver; a symbol of another image nothing in this one.
TEST(MachOWriterDyld, ExportKinds) {
  using namespace MachO;
  const uint8_t Absolute = EXPORT_SYMBOL_FLAGS_KIND_ABSOLUTE;
  const uint8_t Resolver = EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER;
  const std::vector<uint8_t> Trie = {
      0x00, 0x04,                             //  0: four edges:
      'r',  0x00,     0x0e, 'a',  0x00, 0x12, //     "r" at 14, "a" at 18,
      'n',  0x00,     0x17, 'f',  0x00, 0x1d, //     "n" at 23, "f" at 29
      0x02, 0x00,     0x10, 0x00,             // 14: at offset 0x10
      0x03, Absolute, 0x88, 0x20, 0x00,       // 18: the number 0x1008
      0x04, Absolute, 0x80, 0xa0, 0x01, 0x00, // 23: the number 0x5000
      0x03, Resolver, 0x20, 0x30, 0x00, // 29: stub at 0x20, resolver at 0x30
  };
  Expected<TrieUse> Use = collectExports(smallImage(), Trie);
  ASSERT_THAT_EXPECTED(Use, Succeeded());
  EXPECT_THAT(Use->Targets,
              UnorderedElementsAre(0x1010, 0x1008, 0x1020, 0x1030));
  EXPECT_EQ(Use->Length, Trie.size());

  // "x" is the symbol "_y" of the first library, or the symbol of the same
  // name there.
  std::unique_ptr<TestImage> Dylib = loadFixture("lld-arm64-dylib.yaml");
  ASSERT_TRUE(Dylib);
  for (const std::vector<uint8_t> &Reexport :
       {std::vector<uint8_t>{0x00, 0x01, 'x', 0x00, 0x05, 0x05,
                             EXPORT_SYMBOL_FLAGS_REEXPORT, 0x01, '_', 'y', 0x00,
                             0x00},
        std::vector<uint8_t>{0x00, 0x01, 'x', 0x00, 0x05, 0x03,
                             EXPORT_SYMBOL_FLAGS_REEXPORT, 0x01, 0x00, 0x00}}) {
    Use = collectExports(inputOf(*Dylib), Reexport);
    ASSERT_THAT_EXPECTED(Use, Succeeded());
    EXPECT_THAT(Use->Targets, IsEmpty());
    EXPECT_EQ(Use->Length, Reexport.size());
  }
}

//===----------------------------------------------------------------------===//
// Targets
//===----------------------------------------------------------------------===//

// An address of a segment is a target, also where the segment has no bytes
// in the file.
TEST(MachOWriterDyld, TargetInASegment) {
  const ImageInput Image = smallImage();
  // __TEXT, the zero-fill of __DATA and its last byte.
  for (uint64_t Offset : {0x10, 0x148, 0x15f}) {
    SCOPED_TRACE("offset " + Twine::utohexstr(Offset));
    Expected<TrieUse> Use = collectExports(Image, oneExport(Offset));
    ASSERT_THAT_EXPECTED(Use, Succeeded());
    EXPECT_THAT(Use->Targets, ElementsAre(Image.Base + Offset));

    Expected<DyldReferences> Refs = rebaseOfValue(Image, Image.Base + Offset);
    ASSERT_THAT_EXPECTED(Refs, Succeeded());
    EXPECT_THAT(Refs->Sites, ElementsAre(0x100));
    EXPECT_THAT(Refs->Targets, ElementsAre(Image.Base + Offset));
  }
}

// A rebased pointer does not have to point into the image: dyld adds the
// slide to whatever value it has. A symbol has to be in a segment.
TEST(MachOWriterDyld, TargetOutsideOfTheSegments) {
  const ImageInput Image = smallImage();
  // Before the image and after __LINKEDIT.
  for (uint64_t Value : {0x800, 0x2000}) {
    SCOPED_TRACE("value " + Twine::utohexstr(Value));
    Expected<DyldReferences> Refs = rebaseOfValue(Image, Value);
    ASSERT_THAT_EXPECTED(Refs, Succeeded());
    EXPECT_THAT(Refs->Sites, ElementsAre(0x100));
    EXPECT_THAT(Refs->Targets, IsEmpty());
  }
  EXPECT_THAT_EXPECTED(
      collectExports(Image, oneExport(0x1000)),
      FailedWithMessage(HasSubstr(
          "export targets an address outside original segments: 0x2000")));
}

// __LINKEDIT moves when segments are added before it, so nothing may
// point into it. Its first address is accepted as the end of the segment before
// it, if that segment ends there, and is then a target like the
// addresses of that segment.
TEST(MachOWriterDyld, TargetAtTheStartOfLinkEdit) {
  const ImageInput Image = smallImage();
  Expected<TrieUse> Use = collectExports(Image, oneExport(0x160));
  ASSERT_THAT_EXPECTED(Use, Succeeded());
  EXPECT_THAT(Use->Targets, ElementsAre(0x1160));
  Expected<DyldReferences> Refs = rebaseOfValue(Image, 0x1160);
  ASSERT_THAT_EXPECTED(Refs, Succeeded());
  EXPECT_THAT(Refs->Targets, ElementsAre(0x1160));

  // The second byte of __LINKEDIT, and its end.
  EXPECT_THAT_EXPECTED(
      collectExports(Image, oneExport(0x161)),
      FailedWithMessage(HasSubstr("export targets __LINKEDIT at 0x1161")));
  EXPECT_THAT_EXPECTED(
      rebaseOfValue(Image, 0x1161),
      FailedWithMessage(HasSubstr(
          "rebase at file offset 0x100 targets __LINKEDIT at 0x1161")));
  EXPECT_THAT_EXPECTED(
      collectExports(Image, oneExport(0x180)),
      FailedWithMessage(HasSubstr("export targets __LINKEDIT at 0x1180")));

  // __DATA ends 16 bytes before __LINKEDIT.
  ImageInput Apart = smallImage();
  Apart.Segments[1].VMSize = 0x50;
  EXPECT_THAT_EXPECTED(
      collectExports(Apart, oneExport(0x160)),
      FailedWithMessage(HasSubstr("export targets __LINKEDIT at 0x1160")));
  EXPECT_THAT_EXPECTED(
      rebaseOfValue(Apart, 0x1160),
      FailedWithMessage(HasSubstr(
          "rebase at file offset 0x100 targets __LINKEDIT at 0x1160")));

  // The same for a pointer of a chain. __DATA of the fixture ends where its
  // __LINKEDIT starts.
  std::unique_ptr<TestImage> Exe = loadFixture("lld-arm64-exe.yaml");
  ASSERT_TRUE(Exe);
  ImageInput Input = inputOf(*Exe);
  const StringRef Blob = Exe->linkEditBytes(MachO::LC_DYLD_CHAINED_FIXUPS);
  FixupsContents Old;
  ASSERT_NO_FATAL_FAILURE(
      decodeFixups(Blob, Input.File, Input.Segments, Input.Base, Old));
  ASSERT_FALSE(Old.RebasedSites.empty());
  const uint64_t Site = Old.RebasedSites.front();
  const uint64_t LinkEdit = Input.Segments.back().VMAddr;
  setChainedRebase(Input.File, Site, LinkEdit);
  Expected<RewrittenFixups> Rewritten = rewriteFixups(Input, Blob, 0);
  ASSERT_THAT_EXPECTED(Rewritten, Succeeded());
  ASSERT_FALSE(Rewritten->Refs.Targets.empty());
  EXPECT_EQ(Rewritten->Refs.Targets.front(), LinkEdit);
  setChainedRebase(Input.File, Site, LinkEdit + 1);
  EXPECT_THAT_EXPECTED(
      rewriteFixups(Input, Blob, 0),
      FailedWithMessage(HasSubstr(
          "chained rebase at file offset 0x" +
          utohexstr(Site, /*LowerCase=*/true) + " targets __LINKEDIT at 0x" +
          utohexstr(LinkEdit + 1, /*LowerCase=*/true))));
}

//===----------------------------------------------------------------------===//
// Rejected input
//===----------------------------------------------------------------------===//

TEST(MachOWriterDyld, RejectedChainedFixups) {
  using Header = MachO::dyld_chained_fixups_header;
  using Starts = MachO::dyld_chained_starts_in_segment;
  std::unique_ptr<TestImage> Image = loadFixture("lld-arm64-exe.yaml");
  ASSERT_TRUE(Image);
  const ImageInput Input = inputOf(*Image);
  const std::string Blob =
      Image->linkEditBytes(MachO::LC_DYLD_CHAINED_FIXUPS).str();
  FixupsContents C;
  ASSERT_NO_FATAL_FAILURE(
      decodeFixups(Blob, Input.File, Input.Segments, Input.Base, C));
  // The table of segments and the record of the first segment with fixups.
  const size_t Table = C.Header.starts_offset;
  const auto FirstRecord =
      llvm::find_if(C.SegInfoOffsets, [](uint32_t Offset) { return Offset; });
  ASSERT_NE(FirstRecord, C.SegInfoOffsets.end());
  const size_t Record = Table + *FirstRecord;
  // The fixups with other bits at an offset.
  auto With32 = [&](size_t Offset, uint32_t Value) {
    std::string Bad = Blob;
    write32le(&Bad[Offset], Value);
    return Bad;
  };
  auto With16 = [&](size_t Offset, uint16_t Value) {
    std::string Bad = Blob;
    write16le(&Bad[Offset], Value);
    return Bad;
  };

  // Less than a header.
  EXPECT_THAT_EXPECTED(
      rewriteFixups(Input, StringRef(Blob).take_front(sizeof(Header) - 1), 1),
      FailedWithMessage(HasSubstr("invalid chained fixups size")));
  // A version that is not 0.
  EXPECT_THAT_EXPECTED(
      rewriteFixups(Input, With32(offsetof(Header, fixups_version), 1), 1),
      FailedWithMessage(HasSubstr("unsupported chained fixups version")));
  // The pointers of arm64e.
  EXPECT_THAT_EXPECTED(
      rewriteFixups(Input,
                    With16(Record + offsetof(Starts, pointer_format),
                           MachO::DYLD_CHAINED_PTR_ARM64E),
                    1),
      FailedWithMessage(HasSubstr("unsupported chained pointer format 1")));
  // The name of the last import without its terminator.
  EXPECT_THAT_EXPECTED(
      rewriteFixups(Input, StringRef(Blob).rtrim('\0'), 1),
      FailedWithMessage(HasSubstr("invalid chained import name")));
  // An import of the second library of an image that has one.
  EXPECT_THAT_EXPECTED(
      rewriteFixups(
          Input,
          With32(C.Header.imports_offset,
                 (read32le(&Blob[C.Header.imports_offset]) & ~0xffu) | 2),
          1),
      FailedWithMessage(HasSubstr("dylib ordinal out of range: 2")));
  // A table for fewer segments than the image has.
  EXPECT_THAT_EXPECTED(
      rewriteFixups(Input, With32(Table, Input.Segments.size() - 1), 1),
      FailedWithMessage(
          HasSubstr("invalid chained segment count or offset table")));
  // A record that reaches into the imports.
  EXPECT_THAT_EXPECTED(
      rewriteFixups(Input, With32(Record + offsetof(Starts, size), 0x1000), 1),
      FailedWithMessage(HasSubstr("invalid chained segment record size")));
  // A chain that starts in the last four bytes of its page.
  EXPECT_THAT_EXPECTED(
      rewriteFixups(Input,
                    With16(Record + offsetof(Starts, page_start), 0x3ffc), 1),
      FailedWithMessage(HasSubstr("chained fixup outside page")));
  // Chains in __LINKEDIT, which come after the chains of the segments.
  EXPECT_THAT_EXPECTED(
      rewriteFixups(Input,
                    With32(Table + 4 * Input.Segments.size(), *FirstRecord), 1),
      FailedWithMessage(HasSubstr("chained starts in __LINKEDIT")));
  // More new segments than load commands can describe.
  EXPECT_THAT_EXPECTED(
      rewriteFixups(Input, Blob, UINT32_MAX),
      FailedWithMessage(HasSubstr("growth exceeds 32-bit load command")));

  // The second pointer of the first chain bound to an import that the
  // table does not have.
  ImageInput BadBind = Input;
  ASSERT_GE(C.Sites.size(), 2u);
  const uint64_t Bound = read64le(&Input.File[C.Sites[1]]);
  ASSERT_EQ(Bound >> 63, 1u);
  write64le(&BadBind.File[C.Sites[1]], Bound | 0xffffff);
  EXPECT_THAT_EXPECTED(rewriteFixups(BadBind, Blob, 1),
                       FailedWithMessage(HasSubstr(
                           "invalid chained bind word or import index")));

  // Apple's ld leaves four bytes between the table and the first record.
  // They have to be zero to become an entry of the table.
  std::unique_ptr<TestImage> Apple = loadFixture("apple-ld-arm64-exe.yaml");
  ASSERT_TRUE(Apple);
  std::string Padded =
      Apple->linkEditBytes(MachO::LC_DYLD_CHAINED_FIXUPS).str();
  ASSERT_GE(Padded.size(), sizeof(Header));
  const size_t TableEnd = read32le(&Padded[offsetof(Header, starts_offset)]) +
                          4 + 4 * Apple->segments().size();
  ASSERT_LT(TableEnd, Padded.size());
  Padded[TableEnd] = 1;
  EXPECT_THAT_EXPECTED(
      rewriteFixups(inputOf(*Apple), Padded, 1),
      FailedWithMessage(
          HasSubstr("unrecognized data after chained segment offset table")));
}

// The writer rejects what the reader of the opcodes rejects, and it checks
// the pointers that the opcodes name against the image.
TEST(MachOWriterDyld, RejectedOpcodes) {
  using namespace MachO;
  const ImageInput Image = smallImage();
  const uint8_t Pointers = REBASE_OPCODE_SET_TYPE_IMM | REBASE_TYPE_POINTER;
  const uint8_t InData = REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 1;
  const uint8_t Once = REBASE_OPCODE_DO_REBASE_IMM_TIMES | 1;

  // An opcode after DONE, after a pointer that was accepted.
  EXPECT_THAT_EXPECTED(
      collectOpcodes(Image, RebaseKind,
                     {Pointers, InData, 0x00, Once, REBASE_OPCODE_DONE, Once}),
      FailedWithMessage(
          HasSubstr("unexpected dyld opcode or data after DONE")));
  // A pointer in the zero-fill of __DATA, which is not in the file.
  EXPECT_THAT_EXPECTED(
      collectOpcodes(Image, RebaseKind, {Pointers, InData, 0x40, Once}),
      FailedWithMessage(
          HasSubstr("fixup site outside file-backed segment: offset 0x40")));
  // Opcodes can name a pointer again and again: here the eight pointers of
  // __DATA five times, and four or five of them once more. The number of
  // sites is limited to the pointers that fit into the file, 44 here, and
  // the first site over the limit is rejected.
  std::vector<uint8_t> Again = {Pointers};
  for (unsigned I = 0; I != 5; ++I)
    Again =
        bytes({Again, {InData, 0x00, REBASE_OPCODE_DO_REBASE_IMM_TIMES | 8}});
  Expected<DyldReferences> Most = collectOpcodes(
      Image, RebaseKind,
      bytes({Again, {InData, 0x00, REBASE_OPCODE_DO_REBASE_IMM_TIMES | 4}}));
  ASSERT_THAT_EXPECTED(Most, Succeeded());
  EXPECT_EQ(Most->Sites.size(), 44u);
  EXPECT_THAT_EXPECTED(
      collectOpcodes(
          Image, RebaseKind,
          bytes(
              {Again, {InData, 0x00, REBASE_OPCODE_DO_REBASE_IMM_TIMES | 5}})),
      FailedWithMessage(
          HasSubstr("fixup repetition exceeds file-backed site budget")));
  // A segment before the header of the image has no pointers for dyld.
  ImageInput Above = smallImage();
  Above.Base = Above.Segments[1].VMAddr;
  EXPECT_THAT_EXPECTED(
      collectOpcodes(Above, RebaseKind,
                     {Pointers, REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 0,
                      0x00, Once}),
      FailedWithMessage(
          HasSubstr("fixup site outside file-backed segment: offset 0x0")));
  // A stream that the load command does not have.
  EXPECT_THAT_EXPECTED(
      collectOpcodes(Image, 4, {}),
      FailedWithMessage(HasSubstr("unknown dyld info kind 4")));

  // The ordinal of a library counts the libraries that the image loads: two
  // for this fixture, in more than a dozen load commands. It is checked
  // where a pointer is bound to the library: opcodes that name a library and
  // bind no pointer to it are accepted.
  std::unique_ptr<TestImage> Exe =
      loadFixture("apple-ld-arm64-exe-dyld-info.yaml");
  ASSERT_TRUE(Exe);
  const ImageInput Input = inputOf(*Exe);
  // A bind of the first pointer of __DATA_CONST to "_x" after the opcode
  // \p Library, which names the library of the symbol.
  auto BindAfter = [](uint8_t Library) {
    return bytes({{Library, BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM, '_', 'x',
                   0, BIND_OPCODE_SET_TYPE_IMM | BIND_TYPE_POINTER,
                   BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB | 2, 0x00,
                   BIND_OPCODE_DO_BIND}});
  };
  Expected<DyldReferences> Refs = collectOpcodes(
      Input, BindKind, BindAfter(BIND_OPCODE_SET_DYLIB_ORDINAL_IMM | 2));
  ASSERT_THAT_EXPECTED(Refs, Succeeded());
  EXPECT_THAT(Refs->Sites, ElementsAre(Input.Segments[2].FileOff));
  EXPECT_THAT_EXPECTED(
      collectOpcodes(Input, BindKind,
                     BindAfter(BIND_OPCODE_SET_DYLIB_ORDINAL_IMM | 3)),
      FailedWithMessage(HasSubstr("dylib ordinal out of range: 3")));
  Refs =
      collectOpcodes(Input, BindKind, {BIND_OPCODE_SET_DYLIB_ORDINAL_IMM | 3});
  ASSERT_THAT_EXPECTED(Refs, Succeeded());
  EXPECT_THAT(Refs->Sites, IsEmpty());
  // A special library is none of the load commands: here the one that makes
  // dyld search all images.
  EXPECT_THAT_EXPECTED(
      collectOpcodes(Input, BindKind,
                     BindAfter(BIND_OPCODE_SET_DYLIB_SPECIAL_IMM | 0x0e)),
      Succeeded());
}

TEST(MachOWriterDyld, RejectedExportTries) {
  using namespace MachO;
  const ImageInput Image = smallImage();
  // An edge to a node after the trie.
  EXPECT_THAT_EXPECTED(
      collectExports(Image, {0x00, 0x01, 'a', 0x00, 0x7f}),
      FailedWithMessage(HasSubstr("invalid export edge or child offset")));
  // A terminal that is longer than the rest of the trie.
  EXPECT_THAT_EXPECTED(
      collectExports(Image, {0x00, 0x01, 'a', 0x00, 0x05, 0x04, 0x00, 0x08}),
      FailedWithMessage(HasSubstr("truncated or overlapping export node")));
  // An edge back to the root.
  EXPECT_THAT_EXPECTED(collectExports(Image, {0x00, 0x01, 'a', 0x00, 0x05, 0x00,
                                              0x01, 'b', 0x00, 0x00}),
                       FailedWithMessage(HasSubstr(
                           "duplicate export edge, cycle, or shared child")));
  // An edge into the bytes of the root.
  EXPECT_THAT_EXPECTED(
      collectExports(
          Image, {0x00, 0x01, 'a', 0x00, 0x05, 0x00, 0x01, 'b', 0x00, 0x03}),
      FailedWithMessage(HasSubstr("export edge into another node")));
  // A terminal whose offset continues in the number of the edges.
  EXPECT_THAT_EXPECTED(
      collectExports(Image,
                     {0x00, 0x01, 'a', 0x00, 0x05, 0x02, 0x00, 0x88, 0x00}),
      FailedWithMessage(HasSubstr("invalid export flags or terminal value")));
  // A kind of symbol that is not defined.
  EXPECT_THAT_EXPECTED(
      collectExports(Image,
                     {0x00, 0x01, 'a', 0x00, 0x05, 0x02, 0x03, 0x08, 0x00}),
      FailedWithMessage(HasSubstr("unsupported export terminal kind")));
  // A byte after the offset of a regular symbol.
  EXPECT_THAT_EXPECTED(
      collectExports(
          Image, {0x00, 0x01, 'a', 0x00, 0x05, 0x03, 0x00, 0x08, 0x01, 0x00}),
      FailedWithMessage(HasSubstr("unrecognized data in export terminal")));
  // A symbol at the root, which has no name.
  EXPECT_THAT_EXPECTED(
      collectExports(Image, {0x02, 0x00, 0x08, 0x00}),
      FailedWithMessage(HasSubstr("export with an empty name")));
  // A symbol of another image whose name there does not end.
  EXPECT_THAT_EXPECTED(
      collectExports(Image, {0x00, 0x01, 'a', 0x00, 0x05, 0x03,
                             EXPORT_SYMBOL_FLAGS_REEXPORT, 0x01, 'y', 0x00}),
      FailedWithMessage(HasSubstr("unterminated re-export name")));

  // A symbol of the second library of an image that has one.
  std::unique_ptr<TestImage> Dylib = loadFixture("lld-arm64-dylib.yaml");
  ASSERT_TRUE(Dylib);
  EXPECT_THAT_EXPECTED(
      collectExports(inputOf(*Dylib),
                     {0x00, 0x01, 'x', 0x00, 0x05, 0x03,
                      EXPORT_SYMBOL_FLAGS_REEXPORT, 0x02, 0x00, 0x00}),
      FailedWithMessage(HasSubstr("dylib ordinal out of range: 2")));
}

// The functions reject segments that cannot be those of an image.
TEST(MachOWriterDyld, RejectedSegments) {
  // Fixups of three segments without a chain and without an import.
  std::string NoFixups(48, '\0');
  using Header = MachO::dyld_chained_fixups_header;
  write32le(&NoFixups[offsetof(Header, starts_offset)], 32);
  write32le(&NoFixups[offsetof(Header, imports_offset)], 48);
  write32le(&NoFixups[offsetof(Header, symbols_offset)], 48);
  write32le(&NoFixups[offsetof(Header, imports_format)],
            MachO::DYLD_CHAINED_IMPORT);
  write32le(&NoFixups[32], 3);
  EXPECT_THAT_EXPECTED(rewriteFixups(smallImage(), NoFixups, 0), Succeeded());

  struct {
    const char *Message;
    ImageInput Image;
  } Cases[] = {
      {"__LINKEDIT is not the last segment", smallImage()},
      {"invalid segment extent", smallImage()},
      {"overlapping segment extents", smallImage()},
  };
  std::swap(Cases[0].Image.Segments[1], Cases[0].Image.Segments[2]);
  // More bytes of __DATA than the file has.
  Cases[1].Image.Segments[1].FileSize = 0x80;
  // __DATA starts in the last 8 bytes of __TEXT.
  Cases[2].Image.Segments[1].VMAddr = 0x10f8;
  for (const auto &Case : Cases) {
    EXPECT_THAT_EXPECTED(rewriteFixups(Case.Image, NoFixups, 0),
                         FailedWithMessage(HasSubstr(Case.Message)));
    EXPECT_THAT_EXPECTED(collectOpcodes(Case.Image, RebaseKind, {}),
                         FailedWithMessage(HasSubstr(Case.Message)));
    EXPECT_THAT_EXPECTED(collectExports(Case.Image, {}),
                         FailedWithMessage(HasSubstr(Case.Message)));
  }
}
