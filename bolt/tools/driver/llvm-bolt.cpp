//===- bolt/tools/driver/llvm-bolt.cpp - Feedback-directed optimizer ------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This is a binary optimizer that will take 'perf' output and change
// basic block layout for better performance (a.k.a. branch straightening),
// plus some other optimizations that are better performed on a binary.
//
//===----------------------------------------------------------------------===//

#include "bolt/Profile/DataAggregator.h"
#include "bolt/Rewrite/MachORewriteInstance.h"
#include "bolt/Rewrite/MachOX86RewriteInstance.h"
#include "bolt/Rewrite/RewriteInstance.h"
#include "bolt/Utils/CommandLineOpts.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Object/Binary.h"
#include "llvm/Object/MachOUniversal.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Errc.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/ManagedStatic.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/PrettyStackTrace.h"
#include "llvm/Support/Signals.h"
#include "llvm/Support/TargetSelect.h"

#define DEBUG_TYPE "bolt"

using namespace llvm;
using namespace object;
using namespace bolt;

namespace opts {

static cl::OptionCategory *BoltCategories[] = {&BoltCategory,
                                               &BoltOptCategory,
                                               &BoltRelocCategory,
                                               &BoltInstrCategory,
                                               &BoltOutputCategory};

static cl::OptionCategory *BoltDiffCategories[] = {&BoltDiffCategory};

static cl::OptionCategory *Perf2BoltCategories[] = {&AggregatorCategory,
                                                    &BoltOutputCategory};

static cl::opt<std::string> InputFilename(cl::Positional,
                                          cl::desc("<executable>"),
                                          cl::Required, cl::cat(BoltCategory),
                                          cl::sub(cl::SubCommand::getAll()));

static cl::opt<std::string>
InputDataFilename("data",
  cl::desc("<data file>"),
  cl::cat(BoltCategory));

static cl::alias
BoltProfile("b",
  cl::desc("alias for -data"),
  cl::aliasopt(InputDataFilename),
  cl::cat(BoltCategory));

static cl::opt<std::string>
    LogFile("log-file",
            cl::desc("redirect journaling to a file instead of stdout/stderr"),
            cl::Hidden, cl::cat(BoltCategory));

static cl::opt<std::string>
    ReportJSON("report-json",
               cl::desc("write run statistics and resource usage as JSON to "
                        "<file> after successful processing"),
               cl::value_desc("file"), cl::cat(BoltCategory));

static cl::opt<std::string>
InputDataFilename2("data2",
  cl::desc("<data file>"),
  cl::cat(BoltCategory));

static cl::opt<std::string>
InputFilename2(
  cl::Positional,
  cl::desc("<executable>"),
  cl::Optional,
  cl::cat(BoltDiffCategory));

} // namespace opts

static StringRef ToolName;

/// Driver errors use stderr; Mach-O input diagnostics also go to the log file.
[[noreturn]] static void fail(const Twine &Message, StringRef Source = ToolName,
                              raw_ostream *Log = nullptr) {
  errs() << Source << ": " << Message << '\n';
  if (Log) {
    *Log << Source << ": " << Message << '\n';
    Log->flush();
  }
  exit(1);
}

[[noreturn]] static void failFile(StringRef File, const Twine &Message,
                                  raw_ostream *Log = nullptr) {
  fail("'" + File + "': " + Message, ToolName, Log);
}

[[noreturn]] static void report_error(StringRef File, Error E,
                                      raw_ostream *Log = nullptr) {
  assert(E);
  failFile(File, toString(std::move(E)) + ".", Log);
}

[[noreturn]] static void report_error(StringRef File, std::error_code EC) {
  assert(EC);
  report_error(File, errorCodeToError(EC));
}

static void printBoltRevision(llvm::raw_ostream &OS) {
  OS << "BOLT revision " << BoltRevision << "\n";
}

void perf2boltMode(int argc, char **argv) {
  cl::HideUnrelatedOptions(ArrayRef(opts::Perf2BoltCategories));
  cl::AddExtraVersionPrinter(printBoltRevision);
  cl::parseCommandLineOptions(
      opts::LibraryOptionsCtx, ArrayRef(argv, argc),
      "perf2bolt - BOLT data aggregator\n"
      "\nEXAMPLE: perf2bolt -p=perf.data executable -o data.fdata\n");
  if (!opts::InputDataFilename.empty())
    fail("unknown -data option.");
  if (opts::OutputFilename.empty())
    fail("expected -o=<output file> option.");
  opts::AggregateOnly = true;
  opts::ShowDensity = true;
}

void boltDiffMode(int argc, char **argv) {
  // ResetStatistics() between the binaries only clears registered statistics.
  EnableStatistics(/*DoPrintOnExit=*/false);
  cl::HideUnrelatedOptions(ArrayRef(opts::BoltDiffCategories));
  cl::AddExtraVersionPrinter(printBoltRevision);
  cl::parseCommandLineOptions(
      opts::LibraryOptionsCtx, ArrayRef(argv, argc),
      "llvm-boltdiff - BOLT binary diff tool\n"
      "\nEXAMPLE: llvm-boltdiff -data=a.fdata -data2=b.fdata exec1 exec2\n");
  if (opts::InputDataFilename2.empty())
    fail("expected -data2=<filename> option.");
  if (opts::InputDataFilename.empty())
    fail("expected -data=<filename> option.");
  if (opts::InputFilename2.empty())
    fail("expected second binary name.");
  if (opts::InputFilename.empty())
    fail("expected binary.");
  opts::DiffOnly = true;
}

