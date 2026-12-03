//===- bolt/Rewrite/MachOUnwindRewriter.h - MachO unwind info ---*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Reads compact unwind information from an arm64 Mach-O image.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_REWRITE_MACHO_UNWIND_REWRITER_H
#define BOLT_REWRITE_MACHO_UNWIND_REWRITER_H

#include "bolt/Rewrite/MachOUnwindInfo.h"
#include "llvm/Support/Error.h"
#include <cstdint>

namespace llvm {
namespace bolt {

class BinaryContext;

class MachOUnwindRewriter {
public:
  MachOUnwindRewriter();
  ~MachOUnwindRewriter();

  /// Read the compact unwind table of the input, if present.
  Error read(BinaryContext &BC, uint64_t ImageBase);

  /// The unwind table of the input.
  const MachOUnwindInfo &getInputTable() const { return UnwindInfo; }

private:
  /// The unwind table of the input.
  MachOUnwindInfo UnwindInfo;
};

} // namespace bolt
} // namespace llvm

#endif
