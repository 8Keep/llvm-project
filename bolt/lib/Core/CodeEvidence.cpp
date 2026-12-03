//===- bolt/Core/CodeEvidence.cpp - Evidence about input code -------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "bolt/Core/CodeEvidence.h"
#include "llvm/ADT/STLExtras.h"

namespace llvm {
namespace bolt {

void CodeEvidence::setRanges(std::vector<Range> NewRanges,
                             uint64_t EndAddress) {
  assert(llvm::is_sorted(NewRanges,
                         [](const Range &A, const Range &B) {
                           return A.Address < B.Address;
                         }) &&
         "the ranges have to be sorted");
  Ranges = std::move(NewRanges);
  RangesEndAddress = EndAddress;
}

const CodeEvidence::Range *CodeEvidence::getRangeFor(uint64_t Address) const {
  if (Address >= RangesEndAddress)
    return nullptr;
  auto It =
      llvm::upper_bound(Ranges, Address, [](uint64_t Address, const Range &R) {
        return Address < R.Address;
      });
  if (It == Ranges.begin())
    return nullptr;
  return &*std::prev(It);
}

bool CodeEvidence::isKnownCode(uint64_t Address) const {
  const Range *R = getRangeFor(Address);
  return R && R->IsCode;
}

bool CodeEvidence::areInDifferentFunctions(uint64_t From, uint64_t To) const {
  if (From > To)
    std::swap(From, To);
  auto It =
      llvm::upper_bound(Ranges, From, [](uint64_t Address, const Range &R) {
        return Address < R.Address;
      });
  for (; It != Ranges.end() && It->Address <= To; ++It)
    if (It->IsFunctionStart)
      return true;
  // The description of the file ends where the code that it describes ends.
  if (To < RangesEndAddress)
    return false;
  return isKnownCode(From);
}

bool CodeEvidence::hasDataInCode(uint64_t Address, uint64_t EndAddress) const {
  const auto Data = llvm::lower_bound(
      DataInCode, Address,
      [](const std::pair<uint64_t, uint64_t> &Region, uint64_t Address) {
        return Region.second <= Address;
      });
  return Data != DataInCode.end() && Data->first < EndAddress;
}

} // namespace bolt
} // namespace llvm
