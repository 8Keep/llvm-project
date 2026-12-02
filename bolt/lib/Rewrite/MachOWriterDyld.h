//===- bolt/Rewrite/MachOWriterDyld.h - Mach-O dyld metadata ----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_LIB_REWRITE_MACHOWRITERDYLD_H
#define BOLT_LIB_REWRITE_MACHOWRITERDYLD_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"
#include <cstdint>
#include <string>
#include <vector>

namespace llvm::bolt::macho_writer {

struct SegmentInfo {
  uint64_t VMAddr, VMSize, FileOff, FileSize;
};

struct DyldReferences {
  /// Original file offsets. Each site covers exactly eight bytes.
  std::vector<uint64_t> Sites;
  /// Unslid addresses in the original image, not bind ordinals or file offsets.
  /// The start of __LINKEDIT is a target only where the segment before it
  /// ends there, and then stands for the end of that segment: nothing else in
  /// __LINKEDIT can be a target.
  std::vector<uint64_t> Targets;
};

/// Segments are in original load-command order, including the final __LINKEDIT.
/// New segments have no fixups and are inserted immediately before __LINKEDIT.
/// Both entry points append to Refs only on success.
Expected<std::string> rewriteChainedFixups(StringRef Blob, StringRef File,
                                           ArrayRef<SegmentInfo> Segments,
                                           uint64_t ImageBase,
                                           uint32_t AddedSegments,
                                           DyldReferences &Refs);

/// Validate all reachable export nodes and append their targets on success.
/// These are the nodes that the edges of the trie lead to; a lookup by name
/// can find fewer of them. Return the end of the last such node, not the
/// possibly larger LC payload size.
Expected<uint32_t> collectExportTrie(StringRef Blob, StringRef File,
                                     ArrayRef<SegmentInfo> Segments,
                                     uint64_t ImageBase, DyldReferences &Refs);

/// Kind is offsetof(dyld_info_command, rebase_off/bind_off/weak_bind_off/
/// lazy_bind_off/export_off). Use export_off also for LC_DYLD_EXPORTS_TRIE.
Error collectDyldInfo(uint32_t Kind, StringRef Blob, StringRef File,
                      ArrayRef<SegmentInfo> Segments, uint64_t ImageBase,
                      DyldReferences &Refs);

} // namespace llvm::bolt::macho_writer

#endif
