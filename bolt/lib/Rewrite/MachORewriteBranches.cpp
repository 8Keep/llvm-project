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
// register that a long-jump stub changes, where the landing areas of the new
// segment are, and the redirection of the original entries to the new code.
//
//===----------------------------------------------------------------------===//

#include "MachORewriteInstrumentation.h"
#include "MachORewriteInternal.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Core/MCPlusBuilder.h"
#include "bolt/Passes/EntryRedirect.h"
#include "bolt/Passes/FarStubSafety.h"
#include "bolt/Rewrite/MachORewriteInstance.h"
#include "bolt/Rewrite/MachOWriter.h"
#include "bolt/RuntimeLibs/InstrumentationRuntimeLibrary.h"
#include "bolt/Utils/CommandLineOpts.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/Errc.h"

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

uint64_t getLeadingLandingsSize(uint64_t NumFunctions, uint64_t CodeSize,
                                uint64_t IslandRoom,
                                const RawCodeHandler &RawCode) {
  const uint64_t Reach = RawCode.getBranchRange().Backward;
  const RawCodeHandler::RedirectLayout &Redirect = RawCode.getRedirectLayout();
  const uint64_t Slots =
      std::min(NumFunctions, IslandRoom / Redirect.IslandSize);
  if (Slots && (CodeSize >= Reach / 2 || NumFunctions >= Reach / 1024))
    return Slots * Redirect.LandingSize;
  return 0;
}

SmallVector<EntryRedirect::Bank, 2>
getLandingBanks(ArrayRef<std::pair<uint64_t, uint64_t>> LandingAreas,
                uint64_t LayoutStartAddress) {
  using namespace EntryRedirect;
  SmallVector<Bank, 2> Landings;
  for (auto [Begin, Size] : LandingAreas)
    Landings.push_back({Begin, Begin + Size,
                        Begin + Size == LayoutStartAddress
                            ? BankFill::FromHigh
                            : BankFill::FromLow});
  return Landings;
}

Error MachORewriteInstance::prepareLandingAreas() {
  // LongJmp estimates branch reach using LayoutStartAddress. If a leading
  // bank is needed, reserve it before relaxation; inserting it afterwards
  // can invalidate branches from moved callers back to original functions.
  const uint64_t Reach = BC->getRawCodeHandler().getBranchRange().Backward;
  uint64_t Count = 0, Bytes = 0;
  bool Far = false;
  for (const BinaryFunction *F : BC->getOutputBinaryFunctions()) {
    if (!BC->shouldEmit(*F) || F->isInjected() || !F->hasCFG())
      continue;
    ++Count;
    Bytes += F->getSize();
    Far |= NewSegmentAddress >= F->getAddress() &&
           NewSegmentAddress - F->getAddress() >= Reach;
  }
  countInstrumentationEntries(Count, Far);
  // Place optional call targets at the front of __BOLT. Otherwise a stub near
  // the end of a large original __text could require a 128 MiB detour just
  // because instrumented code grew. Reserve this prefix *before* relaxation.
  uint64_t Front = NewSegmentAddress, FarHooks = 0;
  if (hasFrontHooks()) {
    Expected<uint64_t> Hooks = placeFrontInstrumentationHooks(Front);
    if (!Hooks)
      return Hooks.takeError();
    FarHooks = *Hooks;
    Far |= FarHooks != 0;
  }
  // Always retain a front landing option for large functions/images, even
  // when instrumentation or splitting is what finally makes the copy far.
  if (!Count || !Unwind.hasInputTable() || (!Far && Bytes < Reach / 2))
    return Error::success();
  // The linked table may fit with named code even if the estimate did not.
  // Don't lose a landing option that we can't add again after relaxation.
  Expected<MachOWriter::LayoutPlan> Named = planLayout(1);
  if (!Named)
    return Named.takeError();
  const RawCodeHandler &RawCode = BC->getRawCodeHandler();
  uint64_t Size =
      getLeadingLandingsSize(Count, Bytes, Named->Islands.Size, RawCode);
  // An image that is too small for a landing for each function gets one for
  // each hook that is far, and not more than there is room for islands.
  if (Bytes < Reach / 2 && Count < Reach / 1024) {
    const RawCodeHandler::RedirectLayout &Redirect =
        RawCode.getRedirectLayout();
    Size = std::min(FarHooks, Named->Islands.Size / Redirect.IslandSize) *
           Redirect.LandingSize;
  }
  if (Size) {
    if (Size > UINT64_MAX - Front)
      return createRejection(
          "Mach-O landing bank VM address overflow",
          errorCodeToError(make_error_code(errc::result_out_of_range)));
    LandingAreas.emplace_back(Front, Size);
    BC->LayoutStartAddress = Front + Size;
  }
  return Error::success();
}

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
  // The code of the instrumentation runtime library is linked later. The
  // bound is 0 for a library that is missing: such a run ends when the
  // library is linked.
  if (opts::Instrument)
    RuntimeLibrarySize =
        InstrumentationRuntimeLibrary::get(*BC).getRuntimeSizeBound(ToolPath);
  // No branch needs a stub if a branch reaches the code of the input from
  // the end of the new code, however large the stubs of its own make it.
  uint64_t MaxNewCodeSize = 0;
  for (const BinaryFunction *Function : BC->getOutputBinaryFunctions())
    if (BC->shouldEmit(*Function))
      MaxNewCodeSize += FarStubSafety::getMaxNewCodeSizeWithStubs(*Function);
  if (!Safety.mayNeedFarStubs(NewSegmentAddress,
                              getMaxNewCodeEnd(MaxNewCodeSize) -
                                  NewSegmentAddress))
    return;

  const std::vector<
      std::pair<BinaryFunction *, FarStubSafety::ScratchRegReader>>
      Functions = Safety.findUnsafeFarBranches();
  for (const auto &[Function, Reader] : Functions) {
    FunctionsSkippedForFarStubs.push_back(
        {Function->getAddress(),
         FarStubSafety::getMaxNewCodeSizeWithStubs(*Function)});
    skipFunction(*Function, getSkipReason(Reader));
  }
  FarStubsAreSafe = true;
  if (Functions.empty())
    return;

  removeSkippedFromOutput();
}

