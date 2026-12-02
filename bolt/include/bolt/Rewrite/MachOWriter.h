//===- bolt/Rewrite/MachOWriter.h - Read a linked Mach-O --------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Reads the layout of a linked arm64 Mach-O executable, dylib or bundle.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_REWRITE_MACHO_WRITER_H
#define BOLT_REWRITE_MACHO_WRITER_H

#include "llvm/Support/Error.h"
#include <cstdint>
#include <memory>

namespace llvm {
namespace object {
class MachOObjectFile;
} // namespace object

namespace bolt {

/// A linked Mach-O image that BOLT can rewrite. The implementation is
/// private to MachOWriter.cpp.
class MachOWriter {
public:
  virtual ~MachOWriter();

  /// Check that \p Obj is an image this class can rewrite and read its
  /// layout. The object has to outlive the writer.
  static Expected<std::unique_ptr<MachOWriter>>
  create(const object::MachOObjectFile &Obj);

  /// Address of the Mach-O header, the base of all image-relative offsets.
  virtual uint64_t getImageBase() const = 0;

  /// Page size that segments of the image are aligned to.
  virtual uint64_t getPageSize() const = 0;

  /// Address at which the first added segment has to start.
  virtual uint64_t getNewSegmentAddress() const = 0;

  /// Size of the load command for a segment with \p NumSections sections.
  static uint64_t getSegmentCommandSize(unsigned NumSections);
};

} // namespace bolt
} // namespace llvm

#endif
