//===- bolt/unittests/Passes/InstructionRuns.cpp --------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifdef AARCH64_AVAILABLE

#include "bolt/Passes/InstructionRuns.h"
#include "AArch64TestImage.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace llvm::bolt;

namespace {

using SectionKind = AArch64TestImage::SectionKind;

/// The arguments that forEachBranchContinuation() passes to its callback: the
/// address and the number of words of the code before a branch with the branch,
/// and of the code at the target of the branch.
using Continuation = std::tuple<uint64_t, uint64_t, uint64_t, uint64_t>;
using Continuations = std::vector<Continuation>;

/// Return the callback invocations of forEachBranchContinuation() for \p Image
/// in their order. Every word has to be the word that the image has at its
/// address.
Continuations continuations(AArch64TestImage &Image) {
  Continuations Result;
  BinaryContext &BC = Image.getBC();
  auto expectWordsOfImage = [&](ArrayRef<uint8_t> Words, uint64_t Address) {
    EXPECT_EQ(Address % 4, 0u);
    EXPECT_EQ(Words.size() % 4, 0u);
    EXPECT_FALSE(Words.empty());
    ErrorOr<BinarySection &> Section = BC.getSectionForAddress(Address);
    ASSERT_TRUE(Section);
    const uint64_t Offset = Address - Section->getAddress();
    ASSERT_LE(Offset + Words.size(), Section->getContents().size());
    EXPECT_EQ(Words.data(), Section->getContents().bytes_begin() + Offset);
  };
  forEachBranchContinuation(
      BC, [&](ArrayRef<uint8_t> BranchCode, uint64_t BranchCodeAddress,
              ArrayRef<uint8_t> TargetCode, uint64_t TargetAddress) {
        expectWordsOfImage(BranchCode, BranchCodeAddress);
        expectWordsOfImage(TargetCode, TargetAddress);
        Result.emplace_back(BranchCodeAddress, BranchCode.size() / 4,
                            TargetAddress, TargetCode.size() / 4);
      });
  return Result;
}

/// The address of the code of continuationsOf().
constexpr uint64_t S = 0x10000;

/// Return the callback invocations of forEachBranchContinuation() for an image
/// with the instructions \p Words at S.
Continuations continuationsOf(std::initializer_list<uint32_t> Words) {
  AArch64TestImage Image;
  Image.addSection(".text", S).emit(Words);
  EXPECT_TRUE(Image.create());
  return continuations(Image);
}

TEST(InstructionRuns, BranchContinuations) {
  const uint32_t Nop = a64::nop();
  // adr x1, an address.
  const uint32_t Adr = a64::adr(1, 0, 0x100);
  // The second word is a branch to the fifth word.
  const uint32_t Branch = a64::cbz(0, S + 4, S + 16);

  // The instruction before the branch and the branch; the words at the
  // target for as long as the register can have the address. The branch is
  // one of the four instructions after the one that set the register.
  EXPECT_EQ(continuationsOf({Adr, Branch, Nop, Nop, Nop, Nop, Nop, Nop}),
            Continuations({{S, 2, S + 16, 3}}));
  EXPECT_EQ(continuationsOf({Adr, Nop, a64::cbz(0, S + 8, S + 20), Nop, Nop,
                             Nop, Nop, Nop}),
            Continuations({{S, 3, S + 20, 2}}));
  EXPECT_EQ(continuationsOf({Adr, Nop, Nop, a64::cbz(0, S + 12, S + 24), Nop,
                             Nop, Nop, Nop, Nop}),
            Continuations({{S, 4, S + 24, 1}}));
  // The register no longer has the address at the target.
  EXPECT_EQ(continuationsOf({Adr, Nop, Nop, Nop, a64::cbz(0, S + 16, S + 28),
                             Nop, Nop, Nop, Nop}),
            Continuations{});

  // No instruction before the branch that can leave an address, among
  // them an addition of a number to the stack pointer.
  EXPECT_EQ(continuationsOf({Nop, Branch, Nop, Nop, Nop, Nop, Nop}),
            Continuations{});
  EXPECT_EQ(
      continuationsOf({a64::addImm(1, 31, 8), Branch, Nop, Nop, Nop, Nop, Nop}),
      Continuations{});
  // A branch to the word after it, and a call.
  EXPECT_EQ(continuationsOf(
                {Adr, a64::cbz(0, S + 4, S + 8), Nop, Nop, Nop, Nop, Nop}),
            Continuations{});
  EXPECT_EQ(
      continuationsOf({Adr, a64::bl(S + 4, S + 16), Nop, Nop, Nop, Nop, Nop}),
      Continuations{});
  // The branches with a target in their word, and the instructions that
  // can leave an address: adr, adrp and an addition of a number to a
  // register.
  // bc.eq is a conditional branch with a hint for the branch predictor.
  for (uint32_t Jump :
       {Branch, a64::b(S + 4, S + 16), a64::bcond(S + 4, S + 16),
        a64::bcond(S + 4, S + 16) | 0x10, a64::tbz(0, 1, S + 4, S + 16)})
    for (uint32_t Setter :
         {Adr, a64::adrp(1, S, 0x20000), a64::addImm(1, 2, 8)})
      EXPECT_EQ(continuationsOf({Setter, Jump, Nop, Nop, Nop, Nop, Nop, Nop}),
                Continuations({{S, 2, S + 16, 3}}))
          << Jump << ' ' << Setter;

  // The words at the target end with a word that ends the execution: a
  // return, a return that checks the address first, a branch, a branch
  // through a register, a trap.
  for (uint32_t End : {a64::ret(), a64::retaa(), a64::retab(),
                       a64::b(S + 20, S), a64::br(2), a64::brk(1)})
    EXPECT_EQ(continuationsOf({Adr, Branch, Nop, Nop, Nop, End, Nop, Nop}),
              Continuations({{S, 2, S + 16, 2}}))
        << End;
  EXPECT_EQ(continuationsOf({Adr, Branch, Nop, Nop, a64::ret(), Nop, Nop}),
            Continuations({{S, 2, S + 16, 1}}));
  // A call and a conditional branch do not end them.
  for (uint32_t Word : {a64::bl(S + 20, S), a64::cbz(0, S + 20, S + 24)})
    EXPECT_EQ(continuationsOf({Adr, Branch, Nop, Nop, Nop, Word, Nop, Nop}),
              Continuations({{S, 2, S + 16, 3}}))
        << Word;
  // They end with the words of the section.
  EXPECT_EQ(continuationsOf({Adr, Branch, Nop, Nop, Nop, Nop}),
            Continuations({{S, 2, S + 16, 2}}));
  // An addition at the target can pass the address on: the words continue for
  // four instructions after it.
  EXPECT_EQ(
      continuationsOf({Adr, Branch, Nop, Nop, Nop, Nop, a64::addImm(1, 1, 8),
                       Nop, Nop, Nop, Nop, Nop, Nop}),
      Continuations({{S, 2, S + 16, 7}}));

  // The code before the branch is up to seven instructions, which an
  // addition before the branch can have its address from.
  EXPECT_EQ(
      continuationsOf({Nop, Nop, Nop, Nop, Nop, Nop, Nop, Nop, Nop, Adr,
                       a64::cbz(0, S + 40, S + 48), Nop, Nop, Nop, Nop, Nop}),
      Continuations({{S + 12, 8, S + 48, 3}}));
  // A branch to code before it.
  EXPECT_EQ(continuationsOf(
                {Nop, Nop, Nop, Nop, Adr, a64::cbz(0, S + 20, S + 8), Nop}),
            Continuations({{S, 6, S + 8, 3}}));
}

TEST(InstructionRuns, BranchContinuationsBetweenSections) {
  const uint32_t Nop = a64::nop();
  const uint32_t Adr = a64::adr(1, 0, 0x100);
  const uint64_t Other = 0x20000;
  const uint64_t Constants = 0x28000;
  AArch64TestImage Image;
  // Branches to the second word of another section of code, to constants,
  // and to an address without a section.
  Image.addSection(".text", S)
      .emit({Adr, a64::b(S + 4, Other + 4), Adr, a64::b(S + 12, Constants), Adr,
             a64::b(S + 20, 0x30000)});
  Image.addSection(".other", Other).emit({Nop, Nop, Nop});
  Image.addSection(".rodata", Constants, SectionKind::Constants)
      .emit({Nop, Nop, Nop, Nop});
  ASSERT_TRUE(Image.create());
  EXPECT_EQ(continuations(Image), Continuations({{S, 2, Other + 4, 2}}));
}

} // namespace

#endif // AARCH64_AVAILABLE
