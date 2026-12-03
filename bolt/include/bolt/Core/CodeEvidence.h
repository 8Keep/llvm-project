//===- bolt/Core/CodeEvidence.h - Evidence about input code -----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// What the input file says about its code other than through symbols and
// relocations.
//
// With relocations BOLT knows what the code of the input refers to. When
// functions are moved without them (CodeMovementMode::EntryRedirect), the
// analyses that decide which functions can move have to reason about code
// that BOLT does not disassemble: the functions that are skipped and the
// code that a linker added. This record holds what the file says about such
// code. The rewriter fills it from what its file format has; the analyses
// only read it. It is empty for an input whose rewriter does not fill it.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_CORE_CODE_EVIDENCE_H
#define BOLT_CORE_CODE_EVIDENCE_H

#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include <cassert>
#include <cstdint>
#include <utility>
#include <vector>

namespace llvm {
namespace bolt {

class CodeEvidence {
public:
  /// Record the ranges of addresses in code sections that the file marks as
  /// data. The ranges must be sorted by address and have non-decreasing end
  /// addresses (e.g. disjoint ranges, as emitted by Mach-O linkers), which
  /// hasDataInCode() relies on for binary search.
  void setDataInCode(std::vector<std::pair<uint64_t, uint64_t>> Ranges) {
    assert(llvm::is_sorted(Ranges) && "the ranges have to be sorted");
    DataInCode = std::move(Ranges);
  }

  /// Return true if the file marks bytes between \p Address and
  /// \p EndAddress as data.
  bool hasDataInCode(uint64_t Address, uint64_t EndAddress) const;

  /// Record that the data of the image has a pointer to \p Address, which is
  /// an address in a code section. The program can call the code there,
  /// branch to it, or compare the pointer with another address.
  void addPointerIntoCode(uint64_t Address) {
    PointersIntoCode.insert(Address);
  }

  /// Return the addresses in code sections that the data of the image has
  /// pointers to.
  const DenseSet<uint64_t> &getPointersIntoCode() const {
    return PointersIntoCode;
  }

  /// Record that the data of the image has a pointer to \p Address, which is
  /// the address after the last byte of a code section. A program has such
  /// a pointer if it takes the bounds of the section from the linker.
  void addPointerToCodeEnd(uint64_t Address) {
    PointersToCodeEnds.insert(Address);
  }

  /// Return the addresses after the last byte of a code section that the
  /// data of the image has pointers to.
  const DenseSet<uint64_t> &getPointersToCodeEnds() const {
    return PointersToCodeEnds;
  }

private:
  std::vector<std::pair<uint64_t, uint64_t>> DataInCode;
  DenseSet<uint64_t> PointersIntoCode;
  DenseSet<uint64_t> PointersToCodeEnds;
};

} // namespace bolt
} // namespace llvm

#endif
