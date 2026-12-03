//===- bolt/Rewrite/MachORewriteUnwind.cpp - MachO unwind information -----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Steps of the Mach-O rewriter that use unwind information from the input.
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
  if (Budget.getSize(0) <= Capacity)
    NumFit = Budget.fit(Capacity);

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

} // namespace bolt
} // namespace llvm
