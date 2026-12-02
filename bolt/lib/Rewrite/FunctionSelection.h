//===- bolt/Rewrite/FunctionSelection.h - Function selection ----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Select primary functions; the rewriter handles their fragments.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_LIB_REWRITE_FUNCTIONSELECTION_H
#define BOLT_LIB_REWRITE_FUNCTIONSELECTION_H

#include "llvm/ADT/StringSet.h"
#include "llvm/Support/CommandLine.h"
#include <cstdint>
#include <string>
#include <unordered_set>

namespace llvm {
namespace bolt {

class BinaryContext;
class BinaryFunction;
class ProfileReaderBase;

/// Append the function names listed in \p FunctionNamesFile, one per line,
/// to \p FunctionNames.
void populateFunctionNames(const cl::opt<std::string> &FunctionNamesFile,
                           cl::list<std::string> &FunctionNames);

/// Select functions for processing from the command-line options.
class FunctionSelection {
  std::unordered_set<std::string> ForceFunctionsNR;
  uint64_t LiteThresholdExecCount = 0;
  StringSet<> ReorderFunctionsUserSet;
  StringSet<> ReorderFunctionsLTOCommonSet;
  ProfileReaderBase *ProfileReader;

  explicit FunctionSelection(ProfileReaderBase *ProfileReader)
      : ProfileReader(ProfileReader) {}

public:
  /// Read selection options and prepare the name and profile lookups.
  static FunctionSelection fromCommandLine(BinaryContext &BC,
                                           ProfileReaderBase *ProfileReader);

  /// Select primary functions; fragments are left to their rewriter.
  uint64_t selectPrimaryFunctions(BinaryContext &BC) const;

  /// Return true if \p NumFunctionsToProcess has just reached -max-funcs.
  bool atFragmentLimit(uint64_t NumFunctionsToProcess) const;

  /// Return true if \p Function is skipped: \p NumFunctionsToProcess has
  /// reached the limit of -max-funcs, or -skip-funcs names the function.
  bool mustSkip(const BinaryFunction &Function,
                uint64_t NumFunctionsToProcess) const;

private:
  bool shouldProcess(const BinaryFunction &Function,
                     uint64_t NumFunctionsToProcess) const;
};

} // namespace bolt
} // namespace llvm

#endif
