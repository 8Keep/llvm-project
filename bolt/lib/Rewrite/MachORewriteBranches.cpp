//===- bolt/Rewrite/MachORewriteBranches.cpp - MachO entry branches -------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Redirect the original entry of a moved function once the new code has a
// linked address within direct branch range.
//
//===----------------------------------------------------------------------===//

#include "MachORewriteInternal.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Rewrite/MachORewriteInstance.h"
#include "llvm/Support/Endian.h"

namespace llvm {
namespace bolt {

Error MachORewriteInstance::redirectEntries(uint64_t &NumRedirected) {
  for (const auto &BFI : BC->getBinaryFunctions()) {
    const BinaryFunction &F = BFI.second;
    if (!F.isEmitted() || F.isInjected())
      continue;
    const auto Branch = BC->getRawCodeHandler().encodeBranch(
        F.getAddress(), F.getOutputAddress());
    if (!Branch)
      return createRejection("the new code of " + F.getPrintName() +
                             " is outside the range of a direct branch");
    uint8_t Bytes[4];
    support::endian::write32le(Bytes, *Branch);
    Writer->addPatch(F.getAddress(), Bytes);
    ++NumRedirected;
  }
  return Error::success();
}

} // namespace bolt
} // namespace llvm
