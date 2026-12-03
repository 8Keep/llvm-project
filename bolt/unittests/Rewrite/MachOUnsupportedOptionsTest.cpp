//===- bolt/unittests/Rewrite/MachOUnsupportedOptionsTest.cpp -------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Check that rejectUnsupportedOptions() reports the first rule that applies
// to the command line: the name of the option and the reason, or the reason
// alone for a rule without a name.
//
//===----------------------------------------------------------------------===//

#include "../../lib/Rewrite/MachORewriteInternal.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace llvm::bolt;

TEST(MachOUnsupportedOptions, RejectsTheFirstRequestedOption) {
  const UnsupportedOption Ignored{"unused", "is disabled", false};
  const UnsupportedOption First{"first", "requires relocations", true};
  const UnsupportedOption Second{"second", "changes stack frames", true};
  EXPECT_FALSE(errorToBool(rejectUnsupportedOptions({Ignored})));
  Error E = rejectUnsupportedOptions({Ignored, First, Second});
  EXPECT_TRUE(E.isA<RejectionError>());
  EXPECT_EQ(toString(std::move(E)), "BOLT-ERROR: -first requires relocations");
  // A rule without a name has the whole text.
  const UnsupportedOption Value{"", "a value that is not supported", true};
  EXPECT_EQ(toString(rejectUnsupportedOptions({Ignored, Value, First})),
            "BOLT-ERROR: a value that is not supported");
}
