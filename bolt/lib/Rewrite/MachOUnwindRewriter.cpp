//===- bolt/Rewrite/MachOUnwindRewriter.cpp - MachO unwind information ----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file implements the MachOUnwindRewriter class.
//
//===----------------------------------------------------------------------===//

#include "bolt/Rewrite/MachOUnwindRewriter.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Utils/CommandLineOpts.h"
#include "llvm/Support/Errc.h"

namespace llvm {
namespace bolt {

MachOUnwindRewriter::MachOUnwindRewriter() = default;
MachOUnwindRewriter::~MachOUnwindRewriter() = default;

namespace {

/// Return true if the code of \p Entry is unwound like the code of \p Previous
/// and nothing depends on where it starts: one entry of the unwind table can
/// describe both, as a linker does it. A range that has an exception table has
/// to start where its entry starts, and a personality routine can get the start
/// of the code that an entry describes from the unwinder.
bool canShareEntry(const CompactUnwindEntry &Previous,
                   const CompactUnwindEntry &Entry) {
  return !Entry.LSDA && !Previous.LSDA && !Entry.Personality &&
         !Previous.Personality && Previous.Encoding == Entry.Encoding;
}

} // anonymous namespace

Error MachOUnwindRewriter::read(BinaryContext &Context, uint64_t Base) {
  BC = &Context;
  ImageBase = Base;

  ErrorOr<BinarySection &> Section =
      BC->getUniqueSectionByName("__TEXT,__unwind_info");
  if (Section) {
    HasUnwindInfoSection = true;
    if (Error E = UnwindInfo.parse(Section->getContents(), ImageBase))
      return createStringError(errc::invalid_argument,
                               "cannot read the unwind table: " +
                                   toString(std::move(E)));
  }
  return Error::success();
}

uint64_t MachOUnwindRewriter::estimateUnwindInfoSize(
    ArrayRef<std::pair<const BinaryFunction *, UnwindRange>> Ranges,
    function_ref<bool(const BinaryFunction &)> IsEmitted,
    uint64_t NewSegmentAddress) const {
  std::vector<UnwindRange> EmittedRanges;
  uint64_t Address = std::max(NewSegmentAddress, UnwindInfo.getEndAddress());
  const uint64_t StartAddress = Address;
  for (const auto &[Function, Range] : Ranges) {
    if (!IsEmitted(*Function))
      continue;
    const uint64_t Size = Range.EndAddress - Range.Address;
    CompactUnwindEntry Entry = Range.Entry;
    Entry.LSDA = Entry.LSDA ? Address : 0;
    EmittedRanges.push_back({Address, Address + Size, Entry});
    Address += Size;
  }

  Expected<std::string> Table = buildUnwindInfo(std::move(EmittedRanges));
  if (!Table) {
    consumeError(Table.takeError());
    return UINT64_MAX;
  }
  // The sizes of the code can differ from the estimates, which can add a
  // page to the table for every piece of code that a page can describe.
  return Table->size() + 16 * ((Address - StartAddress) >> 24);
}

Expected<std::string>
MachOUnwindRewriter::buildUnwindInfo(std::vector<UnwindRange> Ranges) const {
  std::vector<CompactUnwindEntry> Entries(UnwindInfo.entries());
  const uint64_t InputEnd = std::max(ImageBase, UnwindInfo.getEndAddress());
  uint64_t LastEndAddress = InputEnd;

  llvm::sort(Ranges, [](const UnwindRange &A, const UnwindRange &B) {
    return A.Address < B.Address;
  });
  for (const UnwindRange &Range : Ranges) {
    if (Range.Address < LastEndAddress) {
      if (Range.Address < InputEnd)
        return createStringError(
            errc::invalid_argument,
            "output unwind range starts before the input unwind boundary");
      return createStringError(
          errc::invalid_argument,
          "internal error: overlapping output unwind ranges");
    }
    if (Range.Address - LastEndAddress >= opts::AlignFunctions &&
        (Entries.empty() || Entries.back().Encoding != 0 ||
         Entries.back().Address < UnwindInfo.getEndAddress()))
      Entries.push_back({LastEndAddress, 0, 0, 0});
    LastEndAddress = Range.EndAddress;
    CompactUnwindEntry Entry = Range.Entry;
    Entry.Address = Range.Address;
    if (!Entries.empty() && canShareEntry(Entries.back(), Entry) &&
        Entries.back().Address >= UnwindInfo.getEndAddress())
      continue;
    Entries.push_back(Entry);
  }

  return MachOUnwindInfo::build(Entries, LastEndAddress, ImageBase);
}

MachOUnwindRewriter::TableBudget::TableBudget(const MachOUnwindRewriter &Unwind,
                                              uint64_t NewSegmentAddress)
    : Unwind(Unwind), NewSegmentAddress(NewSegmentAddress) {
  // The new code of a function without unwind information can do without an
  // entry of the table. The other functions are candidates for being
  // skipped, starting with the ones that execute least.
  for (const BinaryFunction *Function : Unwind.BC->getOutputBinaryFunctions()) {
    auto It = Unwind.FunctionUnwindInfo.find(Function);
    if (Unwind.BC->shouldEmit(*Function) &&
        It != Unwind.FunctionUnwindInfo.end() && It->second.Encoding != 0)
      Functions.push_back(Function);
  }
  llvm::stable_sort(
      Functions, [](const BinaryFunction *A, const BinaryFunction *B) {
        return A->getKnownExecutionCount() > B->getKnownExecutionCount();
      });
  for (size_t I = 0; I < Functions.size(); ++I)
    Ranks[Functions[I]] = I;

  // The code is emitted in this order: the first fragments of the functions,
  // then the other ones. The size of the code of the input stands for the
  // size of each fragment, which is all the new code that the entries of a
  // page of the table can be apart.
  for (const bool IsMain : {true, false}) {
    for (const BinaryFunction *Function :
         Unwind.BC->getOutputBinaryFunctions()) {
      auto It = Unwind.FunctionUnwindInfo.find(Function);
      if (!Unwind.BC->shouldEmit(*Function) ||
          It == Unwind.FunctionUnwindInfo.end())
        continue;
      for (const FunctionFragment &FF : Function->getLayout().fragments())
        if (FF.isMainFragment() == IsMain && !FF.empty())
          Ranges.push_back({Function, {0, Function->getSize(), It->second}});
    }
  }
}

uint64_t MachOUnwindRewriter::TableBudget::getSize(size_t NumFunctions) const {
  return Unwind.estimateUnwindInfoSize(
      Ranges,
      [&](const BinaryFunction &Function) {
        auto It = Ranks.find(&Function);
        return It == Ranks.end() || It->second < NumFunctions;
      },
      NewSegmentAddress);
}

size_t MachOUnwindRewriter::TableBudget::fit(uint64_t Capacity) {
  auto getNumFit = [&]() {
    size_t Fit = 0, TooMany = Functions.size();
    while (Fit + 1 < TooMany) {
      const size_t Num = Fit + (TooMany - Fit) / 2;
      if (getSize(Num) <= Capacity)
        Fit = Num;
      else
        TooMany = Num;
    }
    return Fit;
  };
  size_t NumFit = getNumFit();

  // Break profile ties either in output order or in input address order.
  // The latter can keep families with the same encoding together. Score
  // both subsets in the *same* final fragment order, not their rank order.
  auto HotThenAddress = [](const BinaryFunction *A, const BinaryFunction *B) {
    if (A->getKnownExecutionCount() != B->getKnownExecutionCount())
      return A->getKnownExecutionCount() > B->getKnownExecutionCount();
    return A->getAddress() < B->getAddress();
  };
  if (NumFit + 1 < Functions.size() &&
      !llvm::is_sorted(Functions, HotThenAddress)) {
    auto InputOrder = Functions;
    llvm::sort(InputOrder, HotThenAddress);
    for (size_t I = 0; I < InputOrder.size(); ++I)
      Ranks[InputOrder[I]] = I;
    const size_t InputFit = getNumFit();
    if (InputFit > NumFit) {
      NumFit = InputFit;
      Functions = std::move(InputOrder);
    } else {
      // The ranks are those of the order of the functions.
      for (size_t I = 0; I < Functions.size(); ++I)
        Ranks[Functions[I]] = I;
    }
  }
  return NumFit;
}

Expected<std::string> MachOUnwindRewriter::buildLinkedUnwindInfo() const {
  std::vector<UnwindRange> Ranges;
  for (const auto &[Function, FunctionEntry] : FunctionUnwindInfo) {
    if (!Function->isEmitted())
      continue;
    // The encoding describes where the registers that the function saved are
    // relative to its frame. It holds for all of its code, wherever it is.
    const BinaryFunction &BF = *Function;
    for (const FunctionFragment &FF : BF.getLayout().fragments()) {
      const uint64_t Address =
          FF.isMainFragment() ? BF.getOutputAddress() : FF.getAddress();
      const uint64_t Size =
          FF.isMainFragment() ? BF.getOutputSize() : FF.getImageSize();
      if (!Size)
        continue;
      CompactUnwindEntry Entry = FunctionEntry;
      Entry.LSDA = 0;
      Ranges.push_back({Address, Address + Size, Entry});
    }
  }
  return buildUnwindInfo(std::move(Ranges));
}

} // namespace bolt
} // namespace llvm
