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

  StringRef name() const;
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
  /// Offset and size that the linkedit data command \p Cmd refers to.
  std::optional<MachO::linkedit_data_command> linkEditData(uint32_t Cmd) const;
  /// The bytes \p Cmd refers to; empty without such a command.
  StringRef linkEditBytes(uint32_t Cmd) const;

  /// Address of the Mach-O header: where __TEXT starts.
  uint64_t imageBase() const;
};

/// Convert a YAML description with yaml2obj. Returns null after reporting a
/// test failure.
std::unique_ptr<TestImage> imageFromYAML(StringRef YAML, StringRef Name);

/// Load the YAML description Inputs/<Name>. Returns null after reporting a
/// test failure.
std::unique_ptr<TestImage> loadFixture(StringRef Name);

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

} // namespace machotest
} // namespace bolt
} // namespace llvm

#endif
