//===- bolt/Rewrite/MachORewriteUnwind.cpp - MachO unwind information -----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file implements the MachORewriteInstance member functions that deal with
// unwind information: they read the unwind table and the DWARF CFI of the
// input, check the exception tables and the personality routines of the
// functions, and build the unwind table of the output.
//
//===----------------------------------------------------------------------===//

#include "MachORewriteInternal.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Rewrite/MachORewriteInstance.h"
#include <optional>
#include <string>
#include <utility>

namespace llvm {
namespace bolt {

Error MachORewriteInstance::readUnwindInfo() {
  if (Error E = Unwind.read(*BC, ImageBase))
    return createRejection(toString(std::move(E)));
  return Error::success();
}

Error MachORewriteInstance::checkPersonalities() {
  const auto &FunctionUnwindInfo = Unwind.getFunctionEntries();
  const DenseSet<uint64_t> Pointers = Unwind.getPersonalitiesWithTables();
  if (Pointers.empty())
    return Error::success();

  // The symbols of other images that the image binds the pointers to.
  Expected<DenseMap<uint64_t, StringRef>> Names =
      DyldInfo.getBoundNames(Pointers);
  if (!Names)
    return createRejection(
        "cannot read the pointers in the data of the image: " +
        toString(Names.takeError()));

  // BOLT writes exception tables in the format of the C++ runtime.
  const DenseSet<uint64_t> Unknown = Unwind.findUnknownPersonalities(*Names);
  for (auto &BFI : BC->getBinaryFunctions()) {
    auto It = FunctionUnwindInfo.find(&BFI.second);
    if (It != FunctionUnwindInfo.end() && It->second.LSDA &&
        It->second.Personality && Unknown.count(It->second.Personality))
      skipFunction(BFI.second, SkipReason::UnknownPersonality);
  }
  return Error::success();
}

void MachORewriteInstance::limitPersonalities() {
  const auto &FunctionUnwindInfo = Unwind.getFunctionEntries();
  const SmallVector<uint64_t, MachOUnwindRewriter::MaxPersonalities>
      Personalities = Unwind.selectPersonalities();
  for (auto &BFI : BC->getBinaryFunctions()) {
    auto It = FunctionUnwindInfo.find(&BFI.second);
    if (It != FunctionUnwindInfo.end() && It->second.Personality &&
        !is_contained(Personalities, It->second.Personality))
      skipFunction(BFI.second, SkipReason::TooManyPersonalities);
  }
}

Error MachORewriteInstance::limitUnwindInfo() {
  // An input without an unwind section still needs a legal segment layout.
  // It has no table capacity to budget, and its ordinary copies need none.

  MachOUnwindRewriter::TableBudget Budget(Unwind, NewSegmentAddress);
  const size_t NumFunctions = Budget.getNumFunctions();

  const uint64_t Size =
      Unwind.hasInputTable() ? Budget.getSize(NumFunctions) : 0;
  Expected<CodeSectionPlan> PlanOrErr = planCodeSections(Size);
  if (!PlanOrErr)
    return PlanOrErr.takeError();
  const CodeSectionPlan &Plan = *PlanOrErr;
  const uint64_t Capacity = Plan.UnwindCapacity;
  if (Size <= Capacity)
    return requireCodeSection(Plan);

  size_t NumFit = 0;
  if (Budget.getSize(0) > Capacity) {
    // No room for a table that differs from that of the input. New code
    // that follows all the code that the table describes has no unwind
    // information, which is right for the functions that have none.
    KeepsInputUnwindInfo = true;
  } else {
    NumFit = Budget.fit(Capacity);
  }

  BC->outs() << "BOLT-INFO: the unwind table has room for the new code of "
             << NumFit << " out of " << NumFunctions
             << " functions that have unwind information";
  Expected<std::optional<std::string>> Option = getHeaderPadForAll(Plan);
  if (!Option)
    return Option.takeError();
  if (*Option)
    BC->outs() << ". Link the input with " << **Option
               << " for a table that describes all of them";
  BC->outs() << '\n';
  for (const BinaryFunction *Function :
       Budget.getFunctions().drop_front(NumFit))
    skipFunction(const_cast<BinaryFunction &>(*Function),
                 SkipReason::NoRoomInUnwindTable);

  removeSkippedFromOutput();
  return requireCodeSection(Plan);
}

Expected<std::string>
MachORewriteInstance::buildLinkedUnwindInfo(BankRanges Banks) const {
  return Unwind.buildLinkedUnwindInfo(*Linker, NewSegmentAddress, Banks);
}

} // namespace bolt
} // namespace llvm