void boltMode(int argc, char **argv) {
  cl::HideUnrelatedOptions(ArrayRef(opts::BoltCategories));
  // Register the target printer for --version.
  cl::AddExtraVersionPrinter(printBoltRevision);
  cl::AddExtraVersionPrinter(TargetRegistry::printRegisteredTargetsForVersion);

  cl::parseCommandLineOptions(opts::LibraryOptionsCtx, ArrayRef(argv, argc),
                              "BOLT - Binary Optimization and Layout Tool\n");

  if (opts::OutputFilename.empty())
    fail("expected -o=<output file> option.");
}

/// An option that only the rewriter of arm64 Mach-O files reads is an error
/// for every other input.
static void rejectArm64MachOOptions(raw_ostream *Log = nullptr) {
  const StringRef Option = MachORewriteInstance::findOwnOptionOnCommandLine();
  if (!Option.empty())
    fail("--" + Option + " requires an arm64 Mach-O input", ToolName, Log);
}

static std::unique_ptr<RewriteInstanceBase>
createRewriter(Binary &Bin, int Argc, char **Argv, StringRef ToolPath,
               raw_ostream &Out, raw_ostream &Err, raw_ostream *Log) {
  // Only Mach-O input diagnostics go to the requested log file as well.
  auto take = [&](auto Result) -> std::unique_ptr<RewriteInstanceBase> {
    if (!Result)
      report_error(opts::InputFilename, Result.takeError(), Log);
    return std::move(*Result);
  };
  if (auto *ELF = dyn_cast<ELFObjectFileBase>(&Bin)) {
    rejectArm64MachOOptions();
    return take(RewriteInstance::create(ELF, Argc, Argv, ToolPath, Out, Err));
  }
  if (auto *MachO = dyn_cast<MachOObjectFile>(&Bin)) {
    if (opts::AggregateOnly)
      failFile(opts::InputFilename,
               "profiles of Mach-O files cannot be aggregated", Log);
    if (!opts::InputFilename2.empty())
      failFile(opts::InputFilename2, "unexpected second input file", Log);
    if (!opts::PerfData.empty())
      failFile(opts::InputFilename, "-p is not supported for Mach-O files",
               Log);
    if (!opts::ReportJSON.empty())
      failFile(opts::InputFilename,
               "--report-json is not supported for Mach-O files", Log);
    // The x86-64 Mach-O rewriter has its own pipeline.
    if (MachO->getArch() == Triple::x86_64) {
      rejectArm64MachOOptions(Log);
      return take(MachOX86RewriteInstance::create(MachO, ToolPath, Out, Err));
    }
    return take(MachORewriteInstance::create(MachO, ToolPath, Out, Err));
  }
  if (isa<MachOUniversalBinary>(&Bin))
    failFile(opts::InputFilename,
             "universal files are not supported. Extract "
             "the arm64 part with lipo -thin arm64, if the file has one",
             Log);
  report_error(opts::InputFilename, object_error::invalid_file_type);
}

