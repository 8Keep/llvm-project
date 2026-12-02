//===- bolt/Rewrite/FunctionSelection.cpp - Function selection ------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The options that select the functions to process, and the selection that a
// rewriter makes with them.
//
//===----------------------------------------------------------------------===//

#include "FunctionSelection.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Passes/ReorderFunctions.h"
#include "bolt/Profile/ProfileReaderBase.h"
#include "bolt/Utils/CommandLineOpts.h"
#include "bolt/Utils/Utils.h"
#include "llvm/ADT/STLExtras.h"
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

using namespace llvm;
using namespace bolt;

namespace opts {
extern cl::opt<bool> Lite;
extern cl::opt<bolt::ReorderFunctions::ReorderType> ReorderFunctions;

static cl::list<std::string> ForceFunctionNames(
    "funcs", cl::CommaSeparated,
    cl::desc("limit optimizations to functions from the list"),
    cl::value_desc("func1,func2,func3,..."), cl::Hidden, cl::cat(BoltCategory));

static cl::opt<std::string>
    FunctionNamesFile("funcs-file",
                      cl::desc("file with list of functions to optimize"),
                      cl::Hidden, cl::cat(BoltCategory));

static cl::list<std::string> ForceFunctionNamesNR(
    "funcs-no-regex", cl::CommaSeparated,
    cl::desc("limit optimizations to functions from the list (non-regex)"),
    cl::value_desc("func1,func2,func3,..."), cl::Hidden, cl::cat(BoltCategory));

static cl::opt<std::string> FunctionNamesFileNR(
    "funcs-file-no-regex",
    cl::desc("file with list of functions to optimize (non-regex)"), cl::Hidden,
    cl::cat(BoltCategory));

static cl::opt<unsigned> LiteThresholdPct(
    "lite-threshold-pct",
    cl::desc(
        "threshold (in percent) for selecting functions to process in lite "
        "mode. Higher threshold means fewer functions to process. E.g "
        "threshold of 90 means only top 10 percent of functions with "
        "profile will be processed."),
    cl::init(0), cl::Hidden, cl::cat(BoltOptCategory));

static cl::opt<unsigned> LiteThresholdCount(
    "lite-threshold-count",
    cl::desc("similar to '-lite-threshold-pct' but specify threshold using "
             "absolute function call count. I.e. limit processing to functions "
             "executed at least the specified number of times."),
    cl::init(0), cl::Hidden, cl::cat(BoltOptCategory));

static cl::opt<unsigned>
    MaxFunctions("max-funcs",
                 cl::desc("maximum number of functions to process"), cl::Hidden,
                 cl::cat(BoltCategory));

static cl::list<std::string> SkipFunctionNames(
    "skip-funcs", cl::CommaSeparated, cl::desc("list of functions to skip"),
    cl::value_desc("func1,func2,func3,..."), cl::Hidden, cl::cat(BoltCategory));

static cl::opt<std::string>
    SkipFunctionNamesFile("skip-funcs-file",
                          cl::desc("file with list of functions to skip"),
                          cl::Hidden, cl::cat(BoltCategory));

} // namespace opts

void bolt::populateFunctionNames(const cl::opt<std::string> &FunctionNamesFile,
                                 cl::list<std::string> &FunctionNames) {
  if (FunctionNamesFile.empty())
    return;
  std::ifstream FuncsFile(FunctionNamesFile, std::ios::in);
  std::string FuncName;
  while (std::getline(FuncsFile, FuncName))
    FunctionNames.push_back(FuncName);
}

