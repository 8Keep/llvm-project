//===- bolt/RuntimeLibs/InstrumentationRuntimeLibrary.h ---------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file contains the declaration of the InstrumentationRuntimeLibrary
// class.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_RUNTIMELIBS_INSTRUMENTATION_RUNTIME_LIBRARY_H
#define BOLT_RUNTIMELIBS_INSTRUMENTATION_RUNTIME_LIBRARY_H

#include "bolt/Core/BinaryContext.h"
#include "bolt/Passes/InstrumentationSummary.h"
#include "bolt/RuntimeLibs/RuntimeLibrary.h"
#include <memory>

namespace llvm {
namespace bolt {

/// Data shared by the instrumentation pass, the object emitter and the
/// rewriter.
struct InstrumentationRuntimeABI {
  /// The file-note runtime redirects start/fini through trampolines and puts
  /// counters before configuration. The loaded-table runtime is entered by
  /// the rewriter and puts counters last for zero-fill storage.
  enum class Kind { FileBacked, Loaded };
  Kind Layout = Kind::FileBacked;
  /// When present, the rewriter fills this word with its own unslid address.
  StringRef SlideWord;
  /// Optional alternative to the command-line option's default archive.
  StringRef ArchiveName;
  bool usesRewriterHooks() const { return Layout == Kind::Loaded; }
};

class InstrumentationRuntimeLibrary : public RuntimeLibrary {
public:
  explicit InstrumentationRuntimeLibrary(InstrumentationRuntimeABI ABI = {})
      : ABI(ABI) {}

  /// The runtime installed by the rewriter when instrumentation is requested.
  static InstrumentationRuntimeLibrary &get(BinaryContext &BC) {
    assert(BC.getRuntimeLibrary() &&
           "instrumentation runtime library must be set");
    return static_cast<InstrumentationRuntimeLibrary &>(
        *BC.getRuntimeLibrary());
  }
  const InstrumentationRuntimeABI &getABI() const { return ABI; }

  void setSummary(std::unique_ptr<InstrumentationSummary> &&S) {
    Summary.swap(S);
  }

  /// Return the summary that the instrumentation pass prepared, once it has
  /// run.
  const InstrumentationSummary *getSummary() const { return Summary.get(); }

  void addRuntimeLibSections(std::vector<std::string> &SecNames) const final {
    SecNames.push_back(".bolt.instr.counters");
  }

  Error adjustCommandLineOptions(const BinaryContext &BC) const final;

  void emitBinary(BinaryContext &BC, MCStreamer &Streamer) final;

  void link(BinaryContext &BC, StringRef ToolPath, BOLTLinker &Linker,
            BOLTLinker::SectionsMapper MapSections) override;

  /// Return the requested archive, or the default one for this runtime ABI.
  std::string getRuntimePath(StringRef ToolPath) const;

  /// Return the file name under which that archive is searched for.
  StringRef getRuntimeFileName() const;

  /// Return an upper bound of the size of the code of that archive: the
  /// size of the code sections of its members, as the linker reads them. 0
  /// for a file that link() does not find or cannot read.
  uint64_t getRuntimeSizeBound(StringRef ToolPath) const;

private:
  void resolveEntryHooks(StringRef LibPath, BOLTLinker &Linker);

  /// Serialize the tables read by the profiling runtime. Entry redirects
  /// preserve input entry addresses; other modes use final output addresses.
  std::string buildTables(BinaryContext &BC);

  /// Create a non-allocatable ELF section with read-only tables necessary for
  /// writing the instrumented data profile during program finish. The runtime
  /// library needs to open the program executable file and read this data from
  /// disk, this is not loaded by the system.
  void emitTablesAsELFNote(BinaryContext &BC);

  const InstrumentationRuntimeABI ABI;
  std::unique_ptr<InstrumentationSummary> Summary;
};

} // namespace bolt
} // namespace llvm

#endif
