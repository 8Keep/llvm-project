//===- bolt/unittests/Rewrite/MachORoomTest.cpp ---------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Tests of the bounds that the room after the load commands for all
// functions is computed from.
//
//===----------------------------------------------------------------------===//

#include "../../lib/Rewrite/MachORewriteInternal.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace llvm::bolt;

TEST(MachORoom, UnwindEntries) {
  // Eight entries for the ends of the table.
  EXPECT_EQ(getMaxUnwindEntries(0, 0, 0), 8u);
  // Every entry of the input.
  EXPECT_EQ(getMaxUnwindEntries(1000, 0, 0), 1008u);
  // An entry for a fragment and one for a gap before it.
  EXPECT_EQ(getMaxUnwindEntries(1000, 300, 0), 1608u);
  // Eight for each piece of code that the rewriter adds.
  EXPECT_EQ(getMaxUnwindEntries(1000, 300, 3), 1632u);
}

TEST(MachORoom, RelinkShift) {
  // A page for each segment and for a new one.
  EXPECT_EQ(getMaxRelinkShift(0x4000, 0, {}), 0x4000u);
  EXPECT_EQ(getMaxRelinkShift(0x4000, 4, {}), 5 * 0x4000u);
  EXPECT_EQ(getMaxRelinkShift(0x1000, 4, {}), 5 * 0x1000u);
  // The alignment of each section.
  EXPECT_EQ(getMaxRelinkShift(0x4000, 4, {4, 16, 0x100000}),
            5 * 0x4000u + 4 + 16 + 0x100000);
}
