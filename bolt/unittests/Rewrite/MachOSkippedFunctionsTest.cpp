//===- bolt/unittests/Rewrite/MachOSkippedFunctionsTest.cpp ---------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "bolt/Rewrite/MachOSkippedFunctions.h"
#include "AArch64TestImage.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Utils/CommandLineOpts.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"
#include <string>

using namespace llvm;
using namespace llvm::bolt;

namespace {

TEST(MachOSkippedFunctions, CountsByReason) {
  AArch64TestImage Image;
  AArch64TestImage::Section &Text = Image.addSection(".text", 0x1000);
  for (unsigned I = 0; I < 25; ++I)
    Text.emit(a64::ret());
  std::string Output;
  raw_string_ostream OS(Output);
  ASSERT_TRUE(Image.create(OS));
  BinaryFunction &First = Image.addFunction("first", 0x1000, 1);
  BinaryFunction &Second = Image.addFunction("second", 0x1004, 4);
  BinaryFunction &Third = Image.addFunction("third", 0x1014, 10);
  BinaryFunction &Fourth = Image.addFunction("fourth", 0x103c, 10);

  SkippedFunctions Skipped;
  EXPECT_EQ(Skipped.getNumFunctions(), 0u);
  EXPECT_EQ(Skipped.get(SkipReason::DataInCode).NumFunctions, 0u);
  Skipped.print(OS, 100);
  EXPECT_EQ(Output, "");

  const unsigned Verbosity = opts::Verbosity;
  opts::Verbosity = 1;
  Skipped.add(Second, SkipReason::DataInCode);
  Skipped.add(First, SkipReason::Excluded);
  Skipped.add(Third, SkipReason::DataInCode);
  // Below -v=2 the functions are not named.
  EXPECT_EQ(Output, "");
  EXPECT_TRUE(First.isIgnored());
  EXPECT_TRUE(Second.isIgnored());
  EXPECT_TRUE(Third.isIgnored());
  EXPECT_FALSE(Fourth.isIgnored());
  EXPECT_EQ(Skipped.getNumFunctions(), 3u);
  EXPECT_EQ(Skipped.get(SkipReason::DataInCode).NumFunctions, 2u);
  EXPECT_EQ(Skipped.get(SkipReason::DataInCode).Size, 56u);
  EXPECT_EQ(Skipped.get(SkipReason::Excluded).NumFunctions, 1u);
  EXPECT_EQ(Skipped.get(SkipReason::Excluded).Size, 4u);
  EXPECT_EQ(Skipped.get(SkipReason::NoInstructions).NumFunctions, 0u);

  // The reasons are listed in the order in which they were first given.
  Skipped.print(OS, 100);
  EXPECT_EQ(Output, "BOLT-INFO:   2 functions (56.0% of the code) are skipped: "
                    "data in code\n"
                    "BOLT-INFO:   1 functions (4.0% of the code) are skipped: "
                    "excluded\n");
  Output.clear();
  Skipped.print(OS, 0);
  EXPECT_EQ(Output,
            "BOLT-INFO:   2 functions (5600.0% of the code) are skipped: "
            "data in code\n"
            "BOLT-INFO:   1 functions (400.0% of the code) are skipped: "
            "excluded\n");

  // A function that is ignored already is counted as well.
  Output.clear();
  opts::Verbosity = 2;
  Fourth.setIgnored();
  Skipped.add(Fourth, SkipReason::UnsupportedControlFlow);
  opts::Verbosity = Verbosity;
  EXPECT_EQ(Output, "BOLT-INFO: fourth is skipped: unsupported control flow\n");
  EXPECT_TRUE(Fourth.isIgnored());
  EXPECT_EQ(Skipped.getNumFunctions(), 4u);
  EXPECT_EQ(Skipped.get(SkipReason::UnsupportedControlFlow).Size, 40u);
}

} // namespace
