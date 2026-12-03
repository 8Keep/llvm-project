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