Error MachORewriteInstance::redirectEntries(std::string &Code,
                                            std::string BaseTable,
                                            uint64_t &NumRedirected) {
  using namespace EntryRedirect;
  const RawCodeHandler &RawCode = BC->getRawCodeHandler();
  std::vector<Entry> Entries;
  // The functions of the entries that have counters, in their order.
  std::vector<bool> HasCounters;
  bool NeedsIslands = false;
  for (const auto &BFI : BC->getBinaryFunctions()) {
    const BinaryFunction &F = BFI.second;
    if (!F.isEmitted() || F.isInjected())
      continue;
    Entries.push_back(
        {F.getAddress(), F.getOutputAddress(), F.getKnownExecutionCount()});
    HasCounters.push_back(InstrumentedFunctions.count(&F));
    NeedsIslands |=
        !RawCode.encodeBranch(F.getAddress(), F.getOutputAddress()).has_value();
  }
  // The functions are emitted, after every pass: look once more for
  // functions with counters that are not among them.
  if (opts::Instrument) {
    const InstrumentedCount Count = countInstrumentedFunctions(
        [](const BinaryFunction &Function) { return Function.isEmitted(); });
    if (Count.NumWithCounters && Count.NumNotInOutput == Count.NumWithCounters)
      return createStringError(
          errc::not_supported,
          "no eligible functions for Mach-O instrumentation: none of the " +
              Twine(Count.NumWithCounters) +
              " functions with counters gets new code" +
              (NumWithoutTableRoom
                   ? ". The unwind table has no room for the new code of " +
                         Twine(NumWithoutTableRoom) + " of them" +
                         getAdviceForAll(/*ForTable=*/true).asNextSentence()
                   : Twine()));
    // With --macho-instrument-partial the functions that the unwind table
    // has no room for are not emitted either. limitUnwindInfo() has counted
    // them.
    NumWithoutNewCode = Count.NumNotInOutput -
                        std::min(Count.NumNotInOutput, NumWithoutTableRoom);
    if (NumWithoutNewCode && !opts::MachOInstrumentPartial)
      return rejectFunctionsWithoutNewCode(NumWithoutNewCode,
                                           Count.NumWithCounters);
  }
  if (Entries.empty() && opts::Instrument)
    return createStringError(
        errc::not_supported,
        "no eligible functions for Mach-O instrumentation");

  const size_t NumFunctions = Entries.size();
  const size_t ExitEnd = addInstrumentationEntries(Entries, NeedsIslands);
  Expected<MachOWriter::LayoutPlan> LayoutOrErr =
      planLayout(CodeSections, BaseTable.size());
  if (!LayoutOrErr)
    return LayoutOrErr.takeError();
  const MachOWriter::LayoutPlan &Layout = *LayoutOrErr;
  if (!Layout.Fits)
    return createStringError(
        errc::no_space_on_device,
        "the unwind table for the new code needs " + Twine(BaseTable.size()) +
            " bytes in the __TEXT segment, " + Twine(Layout.UnwindCapacity) +
            " are free" + getAdviceForAll(/*ForTable=*/true).asNextSentence());

  const SmallVector<Bank, 2> Landings =
      getLandingBanks(LandingAreas, BC->LayoutStartAddress);
  auto headerBank = [&](MachOWriter::HeaderPadding Pad) {
    uint64_t Begin = alignTo<4>(Pad.Address);
    uint64_t End = alignDown(Pad.Address + Pad.Size, 4);
    // Leave room for a load command that a tool adds to the output later,
    // like install_name_tool does.
    if (Pad.Size >= 2048)
      Begin += HeaderReserve;
    return Bank{std::min(Begin, End), End, BankFill::FromHigh};
  };
  Bank Header;
  if (NeedsIslands && CodeSections && Unwind.hasInputTable() &&
      !Landings.empty())
    Header = headerBank(Layout.Islands);
  // True if a bank was given up because the unwind table has no room for
  // the entries that describe the banks.
  bool TableLacksRoom = false;
  std::string Table;
  Plan Routes;
  // Adding bank descriptors can enlarge the unwind table itself. Allocate
  // from the high end, intersect successive offers, and never let a branch
  // island consume space required by the final serialized table.
  for (unsigned Attempt = 0;; ++Attempt) {
    auto P = planRoutes(Entries, Header, Landings, RawCode);
    if (!P)
      return P.takeError();
    Routes = std::move(*P);
    if (Routes.count(RouteKind::Invalid))
      return createStringError(
          errc::invalid_argument,
          "internal error: invalid or aliased Mach-O entry redirection");
    if (!Routes.count(RouteKind::Island)) {
      Table = std::move(BaseTable);
      break;
    }
    SmallVector<std::pair<uint64_t, uint64_t>, 3> Ranges;
    Ranges.emplace_back(Routes.IslandUse.Begin, Routes.IslandUse.End);
    for (const auto &Use : Routes.LandingUse)
      if (Use.Begin < Use.End)
        Ranges.emplace_back(Use.Begin, Use.End);
    Expected<std::string> WithBanks = buildLinkedUnwindInfo(Ranges);
    if (!WithBanks)
      return WithBanks.takeError();
    Table = std::move(*WithBanks);
    Expected<MachOWriter::LayoutPlan> Final =
        planLayout(CodeSections, Table.size(), Routes.IslandUse.Code.size());
    if (!Final)
      return Final.takeError();
    Bank Offer = headerBank(Final->Islands);
    if (Final->Fits && Offer.Begin <= Routes.IslandUse.Begin &&
        Routes.IslandUse.End <= Offer.End)
      break;
    TableLacksRoom |= Final->UnwindCapacity < Table.size();
    Header.Begin = std::max(Header.Begin, Offer.Begin);
    Header.End = std::min(Header.End, Offer.End);
    if (Header.Begin >= Header.End)
      Header = {};
    if (Attempt >= 4 && Header.Begin < Header.End) {
      return createStringError(
          errc::no_space_on_device,
          "branch island and unwind table layout did not converge" +
              getAdviceForAll(/*ForTable=*/false).asNextSentence());
    }
  }

  // What the routes say about the entries that are not redirected, for the
  // messages from here on. More room does not help an entry without a landing
  // in reach. A reason that is given alone, for an image that has the room, is
  // about the reach of the islands: it is not the reason for entries that still
  // lack room or that have no landing in reach.
  NumEntriesWithoutLandingInReach = Routes.count(RouteKind::LandingReach) +
                                    Routes.count(RouteKind::AdrpReach);
  NumEntriesWithoutLanding = Routes.count(RouteKind::LandingCapacity);
  EntriesLackMoreThanReach = Routes.count(RouteKind::IslandCapacity) ||
                             NumEntriesWithoutLanding ||
                             NumEntriesWithoutLandingInReach;
  Expected<InstrumentationRedirects> Hooks = checkInstrumentationRedirects(
      Entries, Routes, NumFunctions, ExitEnd, Layout, Table);
  if (!Hooks)
    return Hooks.takeError();
  const uint64_t DirectHooks = Hooks->DirectHooks;
  const uint64_t IslandHooks = Hooks->IslandHooks;
  for (auto [I, R] : enumerate(Routes.Routes)) {
    if (!R.isRedirected())
      continue;
    uint8_t Branch[4];
    support::endian::write32le(Branch, R.Branch);
    Writer->addPatch(Entries[I].OldAddress, Branch);
  }
  // Name the tail only if its extra header fits with the exact table and
  // every chosen redirect, including a partial bank or protected entry stub.
  if (CodeSections == 1 && NewCodeEndAddress < NewSegmentEndAddress) {
    Expected<MachOWriter::LayoutPlan> Split =
        planLayout(2, Table.size(), Routes.IslandUse.Code.size());
    if (!Split)
      return Split.takeError();
    const Bank Offer = headerBank(Split->Islands);
    if (Split->Fits && (Routes.IslandUse.Code.empty() ||
                        (Offer.Begin <= Routes.IslandUse.Begin &&
                         Routes.IslandUse.End <= Offer.End)))
      CodeSections = 2;
  }
  if (!Routes.IslandUse.Code.empty())
    Writer->setHeaderPaddingBytes(
        Routes.IslandUse.Begin,
        toStringRef(ArrayRef<uint8_t>(Routes.IslandUse.Code)).str());
  for (const auto &Use : Routes.LandingUse) {
    if (Use.Code.empty())
      continue;
    uint64_t Offset = Use.Begin - NewSegmentAddress;
    if (Use.Begin < NewSegmentAddress || Offset > Code.size() ||
        Use.Code.size() > Code.size() - Offset)
      return createStringError(
          errc::invalid_argument,
          "internal error: Mach-O landing bank outside the new code segment");
    memcpy(Code.data() + Offset, Use.Code.data(), Use.Code.size());
  }
  NumRedirected = Routes.getNumRedirected() - DirectHooks - IslandHooks;
  uint64_t Missed = NumFunctions - NumRedirected;
  BC->outs() << "BOLT-INFO: entry redirects: "
             << Routes.count(RouteKind::Direct) - DirectHooks << " direct, "
             << Routes.count(RouteKind::Island) - IslandHooks
             << " via branch islands, " << Missed << " not redirected\n";
  if (Missed) {
    // An image without a bank of branch islands lacks what a bank needs, and
    // none of its entries is out of reach of a branch island. Report what it
    // lacks.
    StringRef NoBank;
    if (Header.Begin == Header.End) {
      if (!Unwind.hasInputTable())
        NoBank = "no branch island for an input without an unwind table";
      else if (!CodeSections)
        NoBank = "no branch island for new code without a section";
      else if (TableLacksRoom)
        NoBank = "no room in the unwind table for the entries of the branch "
                 "islands";
      else if (RoomForAllFunctions && RoomForAllFunctions->HeaderPad &&
               RoomForAllFunctions->NoIslandsReason.empty())
        NoBank = "no room in the header padding for a section of branch "
                 "islands";
    }
    for (auto K : {RouteKind::IslandCapacity, RouteKind::LandingCapacity,
                   RouteKind::IslandReach, RouteKind::LandingReach,
                   RouteKind::AdrpReach})
      if (auto N = Routes.count(K))
        BC->outs() << "BOLT-INFO:   " << N << " entries: "
                   << (K == RouteKind::IslandReach && !NoBank.empty()
                           ? NoBank
                           : getRouteKindName(K))
                   << '\n';
    // What makes room for the islands of all entries, if anything does.
    const RoomAdvice Advice = getAdviceForAll(/*ForTable=*/false);
    // The calls through an entry that is not redirected run the code of the
    // input, which has no counters. The new code of a function that the
    // instrumentation pass left as it was has none either.
    uint64_t NumWithCounters = 0;
    uint64_t NumMissedWithCounters = 0;
    for (size_t I = 0; I < NumFunctions; ++I) {
      NumWithCounters += HasCounters[I];
      NumMissedWithCounters +=
          HasCounters[I] && !Routes.Routes[I].isRedirected();
    }
    if (opts::Instrument && NumRedirected) {
      if (NumMissedWithCounters && !opts::MachOInstrumentPartial) {
        return createRejection(
            "Mach-O instrumentation: " + Twine(NumMissedWithCounters) +
            " out of " + Twine(NumWithCounters) +
            " functions with counters cannot have their original entry "
            "redirected to the new code: calls through these entries would "
            "run the original code, which has no counters. The lines of the "
            "instrumentation pass above count the functions and the "
            "counters that it prepared. " +
            Advice.orElse("pass --macho-instrument-partial for a profile "
                          "without the execution of that code"));
      }
      // warnAboutPartialProfile() reports them at the end of the run.
      NumEntriesNotRedirected = NumMissedWithCounters;
    } else if (!opts::Instrument && !NumRedirected) {
      BC->errs() << "BOLT-WARNING: no entry was redirected: the output runs "
                    "the code of the input";
      if (!Advice.Text.empty())
        BC->errs() << ". " << Advice.Text;
      BC->errs() << '\n';
    } else if (!opts::Instrument && !Advice.Text.empty()) {
      BC->outs() << "BOLT-INFO: " << Advice.asLine() << '\n';
    }
    if (opts::Instrument && !NumRedirected)
      return createStringError(
          errc::not_supported,
          "no instrumented function is reachable through a direct branch or "
          "branch island" +
              (Advice.Text.empty() ? std::string() : ". " + Advice.Text));
  }
  if (ExitHooks)
    printInstrumentationRedirects(*Hooks, Routes, ExitEnd);
  if (!Table.empty())
    Writer->setUnwindInfo(std::move(Table));
  return Error::success();
}

} // namespace bolt
} // namespace llvm
