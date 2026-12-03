//===- bolt/Rewrite/MachORewriteBranches.cpp - MachO entry branches -------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file implements the MachORewriteInstance member functions for the
// branches between the code of the input and the new code: which code reads the
// register that a long-jump stub changes, and the redirection of the original
// entries to the new code by a direct branch.
//
//===----------------------------------------------------------------------===//

#include "MachORewriteInternal.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Passes/FarStubSafety.h"
#include "bolt/Rewrite/MachORewriteInstance.h"
#include "bolt/Utils/CommandLineOpts.h"
#include "llvm/Support/Endian.h"

namespace opts {

using namespace llvm;
using IndirectTargets = bolt::FarStubSafety::IndirectTargets;

cl::opt<IndirectTargets> MachOIndirectTargetsReadX16(
    "macho-indirect-targets-read-x16",
    cl::desc("the code of a Mach-O input file that is reached through a "
             "register and assumed to read x16, which a long-jump stub "
             "changes: a function that branches to such "
             "code is skipped"),
    cl::init(IndirectTargets::KeepCallRules),
    cl::values(
        clEnumValN(IndirectTargets::KeepCallRules, "none",
                   "no code: it keeps the rules for calls, as the code that "
                   "compilers generate does"),
        clEnumValN(IndirectTargets::BranchTargetsMayRead, "branches",
                   "the code that a branch through a register goes to"),
        clEnumValN(IndirectTargets::AllMayRead, "all",
                   "the code that a branch or a call through a register goes "
                   "to")),
    cl::cat(BoltCategory));

} // namespace opts

namespace llvm {
namespace bolt {

/// Return the reason that is reported to the user for a function that cannot
/// use a stub for a far branch because \p Reader can read x16.
static SkipReason getSkipReason(FarStubSafety::ScratchRegReader Reader) {
  switch (Reader) {
  case FarStubSafety::ScratchRegReader::BranchTarget:
    return SkipReason::BranchToScratchRegReader;
  case FarStubSafety::ScratchRegReader::Caller:
    return SkipReason::CallerReadsScratchReg;
  }
  llvm_unreachable("unknown reader");
}

void MachORewriteInstance::checkFarBranches() {
  // A call that does not reach its target loads the address of the target into
  // the link register, which the call sets anyway. A branch to other code that
  // does not reach its target goes through a stub that loads the address into
  // x16, like the stubs that a linker inserts. Unlike a linker, BOLT separates
  // code that an assembly source has in one file, where a function can pass a
  // value in that register to the code it branches to. Such a function is
  // skipped, whether the code it branches to is emitted or not: that can still
  // change, and so can the distance. What the code that a branch or a call
  // through a register goes to does is not known, and the option says what it
  // is assumed to do.
  FarStubSafety Safety(*BC, opts::MachOIndirectTargetsReadX16,
                       getSystemCallNumberReg());
  FarStubsAreSafe = false;
  // Allow for the alignment of the new text and the padding between its
  // sections, in addition to the instructions that relaxation can add.
  uint64_t MaxNewCodeSize = BC->AlignText + 16 * Writer->getPageSize();
  for (const BinaryFunction *Function : BC->getOutputBinaryFunctions())
    if (BC->shouldEmit(*Function))
      MaxNewCodeSize += FarStubSafety::getMaxNewCodeSizeWithStubs(*Function);
  if (!Safety.mayNeedFarStubs(NewSegmentAddress, MaxNewCodeSize))
    return;

  const std::vector<
      std::pair<BinaryFunction *, FarStubSafety::ScratchRegReader>>
      Functions = Safety.findUnsafeFarBranches();
  for (const auto &[Function, Reader] : Functions)
    skipFunction(*Function, getSkipReason(Reader));
  FarStubsAreSafe = true;
  if (Functions.empty())
    return;

  removeSkippedFromOutput();
}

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
