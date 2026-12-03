//===- bolt/Rewrite/MachOUnwindRewriter.h - MachO unwind info ---*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Reads the compact unwind table of an arm64 Mach-O image and builds the
// table for the rewritten code.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_REWRITE_MACHO_UNWIND_REWRITER_H
#define BOLT_REWRITE_MACHO_UNWIND_REWRITER_H

#include "bolt/Rewrite/MachOUnwindInfo.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/Support/Error.h"
#include <cstdint>

namespace llvm {
namespace bolt {

class BinaryContext;
class BinaryFunction;

class MachOUnwindRewriter {
public:
  MachOUnwindRewriter();
  ~MachOUnwindRewriter();

  /// Read the compact unwind table of the input, if present.
  Error read(BinaryContext &BC, uint64_t ImageBase);

  /// The unwind table of the input.
  const MachOUnwindInfo &getInputTable() const { return UnwindInfo; }

  /// Set the unwind description of \p Function, which can be emitted.
  void setFunctionEntry(const BinaryFunction &Function,
                        const CompactUnwindEntry &Entry) {
    FunctionUnwindInfo[&Function] = Entry;
  }

  /// Drop the unwind description of \p Function, which is not emitted.
  void forgetFunction(const BinaryFunction &Function) {
    FunctionUnwindInfo.erase(&Function);
  }

  /// Build the compact unwind table for the input and the new code.
  Expected<std::string> buildLinkedUnwindInfo() const;

private:
  /// Address of the Mach-O header.
  uint64_t ImageBase{0};

  /// The unwind table of the input.
  MachOUnwindInfo UnwindInfo;

  /// Unwind description of the functions that can be emitted.
  DenseMap<const BinaryFunction *, CompactUnwindEntry> FunctionUnwindInfo;
};

} // namespace bolt
} // namespace llvm

#endif
