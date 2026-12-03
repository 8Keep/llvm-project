//===- bolt/Rewrite/JITLinkLinker.h - Linker using JITLink ------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// BOLTLinker using JITLink.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_REWRITE_JITLINK_LINKER_H
#define BOLT_REWRITE_JITLINK_LINKER_H

#include "bolt/Core/Linker.h"
#include "bolt/Rewrite/ExecutableFileMemoryManager.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ExecutionEngine/JITLink/JITLink.h"
#include "llvm/ExecutionEngine/JITLink/JITLinkDylib.h"
#include "llvm/Support/Error.h"

#include <memory>
#include <vector>

namespace llvm {
namespace bolt {

class BinaryContext;

class JITLinkLinker : public BOLTLinker {
private:
  struct Context;
  friend struct Context;

  BinaryContext &BC;
  std::unique_ptr<ExecutableFileMemoryManager> MM;
  jitlink::JITLinkDylib Dylib{"main"};
  std::vector<jitlink::JITLinkMemoryManager::FinalizedAlloc> Allocs;
  StringMap<SymbolInfo> Symtab;
  /// A link with this linker has failed. It does not link again.
  bool LinkFailed = false;

public:
  JITLinkLinker(BinaryContext &BC,
                std::unique_ptr<ExecutableFileMemoryManager> MM);
  ~JITLinkLinker();

  /// A SectionsMapper that can fail to place the sections. The link fails
  /// with the error that it returns.
  using CheckedSectionsMapper = std::function<Error(SectionMapper)>;

  /// Link \p Obj. A failure is printed, and it ends the process.
  void loadObject(MemoryBufferRef Obj, SectionsMapper MapSections) override;

  /// Link one named-section object into a fresh context and return any
  /// error. After a failure during linking the context can only be destroyed.
  Error linkObject(MemoryBufferRef Obj, CheckedSectionsMapper MapSections);

  std::optional<SymbolInfo> lookupSymbolInfo(StringRef Name) const override;

  static SmallVector<jitlink::Block *, 2>
  orderedBlocks(const jitlink::Section &Section);
  static size_t sectionSize(const jitlink::Section &Section);

private:
  /// Return true if nothing has been linked into the sections of BC.
  bool isFresh() const;

  Error linkGraph(std::unique_ptr<jitlink::LinkGraph> G,
                  CheckedSectionsMapper MapSections);

  /// Make BC safe to destroy after a link in a fresh linker that failed:
  /// drop the symbols and what the sections that took part point to.
  void discardFailedLink();
};

} // namespace bolt
} // namespace llvm

#endif // BOLT_REWRITE_JITLINK_LINKER_H
