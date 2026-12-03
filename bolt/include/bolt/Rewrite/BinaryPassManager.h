//===- bolt/Rewrite/BinaryPassManager.h - Binary-level passes ---*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// A very simple binary-level analysis/optimization passes system.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_REWRITE_BINARY_PASS_MANAGER_H
#define BOLT_REWRITE_BINARY_PASS_MANAGER_H

#include "bolt/Passes/BinaryPasses.h"
#include <memory>
#include <vector>

namespace llvm {
namespace bolt {
class BinaryContext;

/// Simple class for managing analyses and optimizations on BinaryFunctions.
class BinaryFunctionPassManager {
private:
  BinaryContext &BC;
  std::vector<std::pair<const bool, std::unique_ptr<BinaryFunctionPass>>>
      Passes;

public:
  static const char TimerGroupName[];
  static const char TimerGroupDesc[];

  BinaryFunctionPassManager(BinaryContext &BC) : BC(BC) {}

  /// Adds a pass to this manager based on the value of its corresponding
  /// command-line option.
  void registerPass(std::unique_ptr<BinaryFunctionPass> Pass, const bool Run) {
    Passes.emplace_back(Run, std::move(Pass));
  }

  /// Adds an unconditionally run pass to this manager.
  void registerPass(std::unique_ptr<BinaryFunctionPass> Pass) {
    Passes.emplace_back(true, std::move(Pass));
  }

  /// Run all registered passes in the order they were added.
  Error runPasses();

  /// Run the standard pipeline. After the final section assignment and before
  /// branch relaxation, \p SelectOutput may remove functions from the output.
  /// It must not add a function, reorder the functions that stay or change
  /// the number of their instructions, not counting pseudo instructions: the
  /// pass manager checks that when the pass has returned without an error.
  /// A pass that did is defective: the fatal error is an internal error. The
  /// pass is also the last point at which BinaryContext::LayoutStartAddress can
  /// be set: a rewriter that puts something of its own before the emitted code
  /// reserves the room there, and the later passes lay the code out from
  /// that address. If the pass checks the branches of the functions that it
  /// leaves in the output, it stores the result in \p FarStubsAreSafe, which
  /// LongJmpPass reads when it runs: see its constructor.
  static Error
  runAllPasses(BinaryContext &BC,
               std::unique_ptr<BinaryFunctionPass> SelectOutput = nullptr,
               const bool *FarStubsAreSafe = nullptr);
};

} // namespace bolt
} // namespace llvm

#endif // BOLT_REWRITE_BINARY_PASS_MANAGER_H
