//===- bolt/Rewrite/MachODyldInternal.h - Reading dyld metadata -*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Declarations that the readers of the metadata of dyld share: the error that
// they return, a check of ranges, and readers of numbers and strings that stay
// inside their input.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_LIB_REWRITE_MACHODYLDINTERNAL_H
#define BOLT_LIB_REWRITE_MACHODYLDINTERNAL_H

#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Support/Errc.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/LEB128.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace llvm {
namespace bolt {

constexpr uint64_t PointerSize = 8;

inline Error dyldError(const Twine &Message) {
  return createStringError(errc::invalid_argument,
                           "Mach-O dyld metadata: " + Message);
}

inline bool fits(uint64_t Offset, uint64_t Size, uint64_t Limit) {
  return Offset <= Limit && Size <= Limit - Offset;
}

// Limit every LEB to the maximum encoding length of a 64-bit value. In
// particular, never let a terminal's LEB borrow bytes from the child table.
inline bool readLEB(StringRef &In, uint64_t &Value, bool Signed = false) {
  if (In.empty())
    return false;
  const auto *P = reinterpret_cast<const uint8_t *>(In.data());
  const uint8_t *End = P + std::min<size_t>(In.size(), 10);
  const char *Err = nullptr;
  unsigned N;
  Value = Signed ? uint64_t(decodeSLEB128(P, &N, End, &Err))
                 : decodeULEB128(P, &N, End, &Err);
  // Old versions of Apple's classic linker (ld64) sometimes zero-extend a
  // negative bind addend: bit 63 is encoded as a final 0x01 instead of the
  // signed 0x7f. Only retry after a signed decode fails, so short negative
  // SLEBs still get sign-extended.
  if (Signed && Err) {
    Err = nullptr;
    Value = decodeULEB128(P, &N, End, &Err);
  }
  if (Err)
    return false;
  In = In.drop_front(N);
  return true;
}

inline bool readCString(StringRef &In, StringRef &S) {
  size_t End = In.find('\0');
  if (End == StringRef::npos)
    return false;
  S = In.take_front(End);
  In = In.drop_front(End + 1);
  return true;
}

} // namespace bolt
} // namespace llvm

#endif
