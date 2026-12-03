//===- bolt/unittests/Rewrite/MachOLandingLayoutTest.cpp ------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Check the layout of the landings of an image that is large enough for a
// bank of landings before the copies: the size of the bank, the address at
// which the copies start after it, and the routes of the entries through it.
//
//===----------------------------------------------------------------------===//

#include "../../lib/Rewrite/MachORewriteInternal.h"
#include "bolt/Core/RawCodeHandler.h"
#include "bolt/Passes/EntryRedirect.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/MathExtras.h"
#include "gtest/gtest.h"
#include <memory>
#include <utility>
#include <vector>

using namespace llvm;
using namespace llvm::bolt;
using namespace llvm::bolt::EntryRedirect;

namespace {

const RawCodeHandler &handler() {
  static const std::unique_ptr<RawCodeHandler> Handler =
      createAArch64RawCodeHandler();
  return *Handler;
}

const uint64_t IslandSize = handler().getRedirectLayout().IslandSize;
const uint64_t LandingSize = handler().getRedirectLayout().LandingSize;
const uint64_t Reach = handler().getBranchRange().Backward;

// The fewest functions that get a bank before their copies whatever the size
// of their code is, each with two instructions.
const uint64_t NumFunctions = 131072;
const uint64_t CodeSize = NumFunctions * 8;

TEST(MachOLandingLayout, SizeOfTheBankBeforeTheCopies) {
  ASSERT_EQ(Reach, 128u << 20);
  // A landing for each function, if the header padding has room for as many
  // branch islands.
  EXPECT_EQ(getLeadingLandingsSize(NumFunctions, CodeSize,
                                   NumFunctions * IslandSize, handler()),
            NumFunctions * LandingSize);
  // Not more landings than there is room for branch islands.
  EXPECT_EQ(getLeadingLandingsSize(NumFunctions, CodeSize,
                                   300 * IslandSize + 12, handler()),
            300 * LandingSize);
  EXPECT_EQ(
      getLeadingLandingsSize(NumFunctions, CodeSize, IslandSize - 4, handler()),
      0u);
  // 64 MiB of code get the bank as well, however few the functions are.
  EXPECT_EQ(getLeadingLandingsSize(3, Reach / 2, NumFunctions * IslandSize,
                                   handler()),
            3 * LandingSize);
  // An image with less code and fewer functions gets none: the landings
  // after its copies are in reach of a branch to each of them.
  EXPECT_EQ(getLeadingLandingsSize(NumFunctions - 1, CodeSize - 8,
                                   NumFunctions * IslandSize, handler()),
            0u);
  EXPECT_EQ(getLeadingLandingsSize(3, Reach / 2 - 4, NumFunctions * IslandSize,
                                   handler()),
            0u);
}

TEST(MachOLandingLayout, RoutesThroughTheBankBeforeTheCopies) {
  // The header padding of the image has room for a branch island for each
  // function. The new segment is 256 MiB after the original code.
  const uint64_t Image = 0x100000000;
  const Bank Islands{Image + 0x1000, Image + 0x1000 + NumFunctions * IslandSize,
                     BankFill::FromHigh};
  const uint64_t Text = Image + 0x400000;
  const uint64_t NewSegment = Text + (256u << 20);
  const uint64_t Size = getLeadingLandingsSize(
      NumFunctions, CodeSize, Islands.End - Islands.Begin, handler());
  ASSERT_EQ(Size, NumFunctions * LandingSize);

  // The copies start after the bank, and a second bank follows them.
  const uint64_t LayoutStart = NewSegment + Size;
  const uint64_t CopiesEnd = LayoutStart + CodeSize;
  const std::pair<uint64_t, uint64_t> Areas[] = {{NewSegment, Size},
                                                 {CopiesEnd, 2 * LandingSize}};
  const SmallVector<Bank, 2> Banks = getLandingBanks(Areas, LayoutStart);
  ASSERT_EQ(Banks.size(), 2u);
  EXPECT_EQ(Banks[0].Begin, NewSegment);
  EXPECT_EQ(Banks[0].End, LayoutStart);
  EXPECT_EQ(Banks[0].Fill, BankFill::FromHigh);
  EXPECT_EQ(Banks[1].Begin, CopiesEnd);
  EXPECT_EQ(Banks[1].End, CopiesEnd + 2 * LandingSize);
  EXPECT_EQ(Banks[1].Fill, BankFill::FromLow);

  // The entries of the first two functions and of the last one. Their
  // landings are the ones next to the copies, and each landing ends with a
  // branch to the copy of its function.
  const std::vector<Entry> Entries = {{Text, LayoutStart, 0},
                                      {Text + 8, LayoutStart + 8, 0},
                                      {Text + CodeSize - 8, CopiesEnd - 8, 0}};
  Expected<Plan> P = planRoutes(Entries, Islands, Banks, handler());
  ASSERT_FALSE(errorToBool(P.takeError()));
  const BankUse &Use = P->LandingUse[0];
  EXPECT_EQ(Use.Begin, LayoutStart - Entries.size() * LandingSize);
  EXPECT_EQ(Use.End, LayoutStart);
  EXPECT_EQ(P->LandingUse[1].Begin, P->LandingUse[1].End);
  const uint64_t BranchOffset =
      handler().getRedirectLayout().LandingBranchOffset;
  for (size_t I = 0; I < Entries.size(); ++I) {
    const Route &R = P->Routes[I];
    ASSERT_EQ(R.Kind, RouteKind::Island) << I;
    EXPECT_EQ(R.LandingBank, 0u) << I;
    EXPECT_EQ(R.Landing, LayoutStart - (I + 1) * LandingSize) << I;
    const uint64_t Branch = R.Landing + BranchOffset;
    ASSERT_LT(Branch - Use.Begin, Use.Code.size()) << I;
    const uint32_t Word =
        support::endian::read32le(Use.Code.data() + (Branch - Use.Begin));
    // b
    ASSERT_EQ(Word >> 26, 5u) << I;
    EXPECT_EQ(Branch + SignExtend64<28>(uint64_t(Word & 0x3ffffff) << 2),
              Entries[I].CopyAddress)
        << I;
  }
}

} // namespace
