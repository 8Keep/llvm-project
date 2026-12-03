//===- bolt/Passes/InstructionRuns.cpp - Words that can be code -----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "bolt/Passes/InstructionRuns.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/RawCodeHandler.h"
#include "llvm/Support/Endian.h"
#include <optional>
#include <vector>

namespace llvm {
namespace bolt {

namespace {

/// The words of a section: the bytes from the first address that is a
/// multiple of 4 on.
struct SectionWords {
  uint64_t Address;
  ArrayRef<uint8_t> Words;

  uint64_t getEndAddress() const { return Address + Words.size(); }
  uint32_t getWord(uint64_t WordAddress) const {
    return support::endian::read32le(Words.data() + (WordAddress - Address));
  }
  ArrayRef<uint8_t> slice(uint64_t Begin, uint64_t End) const {
    return Words.slice(Begin - Address, End - Begin);
  }
};

/// Return the words of \p Section if it is a section of the input that can
/// have instructions.
std::optional<SectionWords> getWords(const BinarySection &Section) {
  if (!Section.hasSectionRef() || Section.isVirtual() ||
      !Section.canHaveInstructions())
    return std::nullopt;
  const uint64_t Skip = alignTo(Section.getAddress(), 4) - Section.getAddress();
  const StringRef Contents = Section.getContents();
  if (Contents.size() < Skip + 4)
    return std::nullopt;
  return SectionWords{Section.getAddress() + Skip,
                      arrayRefFromStringRef(Contents).slice(
                          Skip, alignDown(Contents.size() - Skip, 4))};
}

/// Return true if the instruction \p Word at \p Address can leave an address in
/// a register: `adr` and `adrp` do, and an addition of a number to a register
/// can pass one on to its destination. With \p OnlyAddition, the question is
/// about an address from other code, which only an addition can pass on.
bool leavesAddress(const RawCodeHandler &RawCode, uint32_t Word,
                   uint64_t Address, bool OnlyAddition) {
  if (const std::optional<RawCodeHandler::AddImmediate> Add =
          RawCode.matchAddImmediate(Word))
    return Add->Rd != RawCodeHandler::NoRegister &&
           Add->Rn != RawCodeHandler::NoRegister;
  if (OnlyAddition)
    return false;
  const std::optional<RawCodeHandler::AddressInfo> Set =
      RawCode.matchAddress(Word, Address);
  return Set && Set->Reg != RawCodeHandler::NoRegister;
}

} // namespace

void forEachBranchContinuation(const BinaryContext &BC,
                               BranchContinuationCallback Scan) {
  using InstKind = RawCodeHandler::InstKind;
  const RawCodeHandler &RawCode = BC.getRawCodeHandler();
  constexpr uint64_t Lifetime = 4 * RawCodeHandler::NumInstructionsWithAddress;
  // The words that can be instructions, in address order.
  std::vector<SectionWords> Sections;
  for (const BinarySection &Section : BC.sections())
    if (const std::optional<SectionWords> Words = getWords(Section))
      Sections.push_back(*Words);
  llvm::sort(Sections, [](const SectionWords &A, const SectionWords &B) {
    return A.Address < B.Address;
  });
  auto findWords = [&](uint64_t Address) -> const SectionWords * {
    auto It = llvm::partition_point(Sections, [&](const SectionWords &Words) {
      return Words.getEndAddress() <= Address;
    });
    return It != Sections.end() && It->Address <= Address ? &*It : nullptr;
  };

  for (const SectionWords &Words : Sections) {
    for (uint64_t Address = Words.Address; Address < Words.getEndAddress();
         Address += 4) {
      const RawCodeHandler::InstInfo Info =
          RawCode.classify(Words.getWord(Address));
      if (Info.Kind != InstKind::Branch &&
          Info.Kind != InstKind::ConditionalBranch &&
          Info.Kind != InstKind::HintedConditionalBranch)
        continue;
      // The word after the branch is read with the branch.
      const uint64_t Target = *Info.getDirectTarget(Address);
      if (Target % 4 || Target == Address + 4)
        continue;
      const SectionWords *TargetWords = findWords(Target);
      if (!TargetWords)
        continue;

      // The addresses of the code are counted as if the words at the target
      // followed the branch. The last one at which a register can have an
      // address that an instruction before the branch put into it:
      std::optional<uint64_t> Last;
      for (uint64_t Setter = Address - Words.Address > Lifetime - 4
                                 ? Address - (Lifetime - 4)
                                 : Words.Address;
           Setter < Address; Setter += 4)
        if (leavesAddress(RawCode, Words.getWord(Setter), Setter,
                          /*OnlyAddition=*/false))
          Last = Setter + Lifetime;
      if (!Last)
        continue;
      uint64_t End = Target;
      for (uint64_t Counted = Address + 4;
           End < TargetWords->getEndAddress() && Counted <= *Last;
           Counted += 4) {
        const uint32_t Word = TargetWords->getWord(End);
        if (leavesAddress(RawCode, Word, End, /*OnlyAddition=*/true))
          Last = Counted + Lifetime;
        End += 4;
        if (RawCode.classify(Word).isEndOfExecution())
          break;
      }
      // An addition before the branch has its address from an
      // instruction that is at most as far before it.
      const uint64_t Begin = Address - Words.Address > 2 * Lifetime - 4
                                 ? Address - (2 * Lifetime - 4)
                                 : Words.Address;
      Scan(Words.slice(Begin, Address + 4), Begin,
           TargetWords->slice(Target, End), Target);
    }
  }
}

} // namespace bolt
} // namespace llvm
