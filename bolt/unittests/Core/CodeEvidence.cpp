//===- bolt/unittests/Core/CodeEvidence.cpp -------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "bolt/Core/CodeEvidence.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace llvm::bolt;

namespace {

TEST(CodeEvidence, ImportStubs) {
  CodeEvidence Evidence;
  // Nothing is known about an input whose rewriter records nothing.
  EXPECT_FALSE(Evidence.isImportStub(0x1000));
  EXPECT_FALSE(Evidence.isSystemImport(0x1000));

  // Two stubs of 12 bytes. The second one can also be entered after its
  // first instruction.
  Evidence.addImportStub(0x1000);
  Evidence.addImportStub(0x100c);
  Evidence.addImportStub(0x1010);
  EXPECT_TRUE(Evidence.isImportStub(0x1000));
  EXPECT_FALSE(Evidence.isImportStub(0x1004));
  EXPECT_FALSE(Evidence.isImportStub(0x1008));
  EXPECT_TRUE(Evidence.isImportStub(0x100c));
  EXPECT_TRUE(Evidence.isImportStub(0x1010));
  EXPECT_FALSE(Evidence.isImportStub(0x1018));

  // The library of an import is recorded for the start of its stub only.
  Evidence.addSystemImport(0x100c);
  EXPECT_FALSE(Evidence.isSystemImport(0x1000));
  EXPECT_TRUE(Evidence.isSystemImport(0x100c));
  EXPECT_FALSE(Evidence.isSystemImport(0x1010));
}

TEST(CodeEvidence, DataInCode) {
  CodeEvidence Evidence;
  EXPECT_FALSE(Evidence.hasDataInCode(0, UINT64_MAX));
  Evidence.setDataInCode({{0x1010, 0x1018}, {0x1100, 0x1101}});
  // A function before the data, around it, in it and after it.
  EXPECT_FALSE(Evidence.hasDataInCode(0x1000, 0x1010));
  EXPECT_TRUE(Evidence.hasDataInCode(0x1000, 0x1011));
  EXPECT_TRUE(Evidence.hasDataInCode(0x1000, 0x2000));
  EXPECT_TRUE(Evidence.hasDataInCode(0x1014, 0x1018));
  EXPECT_TRUE(Evidence.hasDataInCode(0x1017, 0x1020));
  EXPECT_FALSE(Evidence.hasDataInCode(0x1018, 0x1100));
  EXPECT_TRUE(Evidence.hasDataInCode(0x1018, 0x1101));
  EXPECT_TRUE(Evidence.hasDataInCode(0x1100, 0x1104));
  EXPECT_FALSE(Evidence.hasDataInCode(0x1101, 0x2000));
}

#if GTEST_HAS_DEATH_TEST && !defined(NDEBUG)
TEST(CodeEvidenceDeathTest, InputThatIsNotSorted) {
  // The queries search the ranges: the rewriter has to record them in address
  // order.
  CodeEvidence Evidence;
  EXPECT_DEATH(Evidence.setDataInCode({{0x1100, 0x1101}, {0x1010, 0x1018}}),
               "the ranges have to be sorted");
}
#endif

TEST(CodeEvidence, PointersIntoCode) {
  CodeEvidence Evidence;
  EXPECT_TRUE(Evidence.getPointersIntoCode().empty());
  Evidence.addPointerIntoCode(0x1000);
  Evidence.addPointerIntoCode(0x1008);
  Evidence.addPointerIntoCode(0x1000);
  EXPECT_EQ(Evidence.getPointersIntoCode().size(), 2u);
  EXPECT_TRUE(Evidence.getPointersIntoCode().count(0x1000));
  EXPECT_TRUE(Evidence.getPointersIntoCode().count(0x1008));
  EXPECT_FALSE(Evidence.getPointersIntoCode().count(0x1004));
}

TEST(CodeEvidence, PointersToCodeEnds) {
  CodeEvidence Evidence;
  EXPECT_TRUE(Evidence.getPointersToCodeEnds().empty());
  Evidence.addPointerToCodeEnd(0x2000);
  Evidence.addPointerToCodeEnd(0x3000);
  Evidence.addPointerToCodeEnd(0x2000);
  EXPECT_EQ(Evidence.getPointersToCodeEnds().size(), 2u);
  EXPECT_TRUE(Evidence.getPointersToCodeEnds().count(0x2000));
  EXPECT_TRUE(Evidence.getPointersToCodeEnds().count(0x3000));
  EXPECT_FALSE(Evidence.getPointersToCodeEnds().count(0x1000));
  // They are not pointers into code.
  EXPECT_TRUE(Evidence.getPointersIntoCode().empty());
}

} // namespace
