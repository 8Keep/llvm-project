//===- bolt/unittests/Rewrite/MachOTestUtils.h ------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Linked Mach-O images for tests.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_UNITTESTS_REWRITE_MACHO_TEST_UTILS_H
#define BOLT_UNITTESTS_REWRITE_MACHO_TEST_UTILS_H

#include "llvm/ADT/StringRef.h"
#include "llvm/BinaryFormat/MachO.h"
#include "llvm/Object/MachO.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/MemoryBuffer.h"
#include <cstdint>
#include <memory>
#include <vector>

namespace llvm {
namespace bolt {
namespace machotest {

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
  std::vector<Segment> Segments;

public:
  /// Parse \p Bytes. Fails if llvm::object rejects the file.
  static Expected<std::unique_ptr<TestImage>> create(StringRef Bytes,
                                                     StringRef Name = "image");

  StringRef data() const { return Buffer->getBuffer(); }
  const MachO::mach_header_64 &header() const { return Obj->getHeader64(); }

  const Segment *findSegment(StringRef Name) const;
  const MachO::section_64 *findSection(StringRef Segment,
                                       StringRef Section) const;
  /// Address of the Mach-O header: where __TEXT starts.
  uint64_t imageBase() const;
};

/// Convert a YAML description with yaml2obj. Returns null after reporting a
/// test failure.
std::unique_ptr<TestImage> imageFromYAML(StringRef YAML, StringRef Name);

/// Load the YAML description Inputs/<Name>. Returns null after reporting a
/// test failure.
std::unique_ptr<TestImage> loadFixture(StringRef Name);

} // namespace machotest
} // namespace bolt
} // namespace llvm

#endif
