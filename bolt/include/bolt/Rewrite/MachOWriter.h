//===- bolt/Rewrite/MachOWriter.h - Write a modified Mach-O -----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Writes a copy of a linked arm64 Mach-O image (executable, dylib or bundle)
// with new segments added and some of the original bytes replaced.
//
// Nothing that the image already contains changes its address: new segments
// are placed after the last segment that has contents, before
// __LINKEDIT, which moves up and is rebuilt.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_REWRITE_MACHO_WRITER_H
#define BOLT_REWRITE_MACHO_WRITER_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace llvm {
class raw_pwrite_stream;
namespace object {
class MachOObjectFile;
} // namespace object

namespace bolt {

/// A linked Mach-O image that BOLT can rewrite. The implementation is
/// private to MachOWriter.cpp.
///
/// The add and set functions only collect what to change. planLayout() reports
/// in advance whether the image has room for it; write() checks all of it
/// and writes the changed copy.
class MachOWriter {
public:
  /// A section of a new segment.
  struct Section {
    /// Section name, at most 16 characters.
    std::string Name;
    uint64_t Address = 0;
    uint64_t Size = 0;
    /// Alignment as a power of two.
    uint32_t Align = 0;
    /// Type and attributes (MachO::S_*).
    uint32_t Flags = 0;
  };

  /// A segment to add to the image.
  struct Segment {
    /// Segment name, at most 16 characters.
    std::string Name;
    /// Address of the segment. The first segment starts at
    /// getNewSegmentAddress(), each following one where the previous one ends,
    /// rounded up to the page size.
    uint64_t Address = 0;
    /// Bytes of the segment in the file.
    std::string Contents;
    /// Size of the segment in memory, at least the size of the contents. The
    /// remainder is zero-filled.
    uint64_t VMSize = 0;
    /// Protection (MachO::VM_PROT_*), used as both initial and maximum.
    uint32_t Prot = 0;
    /// Sections, in address order. Can be empty.
    std::vector<Section> Sections;
  };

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

  struct HeaderPadding {
    uint64_t Address = 0, Size = 0;
  };

  /// The request to planLayout(): the sizes of what the caller is going to add.
  struct LayoutRequest {
    /// Size in bytes of the load commands of all new segments: the sum of
    /// getSegmentCommandSize() over them, including the segments that
    /// addSegment() already has.
    uint64_t SegmentCommandBytes = 0;
    /// Size in bytes of the table that setUnwindInfo() will get; 0 if
    /// __unwind_info is not replaced.
    uint64_t UnwindSize = 0;
    /// Size in bytes of the islands that setHeaderPaddingBytes() will get; 0
    /// if there are none.
    uint64_t IslandBytes = 0;
    /// True if the caller adds symbols; it counts as true once addSymbol()
    /// was called. An image without LC_SYMTAB then needs room for one.
    bool AddSymbols = false;
    /// Number of sections of all new segments, excluding __bolt_islands. It
    /// counts as at least the number of sections that addSegment() already
    /// has.
    uint64_t NewSectionCount = 0;
  };

  /// The result of planLayout().
  struct LayoutPlan {
    /// Bytes available for the load commands of new segments: the unused
    /// bytes after the load commands and the bytes of load commands that
    /// write() can remove, less the room for an LC_CODE_SIGNATURE that the
    /// image lacks, for an LC_SYMTAB that the request needs and for the
    /// section of the islands that it requests.
    uint64_t LoadCommandSpace = 0;
    /// Size of the largest table that could replace __unwind_info with this
    /// request, before allocating any islands; 0 if it cannot be replaced or
    /// the rest of the request does not fit.
    uint64_t UnwindCapacity = 0;
    /// The value of -Wl,-headerpad for a relink of the input that is to take
    /// this request: the total, not what is missing. It covers the new load
    /// commands, a table that has no room elsewhere and the islands.
    uint64_t RequiredHeaderPad = 0;
    /// Maximum contiguous file-backed RX bank (unslid VA), net of the extra
    /// __TEXT section header even when IslandBytes is zero. Allocate downward
    /// from Address + Size. The address and size are multiples of four on
    /// arm64. No unwind table is required. A zero IslandBytes does not charge
    /// the section header to the other fields of this plan.
    HeaderPadding Islands;
    /// True if there is room for the request: for its load commands, for a
    /// table of UnwindSize bytes, for islands of IslandBytes bytes and for
    /// the numbers of its sections.
    bool Fits = false;
    /// False if the image would have more than 255 sections, the most that
    /// a symbol can name. More room for load commands does not help then.
    bool SectionOrdinalsFit = true;
    /// True if the unwind table has to stay at its address: room after the load
    /// commands cannot hold a larger one.
    bool KeepsUnwindAddress = false;
  };

