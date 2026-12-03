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
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ExecutionEngine/JITLink/JITLink.h"
#include "llvm/ExecutionEngine/JITLink/JITLinkDylib.h"
#include "llvm/Support/Error.h"
#include <string>

#include <memory>
#include <vector>

namespace llvm {
namespace bolt {

class BinaryContext;

/// The error of JITLinkLinker::loadObjects() for a symbol that more than one
/// of the objects defines.
class DuplicateSymbolError : public ErrorInfo<DuplicateSymbolError> {
  std::string Name;

public:
  static char ID;
  explicit DuplicateSymbolError(StringRef Name) : Name(Name) {}
  void log(raw_ostream &OS) const override {
    OS << "duplicate symbol: " << Name;
  }
  std::error_code convertToErrorCode() const override {
    return inconvertibleErrorCode();
  }
};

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

  /// Link \p Obj like loadObject(), and return a failure as loadObjects()
  /// does. The linker has to be fresh as for loadObjects(), and every
  /// section of the object that is not empty needs a name.
  Error linkObject(MemoryBufferRef Obj, CheckedSectionsMapper MapSections);

  /// Link a nonempty set of objects for the same target in a fresh linker:
  /// nothing has been linked into the sections of the BinaryContext, with
  /// this linker or with another one.
  /// Resolve references between their loadable sections before running any
  /// fixups. Definitions must be unambiguous; this is not archive selection.
  /// Sections of object N > 0 have a .bolt.extra.N suffix. MapSections runs
  /// once and must map each non-link-only section at its advertised
  /// alignment, which is the largest alignment of its parts. Object buffers
  /// must remain live until this returns.
  ///
  /// Prepare, if supplied, may resolve image symbols and validate the graph.
  /// It is the last step before the link: an error after it is a
  /// failure of the link.
  ///
  /// Two things are left to the caller. The graph has no definition for an
  /// absolute symbol of an object, so a reference to one from another object is
  /// resolved only if Prepare defines it. Sections of one object that have the
  /// same name are parts of one section, in address order in the object, which
  /// is not an order if the object gives all of them the address zero.
  ///
  /// A failure is returned. A failure before the link (an object that cannot be
  /// read, a definition that is ambiguous, an error of Prepare) leaves the
  /// linker fresh. After a failure of the link (an error of MapSections, a
  /// section that is not mapped or overlaps another one, a symbol that is not
  /// found, a fixup that does not reach) the BinaryContext may only be
  /// destroyed: it must not be passed to another link or to emission. JITLink
  /// has released the memory of the link, so the linker drops its symbols and
  /// what the sections that took part point to, which makes the context safe to
  /// destroy. It does not link again: this function returns an error, and
  /// loadObject() asserts.
  Error
  loadObjects(ArrayRef<MemoryBufferRef> Objects,
              CheckedSectionsMapper MapSections,
              function_ref<Error(jitlink::LinkGraph &)> Prepare = nullptr);

  std::optional<SymbolInfo> lookupSymbolInfo(StringRef Name) const override;

  static SmallVector<jitlink::Block *, 2>
  orderedBlocks(const jitlink::Section &Section);
  static size_t sectionSize(const jitlink::Section &Section);

private:
  /// Return true if nothing has been linked into the sections of BC.
  bool isFresh() const;

  /// Link \p G and return its failure. \p Grouped selects the rules of
  /// loadObjects().
  Error linkGraph(std::unique_ptr<jitlink::LinkGraph> G,
                  CheckedSectionsMapper MapSections, bool Grouped);

  /// Make BC safe to destroy after a link in a fresh linker that failed:
  /// drop the symbols and what the sections that took part point to.
  void discardFailedLink();
};

} // namespace bolt
} // namespace llvm

#endif // BOLT_REWRITE_JITLINK_LINKER_H
