//===- RewriteInstanceBase.h - Shared rewriter steps ------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_REWRITE_REWRITE_INSTANCE_BASE_H
#define BOLT_REWRITE_REWRITE_INSTANCE_BASE_H

#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/ParallelUtilities.h"
#include "llvm/Object/ObjectFile.h"
#include <memory>

namespace llvm {
namespace bolt {

class BOLTLinker;
class JITLinkLinker;
class ProfileReaderBase;

/// Common steps in rewriting a binary. The concrete rewriter controls their
/// order and the handling of format-specific data between them.
class RewriteInstanceBase {
  // Format-independent view used by getInputFilename().
  const object::ObjectFile *File;

protected:
  /// Make BOLT's output streams unbuffered so that output survives exit().
  RewriteInstanceBase(const object::ObjectFile *File, StringRef ToolPath,
                      raw_ostream &Stdout, raw_ostream &Stderr);

  StringRef ToolPath;
  std::unique_ptr<ProfileReaderBase> ProfileReader;
  std::unique_ptr<BinaryContext> BC;

  /// Sections created by BOLT will have an internal name that starts with the
  /// following prefix. Note that the prefix is used for a section lookup
  /// internally and the section name in the output might be different.
  static StringRef getNewSecPrefix() { return ".bolt.new"; }

  /// String to be added before the original section name.
  ///
  /// When BOLT creates a new section with the same name as the one in the
  /// input file, it may need to preserve the original section. This prefix
  /// will be added to the name of the original section.
  static StringRef getOrgSecPrefix() { return ".bolt.org"; }

  /// Return the error to report when \p Filename is given as a second profile.
  Error multipleProfilesError(StringRef Filename) const;

  /// Create the reader for the profile in \p Filename, a YAML or an fdata
  /// file.
  void setProfileReader(StringRef Filename);

  /// Finish entry points and jump tables and validate branches and padding.
  /// Invalid padding can exclude a function from code movement, limit its
  /// maximum size, or terminate BOLT with -fail-on-invalid-padding.
  void postProcessEntryPoints();

  /// Build the control flow graphs of the simple functions that are
  /// disassembled with \p WorkFun, one function at a time if
  /// \p ForceSequential is set, and finish the symbol table.
  void buildCFGs(const ParallelUtilities::WorkFuncWithAllocTy &WorkFun,
                 bool ForceSequential);

  /// Save \p ObjectBuffer to a temporary file for -keep-tmp and print its name.
  void saveObject(StringRef ObjectBuffer);

  /// Create a linker that uses the new and original section prefixes.
  std::unique_ptr<JITLinkLinker> createLinker();

  /// Update the output values of the functions from \p Linker, and read
  /// the address map of the emitted code.
  void updateOutputValues(const BOLTLinker &Linker);

  /// Collect the functions that -print-only-file names for printing.
  static void selectFunctionsToPrint();

  /// Return true if the function \p BF should be disassembled.
  static bool shouldDisassemble(const BinaryFunction &BF);

public:
  virtual ~RewriteInstanceBase();

  /// Attach a profile to the rewriter.
  virtual Error setProfile(StringRef Filename) = 0;

  /// Run the format's rewrite pipeline. The caller reports an error that is
  /// returned. A rewriter may also terminate llvm-bolt itself where it finds an
  /// error, after it has printed it.
  virtual Error run() = 0;

  /// Return binary context.
  const BinaryContext &getBinaryContext() const { return *BC; }

  /// Return the name of the input file.
  StringRef getInputFilename() const {
    assert(File && "cannot have an instance without a file");
    return File->getFileName();
  }

  /// If this instance uses a profile, return appropriate profile reader.
  const ProfileReaderBase *getProfileReader() const {
    return ProfileReader.get();
  }
};

} // namespace bolt
} // namespace llvm

#endif
