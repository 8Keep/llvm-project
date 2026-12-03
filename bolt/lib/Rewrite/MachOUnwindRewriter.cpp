//===- bolt/Rewrite/MachOUnwindRewriter.cpp - MachO unwind information ----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file implements the MachOUnwindRewriter class.
//
//===----------------------------------------------------------------------===//

#include "bolt/Rewrite/MachOUnwindRewriter.h"
#include "bolt/Core/BinaryContext.h"
#include "llvm/Support/Errc.h"

namespace llvm {
namespace bolt {

MachOUnwindRewriter::MachOUnwindRewriter() = default;
MachOUnwindRewriter::~MachOUnwindRewriter() = default;

Error MachOUnwindRewriter::read(BinaryContext &BC, uint64_t ImageBase) {
  ErrorOr<BinarySection &> Section =
      BC.getUniqueSectionByName("__TEXT,__unwind_info");
  if (Section) {
    if (Error E = UnwindInfo.parse(Section->getContents(), ImageBase))
      return createStringError(errc::invalid_argument,
                               "cannot read the unwind table: " +
                                   toString(std::move(E)));
  }
  return Error::success();
}

} // namespace bolt
} // namespace llvm
