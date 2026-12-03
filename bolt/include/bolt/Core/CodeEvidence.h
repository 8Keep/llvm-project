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
  /// Record that the code at \p Address is a stub that a linker created for the
  /// calls to a function of another image. Such code loads the address of the
  /// function into the register that the ABI reserves for it and branches
  /// there; it reads no register and no flag that it is entered with.
  void addImportStub(uint64_t Address) { ImportStubs.insert(Address); }

  /// Return true if the code at \p Address is a stub for a function of
  /// another image.
  bool isImportStub(uint64_t Address) const {
    return ImportStubs.count(Address);
  }

  /// Record that the stub that starts at \p Address is for a function that the
  /// image imports from a library which the rewriter classifies as a system
  /// library. Analyses use this for the functions that they know by name: a
  /// function of the same name in a library of the program can be another
  /// function.
  void addSystemImport(uint64_t Address) { SystemImports.insert(Address); }

  /// Return true if the stub that starts at \p Address was recorded as an
  /// import from a system library.
  bool isSystemImport(uint64_t Address) const {
    return SystemImports.count(Address);
  }

  /// A range of addresses that the file describes, for example with an entry
  /// of an unwind table. It ends where the next range starts.
  struct Range {
    uint64_t Address;
    /// The file says that the bytes of the range are instructions.
    bool IsCode;
    /// The file says that a function starts where the range starts.
    bool IsFunctionStart;
  };

  /// Record the ranges that the file describes, in address order, and the
  /// address at which the last one ends.
  void setRanges(std::vector<Range> Ranges, uint64_t EndAddress);

  /// Return true if the file says that the bytes at \p Address are
  /// instructions.
  bool isKnownCode(uint64_t Address) const;

  /// Return true if the file says that the code at the two addresses belongs to
  /// different functions, whatever the symbols say: a function starts after the
  /// lower address and not after the higher one, or the higher address is after
  /// everything that the file describes and the lower one is in code that it
  /// describes.
  bool areInDifferentFunctions(uint64_t From, uint64_t To) const;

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
  /// Return the range that \p Address is in, if there is one.
  const Range *getRangeFor(uint64_t Address) const;

  DenseSet<uint64_t> ImportStubs;
  DenseSet<uint64_t> SystemImports;
  std::vector<Range> Ranges;
  uint64_t RangesEndAddress{0};
  std::vector<std::pair<uint64_t, uint64_t>> DataInCode;
  DenseSet<uint64_t> PointersIntoCode;
  DenseSet<uint64_t> PointersToCodeEnds;
};

} // namespace bolt
} // namespace llvm

#endif
