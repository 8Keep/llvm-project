//===- bolt/Passes/LoadsFromCode.cpp - Code that is read as data ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "bolt/Passes/LoadsFromCode.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Core/RawCodeHandler.h"
#include "bolt/Passes/InstructionRuns.h"
#include "llvm/ADT/SmallVector.h"

namespace llvm {
namespace bolt {

void LoadsFromCode::scan(const BinaryContext &BC) {
  auto isCode = [&](uint64_t Address) {
    ErrorOr<const BinarySection &> Section = BC.getSectionForAddress(Address);
    return Section && Section->isText();
  };

  // The loads of data in code sections that the code appears to perform. Bytes
  // that are not instructions can look like instructions, and a register can
  // have another value at a load than the address that was last put into it.
  // Such a finding only keeps BOLT from changing the bytes: a function is
  // skipped, or a requested profile dump function is rejected.
  const RawCodeHandler &RawCode = BC.getRawCodeHandler();
  SmallVector<RawCodeHandler::LoadedBytes, 16> Loads;
  // Add the ranges of the loads in Loads that are from code.
  auto addLoadedRanges = [&]() {
    for (const RawCodeHandler::LoadedBytes &Load : Loads) {
      uint64_t End = Load.Address + Load.Size;
      // Where a table ends is not known: assume that the bytes from the load up
      // to the end of the function that contains the address of the table are
      // read, with the padding after the function.
      if (Load.Table)
        if (const BinaryFunction *Table = BC.getBinaryFunctionContainingAddress(
                *Load.Table, /*CheckPastEnd=*/false, /*UseMaxSize=*/true))
          End = std::max(End, Table->getAddress() + Table->getMaxSize());
      if (isCode(Load.Address) || isCode(End - 1))
        LoadedRanges.emplace_back(Load.Address, End);
    }
  };
  auto addLoads = [&](ArrayRef<uint8_t> Code, uint64_t Address) {
    Loads.clear();
    RawCode.findLoads(Code, Address, Loads);
    addLoadedRanges();
  };
  for (const auto &BFI : BC.getBinaryFunctions()) {
    const BinaryFunction &Function = BFI.second;
    ErrorOr<ArrayRef<uint8_t>> Data = Function.getData();
    if (Data)
      addLoads(ArrayRef<uint8_t>(Data->data(), Function.getSize()),
               Function.getAddress());
  }
  // The address can also be from before a branch to the code of the
  // load.
  forEachBranchContinuation(
      BC, [&](ArrayRef<uint8_t> BranchCode, uint64_t BranchCodeAddress,
              ArrayRef<uint8_t> TargetCode, uint64_t TargetAddress) {
        Loads.clear();
        RawCode.findLoadsAcrossBranch(BranchCode, BranchCodeAddress, TargetCode,
                                      TargetAddress, Loads);
        addLoadedRanges();
      });

  // Merge the ranges that overlap.
  llvm::sort(LoadedRanges);
  size_t NumRanges = 0;
  for (const std::pair<uint64_t, uint64_t> &Range : LoadedRanges) {
    if (NumRanges && Range.first <= LoadedRanges[NumRanges - 1].second)
      LoadedRanges[NumRanges - 1].second =
          std::max(LoadedRanges[NumRanges - 1].second, Range.second);
    else
      LoadedRanges[NumRanges++] = Range;
  }
  LoadedRanges.resize(NumRanges);
}

bool LoadsFromCode::isLoaded(uint64_t Address, uint64_t EndAddress) const {
  // LoadedRanges is sorted and has no range that contains another one.
  auto Loaded = llvm::partition_point(
      LoadedRanges, [&](const std::pair<uint64_t, uint64_t> &Range) {
        return Range.second <= Address;
      });
  return Loaded != LoadedRanges.end() && Loaded->first < EndAddress;
}

} // namespace bolt
} // namespace llvm
