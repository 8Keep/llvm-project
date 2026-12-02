//===- bolt/unittests/Rewrite/MachOTestUtils.h ------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Linked Mach-O images for tests and readers for the parts of an image that
// tests have to look into. The readers are written from the file format; they
// share no code with what they check.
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

} // namespace machotest
} // namespace bolt
} // namespace llvm

#endif