  /// Determine whether write() has room for \p Request. Nothing is changed or
  /// reserved. Patches count as far as addPatch() has them, so add the
  /// patches first.
  ///
  /// A request that there is no room for gives a plan with Fits == false.
  /// An error is returned for a size beyond the 4 GiB of the file format,
  /// for islands whose size is not a multiple of four, and for what depends
  /// on the image and its patches and not on the requested sizes: a patch
  /// that addPatch() does not allow, with any request; a table, whatever its
  /// size, if the image has no __unwind_info or if the old table is
  /// referenced or patched; islands, whatever their size, if __TEXT has a
  /// section __bolt_islands.
  ///
  /// A table that does not fit where the old one is moves, if the image
  /// allows that, to the unused bytes after the last section of __TEXT, or
  /// else to the end of the unused bytes after the load commands,
  /// immediately before any islands, so that the bytes before it stay
  /// free for load commands that are added later. The caller handles
  /// instruction alignment and branch reachability.
  virtual Expected<LayoutPlan>
  planLayout(const LayoutRequest &Request) const = 0;

  /// Request one bank at its exact unslid address; replaces the previous
  /// request, and empty bytes clear it. write() rechecks the entire bank
  /// against the final layout and emits a file-backed __TEXT,__bolt_islands
  /// instruction section for it. Neither the requested address nor segment
  /// protections are changed.
  virtual void setHeaderPaddingBytes(uint64_t Address, std::string Bytes) = 0;

  /// Add a segment. The contents must not require new dyld fixups.
  virtual void addSegment(Segment S) = 0;

  /// Replace bytes of the image at \p Address. The range has to be inside
  /// the file contents of one of the original segments. It must not be in
  /// __LINKEDIT, in the Mach-O header or in the load commands of the input
  /// or of the output, and must not overlap another patch, a location that
  /// dyld fixes up or data in code.
  virtual void addPatch(uint64_t Address, ArrayRef<uint8_t> Bytes) = 0;

  /// Replace the contents of __TEXT,__unwind_info. If the table does not fit
  /// into the space of the section, it is moved to another free range of
  /// __TEXT. Offsets inside the table are either relative to the section
  /// or to the image base, so the table does not depend on its address. An
  /// empty table is not a request: the old one stays.
  virtual void setUnwindInfo(std::string Table) = 0;

  /// Add a local symbol for an address in a section of a new segment.
  virtual void addSymbol(StringRef Name, uint64_t Address) = 0;

  /// Add an address to the existing function-starts table. Ignored if the
  /// input has no LC_FUNCTION_STARTS (do not create a partial table).
  virtual void addFunctionStart(uint64_t Address) = 0;

  /// Keep the UUID of the input. By default the output gets a new one, as
  /// its code differs from the input.
  virtual void setKeepUUID(bool Keep) = 0;

  /// Use a new unslid entry address for an executable with LC_MAIN.
  /// The address must identify file-backed executable code in the output.
  virtual void setEntryAddress(uint64_t Address) = 0;

  /// Put the first added segment at the offset in the file that is its
  /// offset in the image, if that takes at most one page more of the file
  /// and the image has the room for it. The output then has bytes that are
  /// in no segment. This is for a caller that adds exception tables: Apple's
  /// unwinddump reads the offset that a table has in the image as an offset
  /// in the file.
  virtual void setMatchImageOffset(bool Match) = 0;

  /// Set the fallback signing identifier to the filename component of Name.
  /// Without this call, use the install name or the input filename.
  virtual void setOutputName(StringRef Name) = 0;

  /// Write the image. The output is ad hoc signed if the input is signed or
  /// if its platform requires a signature.
  virtual Error write(raw_pwrite_stream &OS) = 0;

  /// Notes for the user about what write() did to make the image valid:
  /// removed load commands, a replaced signature and such.
  virtual ArrayRef<std::string> getNotes() const = 0;
};

} // namespace bolt
} // namespace llvm

#endif