int main(int argc, char **argv) {
  const auto StartTime = std::chrono::steady_clock::now();

  // Print a stack trace if we signal out.
  sys::PrintStackTraceOnErrorSignal(argv[0]);
  PrettyStackTraceProgram X(argc, argv);

  llvm_shutdown_obj Y; // Call llvm_shutdown() on exit.

  std::string ToolPath = llvm::sys::fs::getMainExecutable(argv[0], nullptr);

  // Initialize targets and assembly printers/parsers.
#define BOLT_TARGET(target)                                                    \
  LLVMInitialize##target##TargetInfo();                                        \
  LLVMInitialize##target##TargetMC();                                          \
  LLVMInitialize##target##AsmParser();                                         \
  LLVMInitialize##target##Disassembler();                                      \
  LLVMInitialize##target##Target();                                            \
  LLVMInitialize##target##AsmPrinter();

#include "bolt/Core/TargetConfig.def"

  ToolName = argv[0];

  if (llvm::sys::path::filename(ToolName).starts_with("perf2bolt"))
    perf2boltMode(argc, argv);
  else if (llvm::sys::path::filename(ToolName).starts_with("llvm-boltdiff"))
    boltDiffMode(argc, argv);
  else
    boltMode(argc, argv);

  // Statistics register only if enabled before their first update.
  if (!opts::ReportJSON.empty())
    EnableStatistics(/*DoPrintOnExit=*/false);

  if (!sys::fs::exists(opts::InputFilename))
    report_error(opts::InputFilename, errc::no_such_file_or_directory);

  // Initialize journaling streams
  raw_ostream *BOLTJournalOut = &outs();
  raw_ostream *BOLTJournalErr = &errs();
  // RAII obj to keep log file open throughout execution
  std::unique_ptr<raw_fd_ostream> LogFileStream;
  if (!opts::LogFile.empty()) {
    std::error_code LogEC;
    LogFileStream = std::make_unique<raw_fd_ostream>(
        opts::LogFile, LogEC, sys::fs::OpenFlags::OF_None);
    if (LogEC)
      fail("cannot open requested log file for writing: " + LogEC.message(),
           "BOLT-ERROR");
    BOLTJournalOut = LogFileStream.get();
    BOLTJournalErr = LogFileStream.get();
  }

  // Attempt to open the binary.
  if (!opts::DiffOnly) {
    Expected<OwningBinary<Binary>> BinaryOrErr =
        createBinary(opts::InputFilename);
    if (Error E = BinaryOrErr.takeError())
      report_error(opts::InputFilename, std::move(E));
    Binary &Bin = *BinaryOrErr->getBinary();
    raw_ostream *Log = isa<MachOObjectFile, MachOUniversalBinary>(&Bin)
                           ? LogFileStream.get()
                           : nullptr;
    std::unique_ptr<RewriteInstanceBase> RI = createRewriter(
        Bin, argc, argv, ToolPath, *BOLTJournalOut, *BOLTJournalErr, Log);
    if (opts::AggregateOnly || !opts::PerfData.empty()) {
      // The factory rejects aggregation and perf data for non-ELF inputs.
      if (opts::AggregateOnly && !RI->getBinaryContext().isAArch64() &&
          opts::ArmSPE)
        fail("-spe is available only on AArch64.");
      if (opts::PerfData.empty() && opts::AggregateOnly)
        fail("missing required -perfdata option.");
      for (StringRef File : opts::PerfData)
        if (Error E = RI->setProfile(File))
          report_error(File, std::move(E));
    }
    if (!opts::InputDataFilename.empty())
      if (Error E = RI->setProfile(opts::InputDataFilename))
        report_error(opts::InputDataFilename, std::move(E), Log);
    if (Error E = RI->run())
      report_error(opts::InputFilename, std::move(E), Log);

    if (!opts::ReportJSON.empty() && isa<ELFObjectFileBase>(&Bin))
      if (Error E = static_cast<RewriteInstance &>(*RI).writeReportJSON(
              opts::ReportJSON, StartTime))
        report_error(opts::ReportJSON, std::move(E));

    return EXIT_SUCCESS;
  }

  // Bolt-diff
  Expected<OwningBinary<Binary>> BinaryOrErr1 =
      createBinary(opts::InputFilename);
  Expected<OwningBinary<Binary>> BinaryOrErr2 =
      createBinary(opts::InputFilename2);
  if (Error E = BinaryOrErr1.takeError())
    report_error(opts::InputFilename, std::move(E));
  if (Error E = BinaryOrErr2.takeError())
    report_error(opts::InputFilename2, std::move(E));
  Binary &Binary1 = *BinaryOrErr1.get().getBinary();
  Binary &Binary2 = *BinaryOrErr2.get().getBinary();
  if (auto *ELFObj1 = dyn_cast<ELFObjectFileBase>(&Binary1)) {
    if (auto *ELFObj2 = dyn_cast<ELFObjectFileBase>(&Binary2)) {
      rejectArm64MachOOptions();
      auto RI1OrErr = RewriteInstance::create(ELFObj1, argc, argv, ToolPath);
      if (Error E = RI1OrErr.takeError())
        report_error(opts::InputFilename, std::move(E));
      RewriteInstance &RI1 = *RI1OrErr.get();
      if (Error E = RI1.setProfile(opts::InputDataFilename))
        report_error(opts::InputDataFilename, std::move(E));
      auto RI2OrErr = RewriteInstance::create(ELFObj2, argc, argv, ToolPath);
      if (Error E = RI2OrErr.takeError())
        report_error(opts::InputFilename2, std::move(E));
      RewriteInstance &RI2 = *RI2OrErr.get();
      if (Error E = RI2.setProfile(opts::InputDataFilename2))
        report_error(opts::InputDataFilename2, std::move(E));
      outs() << "BOLT-DIFF: *** Analyzing binary 1: " << opts::InputFilename
             << "\n";
      outs() << "BOLT-DIFF: *** Binary 1 fdata:     " << opts::InputDataFilename
             << "\n";
      if (Error E = RI1.run())
        report_error(opts::InputFilename, std::move(E));
      outs() << "BOLT-DIFF: *** Analyzing binary 2: " << opts::InputFilename2
             << "\n";
      outs() << "BOLT-DIFF: *** Binary 2 fdata:     "
             << opts::InputDataFilename2 << "\n";
      if (Error E = RI2.run())
        report_error(opts::InputFilename2, std::move(E));
      RI1.compare(RI2);
    } else {
      report_error(opts::InputFilename2, object_error::invalid_file_type);
    }
  } else {
    report_error(opts::InputFilename, object_error::invalid_file_type);
  }

  return EXIT_SUCCESS;
}
