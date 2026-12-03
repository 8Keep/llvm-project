//===- bolt/unittests/Rewrite/MachOTestUtils.h ------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Linked Mach-O images for tests and readers for the parts of an image that
// tests have to look into. The readers and the reference encoders are written
// from the file format; they share no code with the writer they check.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_UNITTESTS_REWRITE_MACHO_TEST_UTILS_H
#define BOLT_UNITTESTS_REWRITE_MACHO_TEST_UTILS_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/BinaryFormat/MachO.h"
#include "llvm/Object/MachO.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/MemoryBuffer.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace llvm {
namespace bolt {
namespace machotest {

/// A load command of an image.
struct LoadCommand {
  uint32_t Cmd;
  /// Offset of the command in the file.
  uint64_t Offset;
  /// Bytes of the command.
  StringRef Data;
};

/// A segment of an image and its sections.
struct Segment {
  /// Index of the segment's load command.
  unsigned CommandIndex;
  MachO::segment_command_64 Cmd;
  std::vector<MachO::section_64> Sections;
  /// Ordinal of the first section. Ordinals count the sections of all
  /// segments, starting at 1.
  unsigned FirstOrdinal;

  StringRef name() const;
  uint64_t fileEnd() const { return Cmd.fileoff + Cmd.filesize; }
  uint64_t addressEnd() const { return Cmd.vmaddr + Cmd.vmsize; }
};

StringRef sectionName(const MachO::section_64 &S);

/// The bytes of a Mach-O file together with their parsed form.
class TestImage {
  std::unique_ptr<MemoryBuffer> Buffer;
  std::unique_ptr<object::MachOObjectFile> Obj;
  std::vector<LoadCommand> Commands;
  std::vector<Segment> Segments;

public:
  /// Parse \p Bytes. Fails if llvm::object rejects the file.
  static Expected<std::unique_ptr<TestImage>> create(StringRef Bytes,
                                                     StringRef Name = "image");

  StringRef data() const { return Buffer->getBuffer(); }
  uint64_t size() const { return Buffer->getBufferSize(); }
  object::MachOObjectFile &object() const { return *Obj; }
  const MachO::mach_header_64 &header() const { return Obj->getHeader64(); }

  ArrayRef<LoadCommand> commands() const { return Commands; }
  ArrayRef<Segment> segments() const { return Segments; }

  /// First load command of type \p Cmd, or null.
  const LoadCommand *findCommand(uint32_t Cmd) const;
  unsigned countCommands(uint32_t Cmd) const;
  const Segment *findSegment(StringRef Name) const;
  const MachO::section_64 *findSection(StringRef Segment,
                                       StringRef Section) const;
  unsigned numSections() const;

  /// Offset and size that the linkedit data command \p Cmd refers to.
  std::optional<MachO::linkedit_data_command> linkEditData(uint32_t Cmd) const;
  /// The bytes \p Cmd refers to; empty without such a command.
  StringRef linkEditBytes(uint32_t Cmd) const;

