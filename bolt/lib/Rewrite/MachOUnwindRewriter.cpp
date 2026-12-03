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

Error MachOUnwindRewriter::read(BinaryContext &BC, uint64_t Base) {
  ImageBase = Base;

  ErrorOr<BinarySection &> Section =
      BC.getUniqueSectionByName("__TEXT,__unwind_info");
  if (Section) {
    if (Error E = UnwindInfo.parse(Section->getContents(), ImageBase))
      return createStringError(errc::invalid_argument,
                               "cannot read the unwind table: " +
                                   toString(std::move(E)));
  }
  return Error::success();
}

Expected<std::string> MachOUnwindRewriter::buildLinkedUnwindInfo() const {
  struct UnwindRange {
    uint64_t Address;
    uint64_t EndAddress;
    CompactUnwindEntry Entry;
  };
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

} // namespace bolt
} // namespace llvm