FunctionSelection
FunctionSelection::fromCommandLine(BinaryContext &BC,
                                   ProfileReaderBase *ProfileReader) {
  FunctionSelection Selection(ProfileReader);
  // Extend the list of functions to process or skip from a file.
  populateFunctionNames(opts::FunctionNamesFile, opts::ForceFunctionNames);
  populateFunctionNames(opts::SkipFunctionNamesFile, opts::SkipFunctionNames);
  populateFunctionNames(opts::FunctionNamesFileNR, opts::ForceFunctionNamesNR);

  // Make a set of functions to process to speed up lookups.
  Selection.ForceFunctionsNR.insert(opts::ForceFunctionNamesNR.begin(),
                                    opts::ForceFunctionNamesNR.end());

  if ((!opts::ForceFunctionNames.empty() ||
       !opts::ForceFunctionNamesNR.empty()) &&
      !opts::SkipFunctionNames.empty()) {
    BC.errs()
        << "BOLT-ERROR: cannot select functions to process and skip at the "
           "same time. Please use only one type of selection.\n";
    exit(1);
  }

  if (opts::LiteThresholdPct) {
    if (opts::LiteThresholdPct > 100)
      opts::LiteThresholdPct = 100;

    std::vector<const BinaryFunction *> TopFunctions;
    for (auto &BFI : BC.getBinaryFunctions()) {
      const BinaryFunction &Function = BFI.second;
      if (ProfileReader && ProfileReader->mayHaveProfileData(Function))
        TopFunctions.push_back(&Function);
    }
    llvm::sort(
        TopFunctions, [](const BinaryFunction *A, const BinaryFunction *B) {
          return A->getKnownExecutionCount() < B->getKnownExecutionCount();
        });

    if (TopFunctions.empty()) {
      BC.errs() << "BOLT-WARNING: ignoring -lite-threshold-pct: no profile "
                   "data to rank\n";
    } else {
      size_t Index = TopFunctions.size() * opts::LiteThresholdPct / 100;
      if (Index)
        --Index;
      Selection.LiteThresholdExecCount =
          TopFunctions[Index]->getKnownExecutionCount();
      BC.outs() << "BOLT-INFO: limiting processing to functions with at least "
                << Selection.LiteThresholdExecCount << " invocations\n";
    }
  }
  Selection.LiteThresholdExecCount =
      std::max(Selection.LiteThresholdExecCount,
               static_cast<uint64_t>(opts::LiteThresholdCount));

  if (opts::ReorderFunctions == ReorderFunctions::RT_USER) {
    std::vector<std::string> FunctionNames;
    BC.logBOLTErrorsAndQuitOnFatal(
        ReorderFunctions::readFunctionOrderFile(FunctionNames));
    for (const std::string &Function : FunctionNames) {
      Selection.ReorderFunctionsUserSet.insert(Function);
      if (std::optional<StringRef> LTOCommonName = getLTOCommonName(Function))
        Selection.ReorderFunctionsLTOCommonSet.insert(*LTOCommonName);
    }
  }
  return Selection;
}

bool FunctionSelection::mustSkip(const BinaryFunction &Function,
                                 uint64_t NumFunctionsToProcess) const {
  if (opts::MaxFunctions.getNumOccurrences() &&
      NumFunctionsToProcess >= opts::MaxFunctions)
    return true;
  for (std::string &Name : opts::SkipFunctionNames)
    if (Function.hasNameRegex(Name))
      return true;

  return false;
}

bool FunctionSelection::shouldProcess(const BinaryFunction &Function,
                                      uint64_t NumFunctionsToProcess) const {
  if (mustSkip(Function, NumFunctionsToProcess))
    return false;

  // Include veneer functions as we want to replace veneer calls with direct
  // ones.
  if (Function.isPossibleVeneer())
    return true;

  // If the list is not empty, only process functions from the list.
  if (!opts::ForceFunctionNames.empty() || !ForceFunctionsNR.empty()) {
    // Regex check (-funcs and -funcs-file options).
    for (std::string &Name : opts::ForceFunctionNames)
      if (Function.hasNameRegex(Name))
        return true;

    // Non-regex check (-funcs-no-regex and -funcs-file-no-regex).
    for (const StringRef Name : Function.getNames())
      if (ForceFunctionsNR.count(Name.str()))
        return true;

    return false;
  }

  if (opts::Lite) {
    // Forcibly include functions specified in the -function-order file.
    if (opts::ReorderFunctions == ReorderFunctions::RT_USER) {
      for (const StringRef Name : Function.getNames())
        if (ReorderFunctionsUserSet.contains(Name))
          return true;
      for (const StringRef Name : Function.getNames())
        if (std::optional<StringRef> LTOCommonName = getLTOCommonName(Name))
          if (ReorderFunctionsLTOCommonSet.contains(*LTOCommonName))
            return true;
    }

    if (ProfileReader && !ProfileReader->mayHaveProfileData(Function))
      return false;

    if (Function.getKnownExecutionCount() < LiteThresholdExecCount)
      return false;
  }

  return true;
}

bool FunctionSelection::atFragmentLimit(uint64_t NumFunctionsToProcess) const {
  return opts::MaxFunctions && NumFunctionsToProcess == opts::MaxFunctions;
}

uint64_t FunctionSelection::selectPrimaryFunctions(BinaryContext &BC) const {
  uint64_t NumFunctionsToProcess = 0;
  for (auto &BFI : BC.getBinaryFunctions()) {
    BinaryFunction &Function = BFI.second;

    // Pseudo functions are explicitly marked by us not to be processed.
    if (Function.isPseudo()) {
      Function.ignorePseudoFunction();
      continue;
    }

    // Decide what to do with fragments after parent functions are processed.
    if (Function.isFragment())
      continue;

    if (!shouldProcess(Function, NumFunctionsToProcess)) {
      if (opts::Verbosity >= 1) {
        BC.outs() << "BOLT-INFO: skipping processing " << Function
                  << " per user request\n";
      }
      Function.setIgnored();
    } else {
      ++NumFunctionsToProcess;
      if (opts::MaxFunctions.getNumOccurrences() &&
          NumFunctionsToProcess == opts::MaxFunctions)
        BC.outs() << "BOLT-INFO: processing ending on " << Function << '\n';
    }
  }

  return NumFunctionsToProcess;
}