  /// Address of the Mach-O header: where __TEXT starts.
  uint64_t imageBase() const;
  /// Offset of the first byte after the load commands.
  uint64_t endOfCommands() const {
    return sizeof(MachO::mach_header_64) + header().sizeofcmds;
  }
  /// Lowest file offset of the contents of a section.
  uint64_t firstSectionOffset() const;
  /// File offset of \p Address if it has file contents.
  std::optional<uint64_t> fileOffsetOf(uint64_t Address) const;
  /// Ordinal of the section that contains \p Address, 0 if there is none.
  unsigned sectionOrdinalOf(uint64_t Address) const;
  /// The 16 bytes of LC_UUID; empty without the command.
  StringRef uuid() const;
  /// True for an image that macOS only loads with a code signature.
  bool requiresSignature() const;
  /// Base name of the install name of a dylib; empty for other images.
  StringRef installBaseName() const;
};

/// Convert a YAML description with yaml2obj. Returns null after reporting a
/// test failure.
std::unique_ptr<TestImage> imageFromYAML(StringRef YAML, StringRef Name);

/// Load the YAML description Inputs/<Name>. Returns null after reporting a
/// test failure.
std::unique_ptr<TestImage> loadFixture(StringRef Name);

//===----------------------------------------------------------------------===//
// Synthetic images
//===----------------------------------------------------------------------===//

/// Positions of the parts of a synthetic image.
struct ImageLayout {
  uint64_t PageSize;
  uint64_t ImageBase;
  uint64_t EndOfCommands;
  uint64_t TextOffset;
  uint64_t TextSize;
  uint64_t UnwindInfoOffset;
  uint64_t EHFrameOffset;
  /// End of the contents of the last section of __TEXT.
  uint64_t TextSectionsEnd;
  uint64_t TextSegmentSize;
  uint64_t DataAddress;
  uint64_t DataOffset;
  uint64_t LinkEditAddress;
  uint64_t LinkEditOffset;
  /// Offset of ImageSpec::UnclaimedLinkEditBytes.
  uint64_t UnclaimedOffset;
  /// Number of the segments and of their sections.
  unsigned NumSegments;
  unsigned NumSections;
  /// Symbol counts: local, external defined, undefined.
  unsigned NumLocals;
  unsigned NumExternals;
  unsigned NumUndefined;
  /// Addresses of the three functions.
  std::vector<uint64_t> Functions;
};

/// Description of a small image whose layout a test controls. Sizes and gaps
/// are multiples of 8.
///
/// Segments: __PAGEZERO (executables only), __TEXT with __text,
/// [__unwind_info], [__eh_frame]; __DATA with __got (4 pointers) and __data
/// (4 pointers); [__BOLT]; __LINKEDIT. There are three functions of 16 bytes
/// at the start of __text, two imported symbols bound at three locations and
/// three rebased pointers.
struct ImageSpec {
  uint32_t FileType = MachO::MH_EXECUTE;

  /// Unused bytes between the load commands and __text.
  uint64_t HeaderPad = 0x200;
  /// Size of __TEXT in the file and in memory; 0 stands for one page.
  uint64_t TextSegmentSize = 0;
  /// Size of __unwind_info; 0 leaves the section out.
  uint64_t UnwindInfoSize = 0x80;
  /// Unused bytes between __unwind_info and what follows it.
  uint64_t UnwindInfoGap = 0;
  /// Size of __eh_frame, the section after __unwind_info; 0 leaves it out.
  uint64_t EHFrameSize = 0x40;
  /// Unused bytes between the last section of __TEXT and the end of the
  /// segment. __text takes what remains.
  uint64_t TextSlack = 0x400;

  /// LC_DYLD_CHAINED_FIXUPS and LC_DYLD_EXPORTS_TRIE, or LC_DYLD_INFO_ONLY.
  bool ChainedFixups = true;
  /// For LC_DYLD_INFO_ONLY, use these export trie bytes instead of the default.
  std::optional<std::string> ExportTrie;
  bool HasUUID = true;
  bool HasFunctionStarts = true;
  bool HasSourceVersion = false;
  enum { NoDataInCode, EmptyDataInCode, OneDataInCodeEntry };
  int DataInCode = NoDataInCode;
  bool HasSplitInfo = false;
  /// Emit __DATA_CONST instead of __DATA, with these segment flags.
  std::optional<uint32_t> DataConstFlags;
  bool HasCodeSignDRs = false;
  /// Tool entries of LC_BUILD_VERSION.
  unsigned NumBuildTools = 1;
  uint32_t Platform = MachO::PLATFORM_MACOS;
  bool Signed = true;

  /// Return the bytes of load commands to add before
  /// LC_FUNCTION_STARTS. Called twice: to learn the sizes of the commands,
  /// which must not depend on the layout, and then with the final layout.
  std::function<std::vector<std::string>(const ImageLayout &)> ExtraCommands;

  /// Symbols that a linker leaves for the debugger (stabs) before the
  /// other local symbols.
  bool HasStabs = false;

