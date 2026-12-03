//===- bolt/Core/NoReturnAnalysis.h - Calls that do not return --*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Identifies the calls in the input that do not return, for an input whose code
// is moved without relocations (CodeMovementMode::EntryRedirect). There, a call
// can go to code that BOLT does not disassemble, and symbol names do not
// identify the functions of other images. The analysis uses the bytes of the
// code and the CodeEvidence of the input.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_CORE_NO_RETURN_ANALYSIS_H
#define BOLT_CORE_NO_RETURN_ANALYSIS_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSet.h"
#include <cstdint>

namespace llvm {
namespace bolt {

class BinaryContext;

class NoReturnAnalysis {
public:
  explicit NoReturnAnalysis(BinaryContext &BC) : BC(BC) {}

  /// Set the functions that do not return if a system library defines them: \p
  /// Names are the names of their stubs without the suffix "@PLT". The rewriter
  /// knows the system libraries of the platform of its input, and it decides
  /// what counts as one (CodeEvidence::addSystemImport()). The functions of the
  /// C++ ABI that the analysis knows not to return, like __cxa_throw, are
  /// recognized in any library and do not have to be listed. Must be called
  /// before the first query.
  void setSystemNoReturnFunctions(ArrayRef<StringRef> Names);

  /// Return true if a call to the code at \p Address of the input does not
  /// return: the code is a function of another image that is known not to
  /// return, or a function without a return that ends in a call to such code or
  /// in a trap. Such functions can end in calls to each other.
  bool isNoReturn(uint64_t Address);

private:
  /// A summary of what the code at an address shows by itself about whether it
  /// returns.
  struct NoReturnSummary {
    /// True if the code has a way to return, or if that cannot be determined.
    bool CanReturn{true};
    /// If CanReturn is false: the code that it ends in, which decides.
    SmallVector<uint64_t, 2> Targets;
  };
  NoReturnSummary getNoReturnSummary(uint64_t Address) const;

  BinaryContext &BC;

  /// See setSystemNoReturnFunctions().
  StringSet<> SystemNoReturnFunctions;

  DenseMap<uint64_t, bool> NoReturnAddresses;
};

} // namespace bolt
} // namespace llvm

#endif
