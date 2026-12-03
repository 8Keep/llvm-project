//===- MachORewriteInstrumentation.h - MachO profiling ----------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The parts of the instrumentation support of MachORewriteInstance
// (MachORewriteInstrumentation.cpp) that the redirection of the entries
// (MachORewriteBranches.cpp) reads.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_LIB_REWRITE_MACHOREWRITEINSTRUMENTATION_H
#define BOLT_LIB_REWRITE_MACHOREWRITEINSTRUMENTATION_H

#include "MachOInstrumentationHooks.h"
#include "bolt/Rewrite/MachORewriteInstance.h"
#include "llvm/ADT/SmallVector.h"
#include <cstdint>

namespace llvm {
namespace bolt {

/// The outcome for the entries that instrumentation redirects: the stubs of the
/// exit functions and the function that is replaced by a profile dump.
struct MachORewriteInstance::InstrumentationRedirects {
  uint64_t DirectHooks = 0, IslandHooks = 0;
  uint64_t DirectPosix = 0, IslandPosix = 0, DirectExit = 0, IslandExit = 0;
  SmallVector<macho_hooks::ExitStub, 2> ActiveExits;
};

} // namespace bolt
} // namespace llvm

#endif