  /// maxprot of every segment that has contents; 0 stands for the initial
  /// protection.
  uint32_t MaxProt = 0;

  /// Put the function starts after the data in code entries in __LINKEDIT.
  bool FunctionStartsAfterDataInCode = false;
  /// Bytes that no load command refers to, before the symbol table.
  std::string UnclaimedLinkEditBytes;
  /// Bytes after the end of __LINKEDIT.
  std::string TrailingBytes;

  // Things the writer has to reject.
  /// A one page __BOLT segment before __LINKEDIT.
  bool HasBoltSegment = false;
  /// A segment after __LINKEDIT, in the file and in memory.
  bool HasSegmentAfterLinkEdit = false;
  /// A section header in __LINKEDIT for the first 8 bytes of
  /// UnclaimedLinkEditBytes.
  bool LinkEditHasSection = false;
  /// A table of contents with one entry (LC_DYSYMTAB tocoff, ntoc).
  bool HasTableOfContents = false;
  /// A relocation of __data (reloff, nreloc).
  bool HasSectionRelocation = false;
};

/// Build the image \p Spec describes. \p Layout, if given, receives where
/// things were placed.
std::string buildImage(const ImageSpec &Spec, ImageLayout *Layout = nullptr);

/// Bytes of a linkedit_data_command, encryption_info_command_64 and other
/// small load commands for ImageSpec::ExtraCommands.
std::string makeCommand(uint32_t Cmd, ArrayRef<uint32_t> Fields);
/// LC_RPATH with \p Path.
std::string makeRPathCommand(StringRef Path);

//===----------------------------------------------------------------------===//
// __LINKEDIT
//===----------------------------------------------------------------------===//

enum class PieceKind {
  Rebase,
  Bind,
  WeakBind,
  LazyBind,
  Export,
  ChainedFixups,
  ExportsTrie,
  SplitInfo,
  FunctionStarts,
  DataInCode,
  CodeSignDRs,
  Symbols,
  IndirectSymbols,
  Strings,
  CodeSignature,
};

StringRef toString(PieceKind Kind);

/// A range of __LINKEDIT that a load command refers to.
struct LinkEditPiece {
  PieceKind Kind;
  uint64_t Offset;
  uint64_t Size;
};

/// The pieces of __LINKEDIT that are not empty, sorted by file offset.
std::vector<LinkEditPiece> getLinkEditPieces(const TestImage &Image);

/// An entry of the symbol table.
struct Symbol {
  std::string Name;
  uint32_t StringIndex;
  uint8_t Type;
  uint8_t Section;
  uint16_t Desc;
  uint64_t Value;
};

Expected<std::vector<Symbol>> readSymbols(const TestImage &Image);
Expected<std::vector<uint32_t>> readIndirectSymbols(const TestImage &Image);

/// Addresses listed by LC_FUNCTION_STARTS.
Expected<std::vector<uint64_t>> readFunctionStarts(const TestImage &Image);
/// The canonical contents of LC_FUNCTION_STARTS for \p Addresses (sorted, no
/// duplicates): ULEB128 deltas, a zero byte, zeros up to a multiple of 8.
std::string encodeFunctionStarts(ArrayRef<uint64_t> Addresses,
                                 uint64_t ImageBase);

//===----------------------------------------------------------------------===//
// Fixups
//===----------------------------------------------------------------------===//

/// The contents of LC_DYLD_CHAINED_FIXUPS.
struct ChainedFixups {
  MachO::dyld_chained_fixups_header Header;
  /// seg_count and seg_info_offset of dyld_chained_starts_in_image.
  std::vector<uint32_t> SegInfoOffsets;
  /// Bytes of each dyld_chained_starts_in_segment; empty for a segment
  /// without one.
  std::vector<std::string> SegInfos;
  /// Offset of each dyld_chained_starts_in_segment from the start of the
  /// data, 0 for a segment without one.
  std::vector<uint64_t> SegInfoPositions;
  /// Bytes of the imports table.
  std::string Imports;
  /// The symbol strings up to the end of the last name that an import
  /// uses.
  std::string Symbols;
  /// One line for each import: library ordinal, weak flag, addend, name.
  std::vector<std::string> ImportDescriptions;
  /// One line for each fixup, found by walking the chains in the segments:
  /// its address and what it rebases to or binds to.
  std::vector<std::string> Fixups;
};

/// Decode the chained fixups of \p Image: the tables in __LINKEDIT and the
/// chains in the data segments. Supports the pointer formats of 64-bit user
/// space images that are not arm64e.
Expected<ChainedFixups> readChainedFixups(const TestImage &Image);

/// One line for each entry of the rebase, bind, lazy bind and weak bind
/// opcodes, of the export trie and of the chained fixups, decoded by
/// llvm::object.
struct DyldTables {
  std::vector<std::string> Rebases;
  std::vector<std::string> Binds;
  std::vector<std::string> LazyBinds;
  std::vector<std::string> WeakBinds;
  std::vector<std::string> Exports;
  std::vector<std::string> ChainedFixups;
};

Expected<DyldTables> readDyldTables(const TestImage &Image);

//===----------------------------------------------------------------------===//
// Code signature
//===----------------------------------------------------------------------===//

/// The contents of an embedded signature.
struct CodeSignature {
  /// Type (CSSLOT_*) and magic of each blob of the SuperBlob.
  std::vector<std::pair<uint32_t, uint32_t>> Blobs;
  /// Offset of the CodeDirectory in the SuperBlob.
  uint32_t DirectoryOffset;
  uint32_t Version;
  uint32_t Flags;
  uint32_t NumSpecialSlots;
  uint32_t NumCodeSlots;
  uint64_t CodeLimit;
  uint8_t HashSize;
  uint8_t HashType;
  uint8_t PageShift;
  uint64_t ExecSegBase;
  uint64_t ExecSegLimit;
  uint64_t ExecSegFlags;
  std::string Identifier;
};

/// Parse the signature of \p Image and check the hash of every page.
Expected<CodeSignature> readCodeSignature(const TestImage &Image);

/// The signature that ld64.lld writes for a file whose bytes before the
/// signature are \p Code: a SuperBlob with one CodeDirectory, SHA-256 hashes
/// of 4 KiB pages, flags CS_ADHOC | CS_LINKER_SIGNED.
std::string buildLinkerSignature(StringRef Code, StringRef Identifier,
                                 uint64_t ExecSegBase, uint64_t ExecSegLimit,
                                 bool IsMainExecutable);

/// The signature ld64.lld would give \p Image, computed from the bytes before
/// the signature it has.
Expected<std::string> expectedLinkerSignature(const TestImage &Image,
                                              StringRef Identifier);

/// The options of resignImage().
struct SignatureOptions {
  /// The signing identifier; empty keeps that of the image.
  std::string Identifier;
  /// Write what ld64.lld writes. Otherwise write what codesign writes: a
  /// CodeDirectory with \p Flags and special slots, a requirements blob and
  /// the blobs below.
  bool Linker = true;
  uint32_t Flags = MachO::CS_ADHOC;
  /// The team identifier; empty for none.
  std::string Team;
  /// Expression of a designated requirement; empty for the empty set of
  /// requirements that codesign writes for an ad hoc signature.
  std::string Requirement;
  /// Contents of an entitlements blob; empty for none.
  std::string Entitlements;
  /// Add a second CodeDirectory, as codesign does to offer another digest.
  bool AlternateDirectory = false;
  /// Contents of a CMS signature blob, which codesign leaves empty in an ad
  /// hoc signature.
  std::optional<std::string> CMS;
};

/// Replace the signature of \p Image, which has to end the file. Returns the
/// new file.
Expected<std::string> resignImage(const TestImage &Image,
                                  const SignatureOptions &Options);

/// Remove the signature of \p Image and its load command, which has to be
/// the last one. Returns the new file.
Expected<std::string> stripSignature(const TestImage &Image);

} // namespace machotest
} // namespace bolt
} // namespace llvm

#endif
