//===- bolt/Rewrite/RewriteInstanceBase.cpp - Shared rewrite steps --------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "bolt/Rewrite/RewriteInstanceBase.h"
#include "FunctionSelection.h"
#include "bolt/Core/AddressMap.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Core/ParallelUtilities.h"
#include "bolt/Profile/DataReader.h"
#include "bolt/Profile/YAMLProfileReader.h"
#include "bolt/Rewrite/ExecutableFileMemoryManager.h"
#include "bolt/Rewrite/JITLinkLinker.h"
#include "bolt/Utils/CommandLineOpts.h"
#include "bolt/Utils/Utils.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/FileSystem.h"

#define DEBUG_TYPE "bolt"

using namespace llvm;
using namespace bolt;

namespace opts {
extern cl::list<std::string> PrintOnly;
extern cl::opt<std::string> PrintOnlyFile;
} // namespace opts

RewriteInstanceBase::RewriteInstanceBase(const object::ObjectFile *File,
                                         StringRef ToolPath,
                                         raw_ostream &Stdout,
                                         raw_ostream &Stderr)
    : File(File), ToolPath(ToolPath) {
  // Make sure we don't miss any output on core dumps.
  Stdout.SetUnbuffered();
  Stderr.SetUnbuffered();
  LLVM_DEBUG(dbgs().SetUnbuffered());
}

RewriteInstanceBase::~RewriteInstanceBase() = default;

void RewriteInstanceBase::selectFunctionsToPrint() {
  populateFunctionNames(opts::PrintOnlyFile, opts::PrintOnly);
}

bool RewriteInstanceBase::shouldDisassemble(const BinaryFunction &BF) {

  const BinaryContext &BC = BF.getBinaryContext();
  // Disassemble PLT functions for BTI binaries to check if they need landing
  // pads when targeting them in LongJmp.
  if (BC.usesBTI() && BF.isPLTFunction())
    return true;

  if (BF.isPseudo())
    return false;

  if (opts::processAllFunctions())
    return true;

  return !BF.isIgnored();
}

Error RewriteInstanceBase::multipleProfilesError(StringRef Filename) const {
  return make_error<StringError>(Twine("multiple profiles specified: ") +
                                     ProfileReader->getFilename() + " and " +
                                     Filename,
                                 inconvertibleErrorCode());
}

void RewriteInstanceBase::setProfileReader(StringRef Filename) {
  if (YAMLProfileReader::isYAML(Filename))
    ProfileReader = std::make_unique<YAMLProfileReader>(Filename);
  else
    ProfileReader = std::make_unique<DataReader>(Filename);
}

void RewriteInstanceBase::postProcessEntryPoints() {
  for (auto &BFI : BC->getBinaryFunctions()) {
    BinaryFunction &Function = BFI.second;

    if (!shouldDisassemble(Function))
      continue;

    Function.validateInternalBranches();
    Function.postProcessEntryPoints();
    Function.postProcessJumpTables();
  }

  BC->clearJumpTableTempData();
  BC->adjustCodePadding();
}

void RewriteInstanceBase::readExceptionTable(BinaryFunction &Function) {
  ErrorOr<BinarySection &> LSDASection =
      BC->getSectionForAddress(Function.getLSDAAddress());
  check_error(LSDASection.getError(), "failed to get LSDA section");
  ArrayRef<uint8_t> LSDAData = ArrayRef<uint8_t>(
      LSDASection->getData(), LSDASection->getContents().size());
  BC->logBOLTErrorsAndQuitOnFatal(
      Function.parseLSDA(LSDAData, LSDASection->getAddress()));
}

void RewriteInstanceBase::saveObject(StringRef ObjectBuffer) {
  SmallString<128> OutObjectPath;
  sys::fs::getPotentiallyUniqueTempFileName("output", "o", OutObjectPath);
  std::error_code EC;
  raw_fd_ostream FOS(OutObjectPath, EC);
  check_error(EC, "cannot create output object file");
  FOS << ObjectBuffer;
  BC->outs()
      << "BOLT-INFO: intermediary output object file saved for debugging "
         "purposes: "
      << OutObjectPath << "\n";
}

std::unique_ptr<JITLinkLinker> RewriteInstanceBase::createLinker() {
  auto EFMM = std::make_unique<ExecutableFileMemoryManager>(*BC);
  EFMM->setNewSecPrefix(getNewSecPrefix());
  EFMM->setOrgSecPrefix(getOrgSecPrefix());

  return std::make_unique<JITLinkLinker>(*BC, std::move(EFMM));
}

void RewriteInstanceBase::updateOutputValues(const BOLTLinker &Linker) {
  if (std::optional<AddressMap> Map = AddressMap::parse(*BC))
    BC->setIOAddressMap(std::move(*Map));

  for (BinaryFunction *Function : BC->getAllBinaryFunctions())
    Function->updateOutputValues(Linker);
}

void RewriteInstanceBase::buildCFGs(
    const ParallelUtilities::WorkFuncWithAllocTy &WorkFun,
    bool ForceSequential) {
  // Create annotation indices to allow lock-free execution
  BC->MIB->getOrCreateAnnotationIndex("JTIndexReg");
  BC->MIB->getOrCreateAnnotationIndex("NOP");

  ParallelUtilities::PredicateTy SkipPredicate = [&](const BinaryFunction &BF) {
    return !shouldDisassemble(BF) || !BF.isSimple();
  };

  ParallelUtilities::runOnEachFunctionWithUniqueAllocId(
      *BC, ParallelUtilities::SchedulingPolicy::SP_INST_LINEAR, WorkFun,
      SkipPredicate, "disassembleFunctions-buildCFG", ForceSequential);

  BC->postProcessSymbolTable();
}
