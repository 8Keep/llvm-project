//===- MachOInstrumentationLinker.h - Link the Mach-O runtime -------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_LIB_REWRITE_MACHOINSTRUMENTATIONLINKER_H
#define BOLT_LIB_REWRITE_MACHOINSTRUMENTATIONLINKER_H

#include "bolt/Rewrite/JITLinkLinker.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"

namespace llvm::bolt {
class BinaryContext;

/// Link the emitted AArch64 ELF object and runtime archive members, rejecting
/// relocations that would require a dynamic fixup in the Mach-O image.
/// What the checks before the link find is returned as a rejection that
/// starts with "Mach-O instrumentation: ". An error of \p MapSections and a
/// failure of the link itself are returned as the linker reports them.
Error linkMachOInstrumentation(JITLinkLinker &Linker, BinaryContext &BC,
                               ArrayRef<MemoryBufferRef> Objects,
                               JITLinkLinker::CheckedSectionsMapper MapSections,
                               StringRef ArchivePath = {});
} // namespace llvm::bolt

#endif
