//===- bolt/Rewrite/MachORewriteInstance.h - MachO rewriter -----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Read the layout, compact unwind information and function starts of an
// arm64 Mach-O image. No output file is created by an inspection.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_REWRITE_MACHO_REWRITE_INSTANCE_H
#define BOLT_REWRITE_MACHO_REWRITE_INSTANCE_H

#include "bolt/Passes/LoadsFromCode.h"
#include "bolt/Rewrite/MachODyldInfo.h"
#include "bolt/Rewrite/MachOSkippedFunctions.h"
#include "bolt/Rewrite/MachOUnwindRewriter.h"
#include "bolt/Rewrite/MachOWriter.h"
#include "bolt/Rewrite/RewriteInstanceBase.h"
#include "bolt/Utils/NameResolver.h"
#include "llvm/Support/Error.h"
#include <memory>

namespace llvm {
namespace object {
class MachOObjectFile;
} // namespace object

namespace bolt {

class BinaryContext;
class BinaryFunction;

class MachORewriteInstance : public RewriteInstanceBase {
  object::MachOObjectFile *InputFile;

  NameResolver NR;

  std::unique_ptr<MachOWriter> Writer;

  /// The unwind information of the input and of the new code.
  MachOUnwindRewriter Unwind;
  MachODyldInfo DyldInfo;
  LoadsFromCode LoadedCode;
  DenseSet<const BinaryFunction *> FunctionsWithInteriorPointers;
  SkippedFunctions Skipped;

  /// Address of the Mach-O header.
  uint64_t ImageBase{0};
  uint64_t NewSegmentAddress{0};

  void skipFunction(BinaryFunction &Function, SkipReason Reason);
  std::optional<SkipReason> findMoveObstacle(BinaryFunction &Function,
                                             CompactUnwindEntry &FunctionEntry);
  Error collectCodeReferences();
  Error selectFunctionsToProcess();
  Error preprocessProfileData();
  Error processProfileDataPreCFG();
  Error processProfileData();
  Error disassembleFunctions();
  void buildFunctionsCFG();
  void postProcessFunctions();
  void checkSectionBounds();

  Error runSteps();
  Error discoverStorage();
  Error readSpecialSections();
  Error adjustCommandLineOptions();
  Error discoverFileObjects();
  Error checkRuntimeMetadata() const;

public:
  // This constructor has complex initialization that can fail during
  // construction. Constructors can’t return errors, so clients must test \p Err
  // after the object is constructed. Use `create` method instead.
  MachORewriteInstance(object::MachOObjectFile *InputFile, StringRef ToolPath,
                       raw_ostream &Stdout, raw_ostream &Stderr, Error &Err);

  static Expected<std::unique_ptr<MachORewriteInstance>>
  create(object::MachOObjectFile *InputFile, StringRef ToolPath,
         raw_ostream &Stdout = outs(), raw_ostream &Stderr = errs());

  ~MachORewriteInstance() override;

  Error setProfile(StringRef FileName) override;

  /// Inspect the input image.
  Error run() override;
};

} // namespace bolt
} // namespace llvm

#endif
