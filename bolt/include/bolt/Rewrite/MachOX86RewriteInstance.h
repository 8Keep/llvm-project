//===- MachOX86RewriteInstance.h - x86-64 Mach-O rewriter -------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Interface to control an instance of an x86-64 Mach-O binary rewriting
// process. It is experimental: functions are rewritten in place, and nothing
// else in the file is updated. arm64 Mach-O binaries are rewritten by
// MachORewriteInstance.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_REWRITE_MACHO_X86_REWRITE_INSTANCE_H
#define BOLT_REWRITE_MACHO_X86_REWRITE_INSTANCE_H

#include "bolt/Core/Linker.h"
#include "bolt/Rewrite/RewriteInstanceBase.h"
#include "bolt/Utils/NameResolver.h"
#include "llvm/Support/Error.h"
#include <memory>

namespace llvm {
class ToolOutputFile;
class raw_pwrite_stream;
namespace object {
class MachOObjectFile;
} // namespace object

namespace bolt {

class MachOX86RewriteInstance : public RewriteInstanceBase {
  object::MachOObjectFile *InputFile;

  NameResolver NR;

  std::unique_ptr<BOLTLinker> Linker;

  std::unique_ptr<ToolOutputFile> Out;

  void preprocessProfileData();
  void processProfileDataPreCFG();
  void processProfileData();

  void mapInstrumentationSection(StringRef SectionName,
                                 BOLTLinker::SectionMapper MapSection);
  void mapCodeSections(BOLTLinker::SectionMapper MapSection);

  void adjustCommandLineOptions();
  void readSpecialSections();
  void discoverFileObjects();
  void disassembleFunctions();
  void buildFunctionsCFG();
  void postProcessFunctions();
  void runOptimizationPasses();
  void emitAndLink();

  void writeInstrumentationSection(StringRef SectionName, raw_fd_ostream &OS);
  void rewriteFile();

public:
  // This constructor has complex initialization that can fail during
  // construction. Constructors can’t return errors, so clients must test \p Err
  // after the object is constructed. Use `create` method instead.
  MachOX86RewriteInstance(object::MachOObjectFile *InputFile,
                          StringRef ToolPath, raw_ostream &Stdout,
                          raw_ostream &Stderr, Error &Err);

  static Expected<std::unique_ptr<MachOX86RewriteInstance>>
  create(object::MachOObjectFile *InputFile, StringRef ToolPath,
         raw_ostream &Stdout = outs(), raw_ostream &Stderr = errs());
  ~MachOX86RewriteInstance() override;

  Error setProfile(StringRef FileName) override;

  /// Run all the necessary steps to read, optimize and rewrite the binary.
  Error run() override;
};

} // namespace bolt
} // namespace llvm

#endif
