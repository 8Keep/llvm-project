//===- bolt/Rewrite/MachORewriteInstance.cpp - MachO rewriter -------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file implements the steps that MachORewriteInstance runs to turn the
// input into the output: reading the file, the options, the profile,
// disassembly, the optimization passes, emission and linking, the layout of the
// new segments, and writing the file.
//
// The other member functions of the class are in MachORewriteBranches.cpp,
// MachORewriteInstrumentation.cpp, MachORewriteSelection.cpp and
// MachORewriteUnwind.cpp.
//
//===----------------------------------------------------------------------===//

#include "bolt/Rewrite/MachORewriteInstance.h"
#include "MachOInstrumentationHooks.h"
#include "MachORewriteInternal.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryEmitter.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Core/MCPlusBuilder.h"
#include "bolt/Core/NoReturnAnalysis.h"
#include "bolt/Core/ParallelUtilities.h"
#include "bolt/Passes/BinaryPasses.h"
#include "bolt/Passes/EntryRedirect.h"
#include "bolt/Passes/FarStubSafety.h"
#include "bolt/Passes/MoveSafety.h"
#include "bolt/Passes/PLTCall.h"
#include "bolt/Profile/ProfileReaderBase.h"
#include "bolt/Rewrite/BinaryPassManager.h"
#include "bolt/Rewrite/JITLinkLinker.h"
#include "bolt/Rewrite/MachOWriter.h"
#include "bolt/Rewrite/RewriteInstance.h"
#include "bolt/RuntimeLibs/RuntimeLibrary.h"
#include "bolt/Utils/CommandLineOpts.h"
#include "bolt/Utils/Utils.h"
#include "llvm/BinaryFormat/MachO.h"
#include "llvm/MC/MCObjectStreamer.h"
#include "llvm/Object/MachO.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/Errc.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/ToolOutputFile.h"
#include <map>
#include <memory>
#include <optional>

namespace opts {

using namespace llvm;
extern cl::opt<bolt::FrameOptimizationType> FrameOptimization;
extern cl::opt<bolt::IndirectCallPromotionType> ICP;
extern cl::opt<bool> InstrumentationWaitForks;
extern cl::opt<uint32_t> InstrumentationSleepTime;
extern cl::opt<bool> InstrumentationNoCountersClear;
extern cl::opt<std::string> InstrumentationBinpath;
extern cl::opt<bool> KeepTmp;
extern cl::opt<bool> Lite;
extern cl::opt<bolt::FarStubSafety::IndirectTargets>
    MachOIndirectTargetsReadX16;
extern cl::opt<bolt::PLTCall::OptType> PLT;
extern cl::opt<bool> PrintAll;
extern cl::opt<bool> PrintCFG;
extern cl::opt<bool> PrintDisasm;
extern cl::opt<std::string> PrintOnlyFile;
extern cl::opt<std::string> SaveProfile;
// The check that the inliner makes before it does anything.
extern bool inliningEnabled();

cl::opt<bool> MachOAllowSectionless(
    "macho-allow-sectionless",
    cl::desc(
        "let the optimizer emit the new code of an arm64 Mach-O file without "
        "a section or symbols if the load commands have no room for a section "
        "header. llvm-strip, llvm-objcopy and other tools that rebuild a file "
        "from its sections drop such code without a diagnostic. Without this "
        "option BOLT stops and prints the -Wl,-headerpad value to relink with"),
    cl::init(false), cl::cat(BoltCategory));

cl::opt<bool> MachOReuseUnwindEntries(
    "macho-reuse-unwind-entries",
    cl::desc(
        "if the unwind table of an arm64 Mach-O file has no room for the new "
        "code of all functions, leave out the entries of the original code "
        "that BOLT expects not to run: more functions get new code. If "
        "the program enters such code in a way that BOLT does not see, it "
        "can no longer unwind from there"),
    cl::init(true), cl::cat(BoltCategory));

static cl::opt<bool> MachOKeepUUID(
    "macho-keep-uuid",
    cl::desc("keep the UUID of a Mach-O input file instead of giving the "
             "output a new one"),
    cl::cat(BoltCategory));

} // namespace opts

namespace llvm {
namespace bolt {

/// Terminate llvm-bolt after an error that was reported. BOLT's output can go
/// to a file.
[[noreturn]] static void exitWithError(const BinaryContext &BC) {
  BC.outs().flush();
  BC.errs().flush();
  exit(1);
}

char RejectionError::ID = 0;

void RejectionError::log(raw_ostream &OS) const {
  OS << "BOLT-ERROR: " << Message;
}

std::error_code RejectionError::convertToErrorCode() const {
  return inconvertibleErrorCode();
}

Error createRejection(const Twine &Message) {
  return make_error<RejectionError>(Message);
}

Error createRejection(StringRef Step, Error E) {
  return createRejection("'" + Step + "': " + toString(std::move(E)) + ".");
}

Error rejectUnsupportedOptions(ArrayRef<UnsupportedOption> Rules) {
  for (const UnsupportedOption &Rule : Rules) {
    if (!Rule.Requested)
      continue;
    if (Rule.Name.empty())
      return createRejection(Rule.Reason);
    return createRejection("-" + Rule.Name + " " + Rule.Reason);
  }
  return Error::success();
}

Error rejectFailedLink(Error E) {
  if (!E || E.isA<RejectionError>())
    return E;
  return createRejection("JITLink failed: " + toString(std::move(E)));
}

/// Terminate llvm-bolt if \p E is a rejection by a step or a fatal error of
/// BOLT, after printing its line to BOLT's output. A fatal error without a
/// message was reported before and is not printed again. Return every other
/// error.
static Error exitOnRejection(const BinaryContext &BC, Error E) {
  return handleErrors(
      std::move(E),
      [&](const RejectionError &Rejection) {
        Rejection.log(BC.errs());
        BC.errs() << '\n';
        exitWithError(BC);
      },
      [&](std::unique_ptr<BOLTError> Fatal) -> Error {
        if (!Fatal->isFatal())
          return Error(std::move(Fatal));
        // Like logBOLTErrorsAndQuitOnFatal(): no message, already printed.
        if (!Fatal->getMessage().empty())
          Fatal->log(BC.errs());
        exitWithError(BC);
      });
}

#define DEBUG_TYPE "bolt"

Expected<std::unique_ptr<MachORewriteInstance>>
MachORewriteInstance::create(object::MachOObjectFile *InputFile,
                             StringRef ToolPath, raw_ostream &Stdout,
                             raw_ostream &Stderr) {
  Error Err = Error::success();
  auto MachORI = std::make_unique<MachORewriteInstance>(InputFile, ToolPath,
                                                        Stdout, Stderr, Err);
  if (Err)
    return std::move(Err);
  return std::move(MachORI);
}

StringRef MachORewriteInstance::findOwnOptionOnCommandLine() {
  // Every option that only this rewriter reads. The order decides which
  // of several the caller names.
  const cl::Option *const Options[] = {
      &opts::MachOAllowSectionless, &opts::MachOIndirectTargetsReadX16,
      &opts::MachOKeepUUID, &opts::MachONoUnwindFunctions,
      &opts::MachOReuseUnwindEntries};
  for (const cl::Option *Option : Options)
    if (Option->getNumOccurrences())
      return Option->ArgStr;
  return StringRef();
}

MachORewriteInstance::MachORewriteInstance(object::MachOObjectFile *InputFile,
                                           StringRef ToolPath,
                                           raw_ostream &Stdout,
                                           raw_ostream &Stderr, Error &Err)
    : RewriteInstanceBase(InputFile, ToolPath, Stdout, Stderr),
      InputFile(InputFile), DyldInfo(*InputFile) {
  ErrorAsOutParameter EAO(&Err);

  // Unwind information and the way to redirect a function are specific to the
  // architecture.
  const uint32_t CPUSubtype =
      InputFile->getHeader().cpusubtype & ~MachO::CPU_SUBTYPE_MASK;
  if (!InputFile->is64Bit() || InputFile->getArch() != Triple::aarch64 ||
      CPUSubtype == MachO::CPU_SUBTYPE_ARM64E) {
    Err = createStringError(errc::not_supported,
                            CPUSubtype == MachO::CPU_SUBTYPE_ARM64E
                                ? "arm64e Mach-O files are not supported"
                                : "only arm64 Mach-O files are supported");
    return;
  }

  // Other platforms have other rules for what a program may do, and the
  // runtime library is one for macOS.
  bool IsMacOS = false;
  bool IsOtherPlatform = false;
  for (const MachOObjectFile::LoadCommandInfo &LC :
       InputFile->load_commands()) {
    switch (LC.C.cmd) {
    case MachO::LC_BUILD_VERSION:
      if (InputFile->getBuildVersionLoadCommand(LC).platform ==
          MachO::PLATFORM_MACOS)
        IsMacOS = true;
      else
        IsOtherPlatform = true;
      break;
    case MachO::LC_VERSION_MIN_MACOSX:
      IsMacOS = true;
      break;
    case MachO::LC_VERSION_MIN_IPHONEOS:
    case MachO::LC_VERSION_MIN_TVOS:
    case MachO::LC_VERSION_MIN_WATCHOS:
      IsOtherPlatform = true;
      break;
    default:
      break;
    }
  }
  if (!IsMacOS || IsOtherPlatform) {
    Err = createStringError(
        errc::not_supported,
        IsOtherPlatform ? "only Mach-O files for macOS are supported"
                        : "only Mach-O files for macOS are supported, and the "
                          "file does not name its platform");
    return;
  }

  const Triple InputTriple = InputFile->makeTriple();
  // BOLT's relocation handler and emitter describe AArch64 relocations in ELF
  // terms. Link an ELF object and place its contents in the output image.
  Triple EmitTriple = InputTriple;
  EmitTriple.setObjectFormat(Triple::ELF);
  auto BCOrErr = BinaryContext::createBinaryContext(
      InputTriple, EmitTriple, std::make_shared<orc::SymbolStringPool>(),
      InputFile->getFileName(), nullptr, /*IsPIC=*/true,
      DWARFContext::create(*InputFile), {Stdout, Stderr});
  if (Error E = BCOrErr.takeError()) {
    Err = std::move(E);
    return;
  }
  BC = std::move(BCOrErr.get());
  if (opts::Instrument)
    setInstrumentationRuntime();
  BC->initializeRelocationHandler(
      createRelocationHandler(BC->TheTriple->getArch()));
  BC->initializeRawCodeHandler(createRawCodeHandler(BC->TheTriple->getArch()));
  // The code of an image for macOS follows Apple's procedure call standard.
  // The triple of the image does not say so: it names no operating system.
  BC->initializeTarget(std::unique_ptr<MCPlusBuilder>(createMCPlusBuilder(
      BC->TheTriple->getArch(), BC->MIA.get(), BC->MII.get(), BC->MRI.get(),
      BC->STI.get(), AArch64PCS::Darwin)));
}

MachORewriteInstance::~MachORewriteInstance() {}

Error MachORewriteInstance::setProfile(StringRef Filename) {
  if (!sys::fs::exists(Filename))
    return errorCodeToError(make_error_code(errc::no_such_file_or_directory));

  if (ProfileReader)
    return multipleProfilesError(Filename);

  setProfileReader(Filename);
  return Error::success();
}

Error MachORewriteInstance::preprocessProfileData() {
  if (!ProfileReader)
    return Error::success();
  BC->outs() << "BOLT-INFO: pre-processing profile using "
             << ProfileReader->getReaderName() << '\n';
  if (Error E = ProfileReader->preprocessProfile(*BC))
    return createRejection("cannot pre-process profile", std::move(E));
  return Error::success();
}

Error MachORewriteInstance::processProfileDataPreCFG() {
  if (!ProfileReader)
    return Error::success();
  if (Error E = ProfileReader->readProfilePreCFG(*BC))
    return createRejection("cannot read profile pre-CFG", std::move(E));
  return Error::success();
}

Error MachORewriteInstance::processProfileData() {
  if (!ProfileReader)
    return Error::success();
  if (Error E = ProfileReader->readProfile(*BC))
    return createRejection("cannot read profile", std::move(E));

  // Release memory used by profile reader.
  ProfileReader.reset();
  return Error::success();
}

Error MachORewriteInstance::discoverStorage() {
  Expected<std::unique_ptr<MachOWriter>> WriterOrErr =
      MachOWriter::create(*InputFile);
  if (!WriterOrErr)
    return WriterOrErr.takeError();
  Writer = std::move(*WriterOrErr);
  Writer->setKeepUUID(opts::MachOKeepUUID);
  Writer->setOutputName(opts::OutputFilename);

  ImageBase = Writer->getImageBase();
  NewSegmentAddress = Writer->getNewSegmentAddress();
  NewSegmentEndAddress = NewSegmentAddress;
  NewCodeEndAddress = NewSegmentAddress;

  if (NewSegmentAddress - ImageBase > MaxImageSize)
    return createStringError(
        errc::not_supported,
        "the segments of the image take more than 1.75 GiB of address space");

  BC->PageAlign = Writer->getPageSize();
  BC->RegularPageSize = Writer->getPageSize();
  BC->FirstAllocAddress = ImageBase;
  BC->LayoutStartAddress = NewSegmentAddress;

  return Error::success();
}

/// Return the protections that the segment of \p Section has when the image
/// is loaded, together with the ones that the program can give it.
static uint32_t getSegmentProtections(const object::MachOObjectFile &File,
                                      const object::SectionRef &Section) {
  // The sections of a file are numbered in the order of its segments.
  const unsigned Index = File.getSectionID(Section);
  unsigned NumSections = 0;
  for (const object::MachOObjectFile::LoadCommandInfo &LC :
       File.load_commands()) {
    if (LC.C.cmd != MachO::LC_SEGMENT_64)
      continue;
    const MachO::segment_command_64 Segment = File.getSegment64LoadCommand(LC);
    NumSections += Segment.nsects;
    if (Index < NumSections)
      return Segment.initprot | Segment.maxprot;
  }
  return 0;
}

Error MachORewriteInstance::readSpecialSections() {
  for (const object::SectionRef &Section : InputFile->sections()) {
    Expected<StringRef> SectionName = Section.getName();
    check_error(SectionName.takeError(), "cannot get section name");
    // Only register sections with names.
    if (SectionName->empty())
      continue;
    const BinarySection &Registered = BC->registerSection(Section);
    // A section without bytes has no code: a program can have one for the
    // sake of a symbol.
    const bool HasCode = Registered.isText() && Registered.getSize();
    // The code of a section is read from the file.
    if (HasCode && MachO::isVirtualSection(InputFile->getSectionType(Section)))
      return createRejection("the code section " + Registered.getName() +
                             " is a zero-fill section, which has no bytes in "
                             "the file");
    // The code in the file is assumed to be the code that runs. A program can
    // change the code of a segment that it can write, or that it can make
    // writable.
    if (HasCode &&
        (getSegmentProtections(*InputFile, Section) & MachO::VM_PROT_WRITE))
      return createRejection(
          "the code section " + Registered.getName() +
          " is in a segment that the program can write, so its code in the "
          "file is not necessarily the code that runs");
    LLVM_DEBUG(
        dbgs() << "BOLT-DEBUG: registering section " << *SectionName << " @ 0x"
               << Twine::utohexstr(Section.getAddress()) << ":0x"
               << Twine::utohexstr(Section.getAddress() + Section.getSize())
               << "\n");
  }

  if (opts::PrintSections) {
    BC->outs() << "BOLT-INFO: Sections from original binary:\n";
    BC->printSections(BC->outs());
  }

  return readUnwindInfo();
}

Error MachORewriteInstance::adjustCommandLineOptions() {
  constexpr StringLiteral Unsupported("is not supported for Mach-O files");
  SmallVector<UnsupportedOption> Rules = {
      {opts::Hugify.ArgStr, Unsupported, opts::Hugify},
      {opts::UseOldText.ArgStr, Unsupported, opts::UseOldText},
      {opts::StrictMode.ArgStr, Unsupported, opts::StrictMode},
      {opts::UpdateDebugSections.ArgStr, Unsupported,
       opts::UpdateDebugSections},
      {"frame-opt", Unsupported, opts::FrameOptimization != FOP_NONE},
      {opts::HotText.ArgStr, Unsupported, opts::HotText},
      {opts::HotData.ArgStr, Unsupported, opts::HotData},
      {"reorder-data", Unsupported, !opts::ReorderData.empty()},
      // The passes for memcpy look for a function of that name, and the
      // names of C functions have a prefix here. The stubs for the
      // functions of other images are not modeled as PLT entries.
      {"inline-memcpy", Unsupported, opts::StringOps},
      {"memcpy1-spec", Unsupported, !opts::SpecializeMemcpy1.empty()},
      {"plt", Unsupported, opts::PLT != PLTCall::OT_NONE},
  };
  // Reject the options of passes that do not run or do nothing here, including
  // an option that turns something off. The unwind information of a Mach-O file
  // cannot describe the frame of an inlined callee: with its options rejected,
  // the inliner does nothing.
  const auto &Options = cl::getRegisteredOptions();
  for (StringRef Name :
       {"inline-all", "inline-small-functions", "inline-ap", "force-inline",
        "skip-inline", "inline-limit", "inline-max-iters",
        "inline-small-functions-bytes", "inline-ignore-cfi",
        "inline-ignore-leaf-cfi", "trap-old-code", "use-gnu-stack",
        "enable-bat", "relax-with-clusters", "compact-code-model", "pad-funcs",
        "pad-funcs-before", "time-rewrite", "dump-dot-func"}) {
    auto It = Options.find(Name);
    Rules.push_back({Name, Unsupported,
                     It != Options.end() && It->second->getNumOccurrences()});
  }
  // The names above are a list, and only the inliner knows whether it would
  // run. Query it: an option of the inliner that the list does not have must
  // not turn the inliner on.
  Rules.push_back({"", "inlining is not supported for Mach-O files",
                   opts::inliningEnabled()});
  Rules.push_back({"w", Unsupported, !opts::SaveProfile.empty()});
  if (Error E = rejectUnsupportedOptions(Rules))
    return E;
  // A list of functions that cannot be read is not an empty list.
  for (const cl::opt<std::string> *Option :
       {&opts::FunctionNamesFile, &opts::FunctionNamesFileNR,
        &opts::SkipFunctionNamesFile, &opts::PrintOnlyFile}) {
    const std::string &File = Option->getValue();
    if (File.empty())
      continue;
    // What comes through a pipe can be read only once.
    sys::fs::file_status Status;
    std::error_code EC = sys::fs::status(File, Status);
    if (!EC && sys::fs::is_directory(Status))
      EC = std::make_error_code(std::errc::is_a_directory);
    if (!EC && sys::fs::is_regular_file(Status)) {
      Expected<sys::fs::file_t> Handle = sys::fs::openNativeFileForRead(File);
      if (Handle)
        sys::fs::closeFile(*Handle);
      else
        EC = errorToErrorCode(Handle.takeError());
    }
    if (EC)
      return createRejection("-" + Option->ArgStr + ": cannot read " + File +
                             ": " + EC.message());
  }
  if (Error E = rejectUnsupportedOptions(
          {{"align-functions", "has to be a power of two from 4 to 32768",
            !isPowerOf2_64(opts::AlignFunctions) || opts::AlignFunctions < 4 ||
                opts::AlignFunctions > 32768},
           {"block-alignment",
            "has to be a power of two that is not greater than 32768",
            !isPowerOf2_64(opts::BlockAlignment) ||
                opts::BlockAlignment > 32768},
           {"align-text",
            "has to be a power of two that is not greater than the page size",
            opts::AlignText.getNumOccurrences() &&
                (!isPowerOf2_64(opts::AlignText) || opts::AlignText > 0x4000)},
           {"indirect-call-promotion", Unsupported, opts::ICP != ICP_NONE},
           {"",
            "splitting functions into more than two fragments is not supported "
            "for Mach-O files",
            opts::SplitStrategy != opts::SplitFunctionsStrategy::Profile2 &&
                opts::SplitStrategy != opts::SplitFunctionsStrategy::Random2}}))
    return E;

  // Functions are emitted at new addresses. Without relocations, all that is
  // known about a reference from the code that stays in place is that it uses
  // the original address of its target.
  BC->setCodeMovementMode(CodeMovementMode::EntryRedirect);
  if (RuntimeLibrary *RT = BC->getRuntimeLibrary()) {
    if (Error E = RT->adjustCommandLineOptions(*BC))
      return createRejection(toString(std::move(E)));
    // This runtime dumps from loaded tables without a periodic watcher.
    if (Error E = rejectUnsupportedOptions({
            {opts::InstrumentationSleepTime.ArgStr, Unsupported,
             opts::InstrumentationSleepTime != 0},
            {opts::InstrumentationWaitForks.ArgStr, Unsupported,
             opts::InstrumentationWaitForks},
            {opts::InstrumentationNoCountersClear.ArgStr, Unsupported,
             opts::InstrumentationNoCountersClear},
            {opts::InstrumentationBinpath.ArgStr, Unsupported,
             !opts::InstrumentationBinpath.empty()},
        }))
      return E;
  }

  // The entry of the original code is redirected once output addresses are
  // known.
  opts::ForcePatch = false;

  if (opts::Lite.getNumOccurrences() == 0)
    opts::Lite = true;
  if (opts::Lite)
    BC->outs() << "BOLT-INFO: enabling lite mode\n";

  if (!opts::AlignText.getNumOccurrences())
    opts::AlignText = 64;
  if (opts::AlignText < opts::AlignFunctions)
    opts::AlignText = (unsigned)opts::AlignFunctions;

  // Mirror alignment-related command line options onto BinaryContext so passes
  // and the emitter can read them via BC instead of touching opts::*.
  BC->AlignText = opts::AlignText;
  BC->AlignFunctions = opts::AlignFunctions;
  BC->AlignBlocks = opts::AlignBlocks;
  BC->AlignBlocksMinSize = opts::AlignBlocksMinSize;
  BC->AlignBlocksThreshold = opts::AlignBlocksThreshold;
  BC->AlignFunctionsMaxBytes = opts::AlignFunctionsMaxBytes;
  BC->BlockAlignment = opts::BlockAlignment;
  BC->PreserveBlocksAlignment = opts::PreserveBlocksAlignment;
  BC->UseCompactAligner = opts::UseCompactAligner;
  BC->X86AlignBranchBoundaryHotOnly = opts::X86AlignBranchBoundaryHotOnly;
  return Error::success();
}

Error MachORewriteInstance::discoverFileObjects() {
  // A Mach-O symbol table does not mark functions and has no symbol sizes.
  // Derive the candidate function starts from the symbol table, the function
  // starts and the unwind table, subject to the filters below. Whether BOLT can
  // treat a candidate as a function is decided later.
  struct FunctionStart {
    BinarySection *Section{nullptr};
    std::vector<std::string> Names;
  };
  std::map<uint64_t, FunctionStart> Starts;

  auto addStart = [&](uint64_t Address) -> FunctionStart * {
    ErrorOr<BinarySection &> Section = BC->getSectionForAddress(Address);
    if (!Section || !Section->isText() || !Section->hasSectionRef())
      return nullptr;
    // Stubs are code that the linker created to reach other images.
    const uint32_t Type = InputFile->getSectionType(Section->getSectionRef()) &
                          MachO::SECTION_TYPE;
    if (Type != MachO::S_REGULAR)
      return nullptr;
    FunctionStart &Start = Starts[Address];
    Start.Section = &*Section;
    return &Start;
  };

  // The linker records the starts of the pieces of code that it can place on
  // their own (LC_FUNCTION_STARTS). If that list is not empty, a symbol at
  // another address is treated as a name for an address inside such a piece,
  // another entry of a function or data in it, unless the unwind table
  // describes the address as a function.
  DenseSet<uint64_t> LinkerStarts;
  for (uint64_t Offset : InputFile->getFunctionStarts())
    LinkerStarts.insert(ImageBase + Offset);

  std::vector<uint64_t> LocalLabels;
  // The names of symbols at addresses that the linker did not record. An
  // address that the unwind table describes as a function gets them.
  std::map<uint64_t, std::vector<std::string>> OtherNames;

  for (const object::SymbolRef &Symbol : InputFile->symbols()) {
    Expected<object::SymbolRef::Type> Type = Symbol.getType();
    if (!Type) {
      consumeError(Type.takeError());
      continue;
    }
    if (*Type != object::SymbolRef::ST_Function)
      continue;
    const uint64_t Address = cantFail(Symbol.getValue());
    Expected<StringRef> Name = Symbol.getName();
    if (!Name) {
      consumeError(Name.takeError());
      continue;
    }
    // The symbol for the header of the image is defined in the first section,
    // without being part of it.
    Expected<object::section_iterator> Section = Symbol.getSection();
    if (!Section) {
      consumeError(Section.takeError());
      continue;
    }
    if (*Section == InputFile->section_end() ||
        Address < (*Section)->getAddress() ||
        Address >= (*Section)->getAddress() + (*Section)->getSize())
      continue;
    if (Name->empty())
      continue;
    // Names that BOLT uses for symbols of its own.
    if (Name->starts_with("__BOLT_"))
      return createRejection("the input defines the symbol " + *Name +
                             ". Names that start with __BOLT_ are reserved");
    // A name that starts with ".L" is treated as a local label, as the
    // assemblers for other object formats name them: an address inside a
    // function.
    if (Name->starts_with(".L")) {
      LocalLabels.push_back(Address);
      continue;
    }
    const uint32_t Flags = cantFail(Symbol.getFlags());
    // Uniquify names of local symbols.
    std::string UniqueName = (Flags & object::SymbolRef::SF_Global)
                                 ? Name->str()
                                 : NR.uniquify(*Name);
    if (!LinkerStarts.empty() && !LinkerStarts.count(Address)) {
      OtherNames[Address].push_back(std::move(UniqueName));
      continue;
    }
    if (FunctionStart *Start = addStart(Address))
      Start->Names.push_back(std::move(UniqueName));
  }

  for (const uint64_t Address : LocalLabels)
    if (!Starts.count(Address))
      LinkerStarts.erase(Address);
  for (const uint64_t Address : LinkerStarts)
    addStart(Address);

  for (const CompactUnwindEntry &Entry : Unwind.getInputTable().entries()) {
    if (!Entry.Encoding)
      continue;
    FunctionStart *Start = addStart(Entry.Address);
    auto Names = OtherNames.find(Entry.Address);
    if (Start && Start->Names.empty() && Names != OtherNames.end())
      Start->Names = std::move(Names->second);
  }

  for (auto It = Starts.begin(), E = Starts.end(); It != E; ++It) {
    const uint64_t Address = It->first;
    FunctionStart &Start = It->second;
    uint64_t EndAddress = Start.Section->getEndAddress();
    auto Next = std::next(It);
    if (Next != E && Next->first < EndAddress)
      EndAddress = Next->first;

    // The code of a function can be followed by padding: zeros or no-ops.
    const StringRef Contents = Start.Section->getContents();
    const uint64_t Offset = Address - Start.Section->getAddress();
    uint64_t Size = EndAddress - Address;
    const ArrayRef<uint8_t> Code(
        reinterpret_cast<const uint8_t *>(Contents.data()) + Offset, Size);
    Size -= BC->getRawCodeHandler().getTrailingPadding(Code).Size;

    if (Start.Names.empty())
      Start.Names.push_back("__BOLT_FUNCat" + Twine::utohexstr(Address).str());
    BinaryFunction *Function = BC->createBinaryFunction(
        Start.Names.front(), *Start.Section, Address, Size);
    for (std::string &Name : drop_begin(Start.Names))
      Function->addAlternativeName(std::move(Name));
    Function->setMaxSize(EndAddress - Address);
  }

  // The entry point.
  for (const object::MachOObjectFile::LoadCommandInfo &LC :
       InputFile->load_commands())
    if (LC.C.cmd == MachO::LC_MAIN)
      BC->StartFunctionAddress =
          ImageBase + InputFile->getEntryPointCommand(LC).entryoff;
  return Error::success();
}

Error MachORewriteInstance::checkRuntimeMetadata() const {
  // BOLT updates what the system uses to find out about the code at an
  // address: the unwind table and the exception tables. Language runtimes
  // with tables of their own for this cannot run the code that BOLT emits.
  StringRef Metadata;
  for (const object::SectionRef &Section : InputFile->sections()) {
    Expected<StringRef> Name = Section.getName();
    if (!Name) {
      consumeError(Name.takeError());
      continue;
    }
    if (*Name == "__gopclntab" || *Name == "__go_buildinfo")
      Metadata = "tables of the Go runtime";
    else if (*Name == "__llvm_stackmaps")
      Metadata = "stack maps";
  }
  if (Metadata.empty()) {
    for (const object::SymbolRef &Symbol : InputFile->symbols()) {
      Expected<StringRef> Name = Symbol.getName();
      if (!Name) {
        consumeError(Name.takeError());
        continue;
      }
      if (*Name == "_caml_frametable")
        Metadata = "frame tables of the OCaml runtime";
    }
  }
  if (Metadata.empty())
    return Error::success();
  return createRejection("the input has " + Metadata +
                         ", which describe code by its address. BOLT cannot "
                         "update them");
}

void MachORewriteInstance::registerStubNames() {
  // The functions of the libraries of macOS that do not return: of the C
  // library, of the Objective-C runtime and of the Swift runtime.
  BC->getNoReturnAnalysis().setSystemNoReturnFunctions(
      {"abort", "exit", "_exit", "_Exit", "__assert_rtn", "__stack_chk_fail",
       "__chk_fail", "longjmp", "_longjmp", "siglongjmp", "pthread_exit",
       "objc_exception_throw", "objc_exception_rethrow", "objc_terminate",
       "swift_unexpectedError", "swift_deletedMethodError"});

  // The addresses in the stub sections at which a stub can be entered.
  CodeEvidence &Evidence = BC->getCodeEvidence();
  for (const BinarySection &Section : BC->textSections()) {
    if (!Section.hasSectionRef() ||
        (InputFile->getSectionType(Section.getSectionRef()) &
         MachO::SECTION_TYPE) != MachO::S_SYMBOL_STUBS)
      continue;
    for (uint64_t Address = Section.getAddress();
         Address < Section.getEndAddress(); Address += 4)
      if (isImportStub(Address))
        Evidence.addImportStub(Address);
  }

  DyldInfo.forEachImportStub([&](const MachODyldInfo::ImportStub &Stub) {
    if (Stub.IsSystemImport)
      Evidence.addSystemImport(Stub.Address);
    if (!Stub.Name)
      return;
    // The names of C functions have a prefix in a Mach-O file. A name can
    // have a stub in more than one section, or for more than one library:
    // the first one keeps the name.
    StringRef Name = *Stub.Name;
    Name.consume_front("_");
    const std::string StubName = (Name + "@PLT").str();
    if (BC->getBinaryDataByName(StubName))
      return;
    BC->registerNameAtAddress(StubName, Stub.Address, Stub.Size,
                              /*Alignment=*/4);
  });
}

bool MachORewriteInstance::isImportStub(uint64_t Address) const {
  ErrorOr<BinarySection &> Section = BC->getSectionForAddress(Address);
  if (!Section || !Section->isText() || !Section->hasSectionRef() ||
      (InputFile->getSectionType(Section->getSectionRef()) &
       MachO::SECTION_TYPE) != MachO::S_SYMBOL_STUBS)
    return false;
  return MachODyldInfo::isImportStubCode(Section->getContents(),
                                         Address - Section->getAddress());
}

MCPhysReg MachORewriteInstance::getSystemCallNumberReg() const {
  // The kernel takes the number of a system call in x16, the register with
  // the DWARF number 16.
  const std::optional<MCRegister> Reg =
      BC->MRI->getLLVMRegNum(16, /*isEH=*/false);
  assert(Reg && "arm64 has a register with this number");
  return *Reg;
}

Error MachORewriteInstance::disassembleFunctions() {
  const auto *FileBegin =
      reinterpret_cast<const uint8_t *>(InputFile->getData().data());

  for (auto &BFI : BC->getBinaryFunctions()) {
    BinaryFunction &Function = BFI.second;

    ErrorOr<ArrayRef<uint8_t>> FunctionData = Function.getData();
    if (!FunctionData || Function.getSize() == 0) {
      if (!Function.isIgnored())
        skipFunction(Function, SkipReason::NoInstructions);
      continue;
    }

    // Offset of the function in the file.
    Function.setFileOffset(FunctionData->begin() - FileBegin);

    // The code that stays in place needs no changes: it reaches a function
    // that is emitted through the original entry of that function.
    if (!shouldDisassemble(Function))
      continue;

    // A function with an indirect jump needs more than the compact
    // description and ordinary control-flow graph.
    const RawCodeHandler &Raw = BC->getRawCodeHandler();
    bool HasUnknownJump = false;
    for (uint64_t Off = 0; Off < Function.getSize(); Off += 4) {
      const uint32_t Word =
          support::endian::read32le(FunctionData->data() + Off);
      const auto Info = Raw.classify(Word);
      if (Info.Kind == RawCodeHandler::InstKind::IndirectBranch) {
        HasUnknownJump = true;
        break;
      }
    }
    if (HasUnknownJump) {
      skipFunction(Function, SkipReason::UnsupportedControlFlow);
      continue;
    }

    SmallVector<uint64_t, 16> ExceptionTableOffsets;
    if (!Unwind.isLSDASupported(Function, ExceptionTableOffsets)) {
      skipFunction(Function, SkipReason::UnsupportedExceptionTable);
      continue;
    }

    bool DisasmFailed = false;
    if (Error Fatal = handleErrors(Function.disassemble(),
                                   [&](std::unique_ptr<BOLTError> E) -> Error {
                                     DisasmFailed = true;
                                     if (E->isFatal())
                                       return Error(std::move(E));
                                     return Error::success();
                                   }))
      return Fatal;
    if (DisasmFailed || Function.isIgnored()) {
      skipFunction(Function, SkipReason::CannotDisassemble);
      continue;
    }
    if (llvm::any_of(ExceptionTableOffsets, [&](uint64_t Offset) {
          return !Function.getInstructionAtOffset(Offset);
        })) {
      skipFunction(Function, SkipReason::UnsupportedExceptionTable);
      continue;
    }

    if (opts::PrintAll || opts::PrintDisasm)
      Function.print(BC->outs(), "after disassembly");
  }

  BC->processInterproceduralReferences();
  BC->populateJumpTables();

  postProcessEntryPoints();

  for (auto &BFI : BC->getBinaryFunctions()) {
    BinaryFunction &Function = BFI.second;
    if (!shouldDisassemble(Function))
      continue;

    if (!Function.isSimple()) {
      skipFunction(Function, SkipReason::UnsupportedControlFlow);
      continue;
    }

    // Parse LSDA.
    if (Function.getLSDAAddress() != 0)
      readExceptionTable(Function);
  }
  return Error::success();
}

void MachORewriteInstance::buildFunctionsCFG() {
  ParallelUtilities::WorkFuncWithAllocTy WorkFun =
      [&](BinaryFunction &BF, MCPlusBuilder::AllocatorIdTy AllocId) {
        handleAllErrors(BF.buildCFG(AllocId), [&](const BOLTError &E) {
          if (!E.getMessage().empty())
            E.log(BC->errs());
          if (E.isFatal())
            exitWithError(*BC);
        });
      };

  buildCFGs(WorkFun, opts::PrintAll);
}

Error MachORewriteInstance::postProcessFunctions() {
  BC->TotalScore = 0;
  BC->SumExecutionCount = 0;
  for (auto &BFI : BC->getBinaryFunctions()) {
    BinaryFunction &Function = BFI.second;
    if (Function.empty())
      continue;

    Function.postProcessCFG();
    if (opts::PrintAll || opts::PrintCFG)
      Function.print(BC->outs(), "after building cfg");

    BC->TotalScore += Function.getFunctionScore();
    BC->SumExecutionCount += Function.getKnownExecutionCount();
  }
  // Only the plan of an unwind table that reuses entries reads the result.
  if (opts::MachOReuseUnwindEntries)
    FunctionsWithUnreachedCode = findFunctionsWithUnreachedCode();

  // Without relocations, BOLT cannot find every destination of an indirect
  // branch and all the data that refers to the code. A function is emitted only
  // if its control flow is complete. Its original code stays in place for
  // references that were not seen.
  for (auto &BFI : BC->getBinaryFunctions()) {
    BinaryFunction &Function = BFI.second;
    if (Function.isIgnored())
      continue;
    if (!Function.isSimple() || !Function.hasCFG() ||
        Function.hasUnknownControlFlow() || Function.hasJumpTables()) {
      skipFunction(Function, SkipReason::UnsupportedControlFlow);
      continue;
    }

    // A function with an instruction that signs or checks the return
    // address with the address of an instruction is skipped. The
    // instruction that checks has the address of the one that signed: as a
    // PC-relative distance, which is right wherever the image is loaded
    // but which BOLT does not update when it lays the code out again, or
    // in a register that would get the address in the input.
    if (llvm::any_of(Function, [&](const BinaryBasicBlock &BB) {
          return llvm::any_of(BB, [&](const MCInst &Inst) {
            return BC->MIB->usesPCForPAuth(Inst);
          });
        })) {
      skipFunction(Function, SkipReason::PAuthWithInstructionAddress);
      continue;
    }
  }

  // This uses the calls of the input, before calls are added below.
  confirmFunctionsWithoutUnwindInfo();

  for (auto &BFI : BC->getBinaryFunctions()) {
    BinaryFunction &Function = BFI.second;
    if (Function.isIgnored())
      continue;
    Expected<bool> HasEnd = addContinuation(Function);
    if (!HasEnd)
      return HasEnd.takeError();
    if (!*HasEnd)
      skipFunction(Function, SkipReason::NoEndOfFunction);
  }

  // This checks the functions that are left.
  checkSectionBounds();
  return Error::success();
}

uint64_t MachORewriteInstance::getDataSegmentCommandSize() const {
  // Instrumentation adds a segment for the counters and the data of the
  // runtime.
  return opts::Instrument ? MachOWriter::getSegmentCommandSize(DataSections)
                          : 0;
}

Expected<MachOWriter::LayoutPlan>
MachORewriteInstance::planLayout(unsigned CodeSections, uint64_t Table,
                                 uint64_t Islands) const {
  MachOWriter::LayoutRequest R;
  R.SegmentCommandBytes = MachOWriter::getSegmentCommandSize(CodeSections) +
                          getDataSegmentCommandSize();
  R.UnwindSize = Table;
  R.IslandBytes = Islands;
  R.AddSymbols = CodeSections != 0;
  R.NewSectionCount = CodeSections + (opts::Instrument ? DataSections : 0);
  auto P = Writer->planLayout(R);
  if (!P)
    return createRejection("cannot plan Mach-O layout", P.takeError());
  return *P;
}

std::string headerPadOption(const MachOWriter::LayoutPlan &Plan) {
  const uint64_t Pad = Plan.RequiredHeaderPad >= 2048
                           ? Plan.RequiredHeaderPad + HeaderReserve
                           : Plan.RequiredHeaderPad;
  return ("-Wl,-headerpad,0x" + Twine::utohexstr(Pad)).str();
}

/// The error for new code that fits only without a section header. \p Named
/// is the layout that has one.
static Error rejectSectionlessCode(const MachOWriter::LayoutPlan &Named) {
  const std::string Fix =
      Named.SectionOrdinalsFit
          ? "Link the input with " + headerPadOption(Named) + ", or pass"
          : "All 255 Mach-O section ordinals are in use. Pass";
  return createStringError(
      errc::no_space_on_device,
      "no room for the section header of the new code. " + Fix +
          " --macho-allow-sectionless to emit the code without a section or "
          "symbols; llvm-strip, llvm-objcopy and other section-based tools "
          "drop sectionless code without a diagnostic");
}

/// Only --macho-allow-sectionless lets the optimizer emit code without a
/// section header.
static bool allowsSectionlessCode() {
  return opts::MachOAllowSectionless && !opts::Instrument;
}

Expected<MachORewriteInstance::CodeSectionPlan>
MachORewriteInstance::planCodeSections(uint64_t UnwindInfoSize) {
  CodeSectionPlan Plan;
  const RawCodeHandler &RawCode = BC->getRawCodeHandler();
  const uint64_t IslandSize = RawCode.getRedirectLayout().IslandSize;
  for (const BinaryFunction *F : BC->getOutputBinaryFunctions())
    if (BC->shouldEmit(*F) && !F->isInjected() &&
        NewSegmentAddress >= F->getAddress() &&
        NewSegmentAddress - F->getAddress() >=
            RawCode.getBranchRange().Backward)
      Plan.IslandBytes += IslandSize;
  if (UnwindInfoSize <= UINT32_MAX)
    Plan.UnwindInfoSize = UnwindInfoSize;
  Expected<MachOWriter::LayoutPlan> NamedOrErr = planLayout(1);
  if (!NamedOrErr)
    return NamedOrErr.takeError();
  const MachOWriter::LayoutPlan &Named = *NamedOrErr;
  Expected<MachOWriter::LayoutPlan> BareOrErr = planLayout(0);
  if (!BareOrErr)
    return BareOrErr.takeError();
  const MachOWriter::LayoutPlan &Bare = *BareOrErr;
  const auto &Minimum = opts::Instrument ? Named : Bare;
  const uint64_t MinCommands =
      MachOWriter::getSegmentCommandSize(opts::Instrument ? 1 : 0) +
      getDataSegmentCommandSize();
  if (!Minimum.SectionOrdinalsFit) {
    // A segment without a section takes no section ordinal. The segments
    // of an instrumented image have sections.
    if (!opts::Instrument)
      return createStringError(errc::invalid_argument,
                               "internal error: no section ordinal for a new "
                               "segment that has no section");
    return createRejection(
        "Mach-O layout",
        createStringError(errc::not_supported,
                          "not enough Mach-O section ordinals for the "
                          "new segments (maximum 255 sections)"));
  }
  if (!Minimum.Fits) {
    Expected<MachOWriter::LayoutPlan> All =
        planLayout(1, Plan.UnwindInfoSize.value_or(0), Plan.IslandBytes);
    if (!All)
      return All.takeError();
    return createRejection(
        "Mach-O layout",
        createStringError(
            errc::no_space_on_device,
            (opts::Instrument
                 ? Twine("not enough room for the __BOLT and __BOLT_DATA "
                         "segment commands: ")
                 : Twine("no room for the load command of a new segment: ")) +
                Twine(Minimum.LoadCommandSpace) + " bytes are free, " +
                Twine(MinCommands) + " are required. Link the input with " +
                headerPadOption(*All)));
  }
  // The new code gets a section if the load commands have room for its
  // header. Only --macho-allow-sectionless lets the optimizer do without
  // one, and only if they have none: the 80 bytes of the header are not
  // traded for more functions. Islands are optional and get the space left
  // by the table.
  CodeSections = Named.Fits;
  Plan.UnwindCapacity =
      CodeSections ? Named.UnwindCapacity : Bare.UnwindCapacity;
  return Plan;
}

Error MachORewriteInstance::requireCodeSection(
    const CodeSectionPlan &Plan) const {
  if (CodeSections || allowsSectionlessCode() ||
      llvm::none_of(BC->getOutputBinaryFunctions(),
                    [&](const BinaryFunction *Function) {
                      return BC->shouldEmit(*Function);
                    }))
    return Error::success();
  Expected<MachOWriter::LayoutPlan> Named =
      planLayout(1, Plan.UnwindInfoSize.value_or(0), Plan.IslandBytes);
  if (!Named)
    return Named.takeError();
  return createRejection("Mach-O layout", rejectSectionlessCode(*Named));
}

uint64_t MachORewriteInstance::getMaxFrontBytes() const {
  return BC->getRawCodeHandler().getRedirectLayout().LandingSize *
             (BC->getOutputBinaryFunctions().size() + 1) +
         (opts::Instrument ? reservedHookBytes() : 0) + BC->AlignText;
}

bool MachORewriteInstance::canEmitCode() const {
  return CodeSections || allowsSectionlessCode();
}

Expected<std::optional<std::string>>
MachORewriteInstance::getHeaderPadForAll(const CodeSectionPlan &Plan) const {
  if (!Plan.UnwindInfoSize)
    return std::nullopt;
  Expected<MachOWriter::LayoutPlan> All =
      planLayout(CodeSections, *Plan.UnwindInfoSize, Plan.IslandBytes);
  if (!All)
    return All.takeError();
  if (!All->SectionOrdinalsFit)
    return std::nullopt;
  return headerPadOption(*All);
}

class MachORewriteInstance::SelectOutputFunctions final
    : public BinaryFunctionPass {
  MachORewriteInstance &RI;

public:
  explicit SelectOutputFunctions(MachORewriteInstance &RI)
      : BinaryFunctionPass(false), RI(RI) {}

  const char *getName() const override { return "finalize-emitted-functions"; }

  Error runOnFunctions(BinaryContext &BC) override {
    RI.checkFarBranches();
    Error E = RI.limitUnwindInfo();
    if (!E)
      E = RI.prepareLandingAreas();
    // The pass manager prints the statistics of a pass before it returns the
    // error of the pass: a rejection terminates llvm-bolt here. The pass
    // manager checks that functions were only removed from the output.
    return exitOnRejection(BC, std::move(E));
  }
};

Error MachORewriteInstance::runOptimizationPasses() {
  if (opts::Instrument)
    for (const auto &BFI : BC->getBinaryFunctions())
      NumFunctionsToInstrument += BC->shouldEmit(BFI.second);
  // An error of a pass that is not fatal is printed, and the run continues.
  return handleErrors(BinaryFunctionPassManager::runAllPasses(
                          *BC, std::make_unique<SelectOutputFunctions>(*this),
                          &FarStubsAreSafe),
                      [&](std::unique_ptr<BOLTError> E) -> Error {
                        if (E->isFatal())
                          return Error(std::move(E));
                        if (!E->getMessage().empty())
                          E->log(BC->errs());
                        return Error::success();
                      });
}

/// Return true if \p Section is a note for the tools that read an ELF file.
static bool isELFNote(const BinarySection &Section) {
  return Section.isNote() || Section.getName().starts_with(".note.");
}

Expected<uint64_t>
MachORewriteInstance::countLandingSlots(ArrayRef<BinarySection *> TextSections,
                                        uint64_t Address) const {
  // Plan against the primary fragments' actual ELF section sizes. Small
  // images do not reserve any landing space. A second bank before a large
  // code region covers early copies that a trailing B cannot reach.
  const uint64_t BranchReach =
      BC->getRawCodeHandler().getBranchRange().Backward;
  const uint64_t IslandSize =
      BC->getRawCodeHandler().getRedirectLayout().IslandSize;
  uint64_t Probe = Address;
  DenseMap<const BinarySection *, uint64_t> SectionEnds;
  for (const BinarySection *S : TextSections) {
    Probe = alignTo(Probe, S->getAlignment()) + S->getOutputSize();
    SectionEnds[S] = Probe;
  }
  uint64_t Slots = 0;
  for (const auto &BFI : BC->getBinaryFunctions()) {
    const BinaryFunction &F = BFI.second;
    if (!F.isEmitted() || Probe <= F.getAddress() ||
        Probe - F.getAddress() <= BranchReach)
      continue;
    auto Sec = F.getCodeSection();
    if (!Sec)
      continue;
    uint64_t End = SectionEnds.lookup(&*Sec);
    if (End > F.getAddress() && End - F.getAddress() > BranchReach)
      ++Slots;
  }
  if (Slots) {
    uint64_t Limit = 0;
    if (Unwind.hasInputTable()) {
      Expected<MachOWriter::LayoutPlan> Named = planLayout(1);
      if (!Named)
        return Named.takeError();
      Limit = Named->Islands.Size / IslandSize;
    }
    Slots = std::min(Slots, Limit);
  }
  return Slots;
}

Error MachORewriteInstance::mapFileSections(
    BOLTLinker::SectionMapper MapSection) {
  BC->deregisterUnusedSections();

  // Map code first so read-only data cannot split the instruction range.
  uint64_t Address = BC->LayoutStartAddress;
  auto mapSection = [&](BinarySection &Section) {
    Address = alignTo(Address, Section.getAlignment());
    LLVM_DEBUG(dbgs() << "BOLT: mapping " << Section.getName() << " to 0x"
                      << Twine::utohexstr(Address) << '\n');
    Section.setOutputAddress(Address);
    MapSection(Section, Address);
    Address += Section.getOutputSize();
  };

  std::vector<BinarySection *> TextSections;
  for (BinarySection &Section : BC->textSections())
    if (Section.hasValidSectionID() && !Section.hasSectionRef())
      TextSections.push_back(&Section);
  llvm::stable_sort(
      TextSections, [&](const BinarySection *A, const BinarySection *B) {
        return BC->compareSectionNames(A->getName(), B->getName());
      });
  Expected<uint64_t> Slots = countLandingSlots(TextSections, Address);
  if (!Slots)
    return Slots.takeError();
  for (BinarySection *Section : TextSections)
    mapSection(*Section);
  if (*Slots) {
    const uint64_t LandingSize =
        BC->getRawCodeHandler().getRedirectLayout().LandingSize;
    Address = alignTo<4>(Address);
    LandingAreas.emplace_back(Address, *Slots * LandingSize);
    Address += *Slots * LandingSize;
  }
  if (opts::Instrument) {
    Expected<uint64_t> HooksEnd = reserveInstrumentationHooks(Address);
    if (!HooksEnd)
      return HooksEnd.takeError();
    Address = *HooksEnd;
  }
  NewCodeEndAddress = Address;

  SmallVector<BinarySection *> Writable;
  for (BinarySection &Section : BC->allocatableSections()) {
    if (Section.isLinkOnly() || !Section.hasValidSectionID() ||
        Section.hasSectionRef() || Section.isText())
      continue;
    if (isELFNote(Section))
      continue;
    if (Section.isWritable()) {
      if (opts::Instrument) {
        Writable.push_back(&Section);
        continue;
      }
      return createRejection("cannot place writable section " +
                             Section.getName() + " into a Mach-O file");
    }
    mapSection(Section);
  }
  NewSegmentEndAddress = Address;
  if (opts::Instrument) {
    Address = alignTo(Address, Writer->getPageSize());
    DataSegmentAddress = Address;
    llvm::stable_sort(Writable,
                      [](const BinarySection *A, const BinarySection *B) {
                        return A->isBSS() < B->isBSS();
                      });
    for (BinarySection *S : Writable)
      mapSection(*S);
    DataSegmentEndAddress = Address;
  }
  return Error::success();
}

Error MachORewriteInstance::emitAndLink() {
  SmallString<0> ObjectBuffer;
  raw_svector_ostream OS(ObjectBuffer);

  // Implicitly MCObjectStreamer takes ownership of MCAsmBackend (MAB)
  // and MCCodeEmitter (MCE). ~MCObjectStreamer() will delete these
  // two instances.
  std::unique_ptr<MCStreamer> Streamer = BC->createStreamer(OS);

  emitBinaryContext(*Streamer, *BC, getOrgSecPrefix());
  Streamer->finish();
  if (Streamer->getContext().hadError())
    return createRejection("Emission failed.");

  if (opts::KeepTmp)
    saveObject(ObjectBuffer);

  // Get output object as ObjectFile.
  std::unique_ptr<MemoryBuffer> ObjectMemBuffer =
      MemoryBuffer::getMemBuffer(ObjectBuffer, "in-memory object file", false);

  auto Concrete = createLinker();
  // The linker calls this in the middle of the link, which fails with its
  // rejection.
  auto Mapper = [this](BOLTLinker::SectionMapper MapSection) {
    return mapFileSections(std::move(MapSection));
  };
  if (Error E = opts::Instrument
                    ? linkInstrumentationRuntime(
                          *Concrete, ObjectMemBuffer->getMemBufferRef(), Mapper)
                    : rejectFailedLink(Concrete->linkObject(
                          ObjectMemBuffer->getMemBufferRef(), Mapper)))
    return E;
  Linker = std::move(Concrete);

  // Update output addresses based on the new section map and layout.
  updateOutputValues(*Linker);
  return Error::success();
}

Error MachORewriteInstance::createNewSegments(MachOWriter::Segment &Code,
                                              MachOWriter::Segment &Data) {
  // The contents of the new segment.
  Code.Name = getBOLTSegmentName().str();
  Code.Address = NewSegmentAddress;
  Code.Prot = MachO::VM_PROT_READ | MachO::VM_PROT_EXECUTE;
  Code.Contents.resize(NewSegmentEndAddress - NewSegmentAddress);
  Code.VMSize = Code.Contents.size();
  if (opts::Instrument) {
    Data.Name = "__BOLT_DATA";
    Data.Address = DataSegmentAddress;
    Data.Prot = MachO::VM_PROT_READ | MachO::VM_PROT_WRITE;
    Data.VMSize = DataSegmentEndAddress - DataSegmentAddress;
  }
  for (BinarySection &Section : BC->allocatableSections()) {
    if (Section.isLinkOnly() || !Section.hasValidSectionID() ||
        Section.hasSectionRef() || !Section.getOutputSize() ||
        isELFNote(Section))
      continue;
    auto &Dest = Section.isWritable() ? Data : Code;
    uint64_t Offset = Section.getOutputAddress() - Dest.Address;
    if (Offset > Dest.VMSize || Section.getOutputSize() > Dest.VMSize - Offset)
      return createStringError(
          errc::invalid_argument,
          "internal error: unmapped Mach-O output section " +
              Section.getName());
    StringRef Bytes = Section.getOutputContents();
    if (Bytes.size() != Section.getOutputSize())
      return createStringError(errc::invalid_argument,
                               "internal error: inconsistent linked size for " +
                                   Section.getName());
    if (Section.isWritable()) {
      // Uninitialized trailing counters and runtime BSS need VM space but no
      // file bytes. Keep zero gaps before initialized bytes at their linked VA.
      Bytes = Bytes.rtrim('\0');
      if (Bytes.empty())
        continue;
      if (Dest.Contents.size() < Offset + Bytes.size())
        Dest.Contents.resize(Offset + Bytes.size());
    }
    memcpy(Dest.Contents.data() + Offset, Bytes.data(), Bytes.size());
  }
  return Error::success();
}

Error MachORewriteInstance::chooseCodeSections(uint64_t NumEmitted,
                                               uint64_t UnwindInfoSize) {
  // Recheck with the actual table before committing to a section and symbols.
  Expected<MachOWriter::LayoutPlan> NamedOrErr = planLayout(1, UnwindInfoSize);
  if (!NamedOrErr)
    return NamedOrErr.takeError();
  const MachOWriter::LayoutPlan &Named = *NamedOrErr;
  CodeSections = NewCodeEndAddress != NewSegmentAddress && Named.Fits;
  const bool HasSymbols = CodeSections != 0;
  if (opts::Instrument && !Named.SectionOrdinalsFit)
    return createStringError(
        errc::not_supported,
        "not enough Mach-O section ordinals for the instrumentation segments");
  // Linked addresses can exceed the estimates used to select input rows for
  // reuse. A shared row was budgeted away only if every function it covers
  // was expected to be dead. Prefer an allowed layout that keeps the row.
  if (NumEmitted && !HasSymbols && Unwind.reusesDeadEntries()) {
    Expected<MachOWriter::LayoutPlan> WithoutTable = planLayout(1);
    if (!WithoutTable)
      return WithoutTable.takeError();
    bool HasTableRoom = !WithoutTable->Fits;
    if (!HasTableRoom && allowsSectionlessCode()) {
      Expected<MachOWriter::LayoutPlan> Bare = planLayout(0, UnwindInfoSize);
      if (!Bare)
        return Bare.takeError();
      HasTableRoom = Bare->Fits;
    }
    if (!HasTableRoom)
      if (const uint64_t NumFunctions = Unwind.countLiveCodeWithoutEntry())
        return createRejection(
            "the new code is larger than the bound that the unwind table was "
            "planned with: no direct branch reaches the new code of " +
            Twine(NumFunctions) +
            " functions from their entries, and the table has no room for "
            "the entries of their original code, which it was to reuse. "
            "Link the input with " +
            headerPadOption(Named) +
            " for the linked table, or pass --macho-reuse-unwind-entries=0 "
            "for a table that keeps the entries of all original code and "
            "has room for the new code of fewer functions");
  }
  if (opts::Instrument && !HasSymbols)
    return createStringError(
        errc::no_space_on_device,
        "Mach-O instrumentation requires section headers for __BOLT and "
        "__BOLT_DATA and room for the unwind table. Link the input with " +
            headerPadOption(Named));
  // Beyond these cases, the estimate of the table has the entries of the
  // table: the same functions in the same order. No input is known for
  // which the table then needs more room than its estimate; none has a
  // test.
  if (NumEmitted && !HasSymbols && !opts::MachOAllowSectionless)
    return createStringError(
        errc::invalid_argument,
        "internal error: the unwind table of the new code has " +
            Twine(UnwindInfoSize) + " bytes, and its estimate fit into " +
            Twine(Named.UnwindCapacity));
  if (!HasSymbols && NumEmitted) {
    BC->outs() << "BOLT-INFO: the new code has no section or symbols. ";
    if (Named.SectionOrdinalsFit)
      BC->outs() << "Link the input with " << headerPadOption(Named)
                 << " to fit a code section. ";
    else
      BC->outs() << "All 255 Mach-O section ordinals are in use. ";
    BC->outs() << "Section-based strip and edit tools cannot preserve "
                  "sectionless code\n";
  }
  return Error::success();
}

void MachORewriteInstance::addCodeSections(MachOWriter::Segment &Code) const {
  if (!CodeSections)
    return;
  // One section for all of the segment, or one for the code and one for the
  // read-only data after it, which are exception tables.
  const uint64_t TextEndAddress =
      CodeSections == 2 ? NewCodeEndAddress : NewSegmentEndAddress;
  MachOWriter::Section Text;
  Text.Name = "__text";
  Text.Address = NewSegmentAddress;
  Text.Size = TextEndAddress - NewSegmentAddress;
  Text.Align = 2;
  Text.Flags = MachO::S_REGULAR | MachO::S_ATTR_SOME_INSTRUCTIONS;
  if (TextEndAddress == NewCodeEndAddress)
    Text.Flags |= MachO::S_ATTR_PURE_INSTRUCTIONS;
  Code.Sections.push_back(Text);
  if (CodeSections == 2)
    Code.Sections.push_back({"__gcc_except_tab", NewCodeEndAddress,
                             NewSegmentEndAddress - NewCodeEndAddress, 2,
                             MachO::S_REGULAR});
}

Error MachORewriteInstance::finalizeLinkedCode() {
  uint64_t NumEmitted = 0;
  for (const BinaryFunction *Function : BC->getAllBinaryFunctions())
    NumEmitted += Function->isEmitted();
  if (NumEmitted == 0)
    BC->errs() << "BOLT-WARNING: no functions were emitted: the output runs "
                  "the code of the input\n";

  MachOWriter::Segment Code;
  MachOWriter::Segment Data;
  if (Error E = createNewSegments(Code, Data))
    return E;
  if (opts::Instrument)
    if (Error E = installInstrumentationHooks(Code, Data))
      return E;

  std::string BaseTable;
  if (NumEmitted && Unwind.hasInputTable() &&
      (!KeepsInputUnwindInfo || !HookUnwind.empty())) {
    Expected<std::string> Table = buildLinkedUnwindInfo();
    if (!Table)
      return Table.takeError();
    BaseTable = std::move(*Table);
  }
  if (Error E = chooseCodeSections(NumEmitted, BaseTable.size()))
    return E;

  uint64_t NumRedirected = 0;
  if (NumEmitted || opts::Instrument) {
    if (Error E =
            redirectEntries(Code.Contents, std::move(BaseTable), NumRedirected))
      return E;
    addCodeSections(Code);
    // The exception tables have a section of their own.
    Writer->setMatchImageOffset(CodeSections == 2);
    NewSegments.push_back(std::move(Code));
    if (opts::Instrument)
      NewSegments.push_back(std::move(Data));
  }

  BC->outs() << "BOLT-INFO: " << NumEmitted << " functions were emitted, "
             << NumRedirected << " of them are redirected from their "
             << "original code\n";
  return Error::success();
}

void MachORewriteInstance::registerNewCode() {
  // The code has symbols if it has a section.
  const bool HasSymbols = CodeSections != 0;
  for (BinaryFunction *Function : BC->getAllBinaryFunctions()) {
    if (!Function->isEmitted() || Function->isInjected())
      continue;
    for (const FunctionFragment &FF : Function->getLayout().fragments()) {
      const bool IsMain = FF.isMainFragment();
      const uint64_t Address =
          IsMain ? Function->getOutputAddress() : FF.getAddress();
      const uint64_t Size =
          IsMain ? Function->getOutputSize() : FF.getImageSize();
      if (!Size)
        continue;
      Writer->addFunctionStart(Address);
      if (!HasSymbols)
        continue;
      // The new code of a function has the name of the function.
      const StringRef Name = NameResolver::restore(
          Function->getSymbol(FF.getFragmentNum())->getName());
      Writer->addSymbol(Name, Address);
    }
  }
}

Error MachORewriteInstance::rewriteFile() {
  if (opts::Instrument)
    registerInstrumentationHooks();
  registerNewCode();
  for (MachOWriter::Segment &Segment : NewSegments)
    Writer->addSegment(std::move(Segment));

  // The kernel caches code signatures by vnode. Replace the destination
  // with a new vnode, but only after the complete signed image is on disk.
  SmallString<128> TempPath;
  int FD;
  if (std::error_code EC = sys::fs::createUniqueFile(
          opts::OutputFilename + ".tmp-%%%%%%", FD, TempPath, sys::fs::OF_None,
          sys::fs::owner_read | sys::fs::owner_write))
    return createFileError(opts::OutputFilename, EC);
  ToolOutputFile Out(TempPath, FD);
  Error E = Writer->write(Out.os());
  Out.os().close();
  if (std::error_code EC = Out.os().error()) {
    Out.os().clear_error();
    return joinErrors(std::move(E), createFileError(opts::OutputFilename, EC));
  }
  if (E)
    return E;
  if (std::error_code EC = sys::fs::setPermissions(
          TempPath, static_cast<sys::fs::perms>(sys::fs::perms::all_all &
                                                ~sys::fs::getUmask())))
    return createFileError(opts::OutputFilename, EC);
  if (std::error_code EC = sys::fs::rename(TempPath, opts::OutputFilename))
    return createFileError(opts::OutputFilename, EC);
  Out.keep();
  for (const std::string &Note : Writer->getNotes())
    BC->outs() << "BOLT-INFO: " << Note << '\n';
  return Error::success();
}

void MachORewriteInstance::printStatistics() const {
  uint64_t NumFunctions = 0;
  uint64_t CodeSize = 0;
  uint64_t NumEmitted = 0;
  uint64_t EmittedSize = 0;
  for (const auto &BFI : BC->getBinaryFunctions()) {
    const BinaryFunction &Function = BFI.second;
    ++NumFunctions;
    CodeSize += Function.getSize();
    if (Function.isEmitted()) {
      ++NumEmitted;
      EmittedSize += Function.getSize();
    }
  }
  if (!NumFunctions)
    return;
  BC->outs() << "BOLT-INFO: " << NumEmitted << " out of " << NumFunctions
             << " functions ("
             << format("%.1f",
                       100.0 * EmittedSize / std::max<uint64_t>(CodeSize, 1))
             << "% of the code) were optimized\n";
  Skipped.print(BC->outs(), CodeSize);
  const uint64_t NumExplained = NumEmitted + Skipped.getNumFunctions();
  if (NumExplained < NumFunctions)
    BC->outs() << "BOLT-INFO:   " << NumFunctions - NumExplained
               << " functions are skipped: not emitted by a pass\n";

  const uint64_t NoUnwindInfoSize =
      Skipped.get(SkipReason::NoUnwindInfoNoCall).Size;
  if (NoUnwindInfoSize * 100 >= CodeSize)
    BC->outs() << "BOLT-INFO: functions without unwind information are "
                  "skipped unless they are the entry point of the program or "
                  "are called directly, from a function that is not skipped "
                  "when BOLT examines the calls or from a function found this "
                  "way. Code that is compiled with unwind tables does "
                  "not have this limit. If the code sections of the input "
                  "have no data that the program reads, "
                  "--macho-no-unwind-functions=all lets BOLT emit them\n";
}

Error MachORewriteInstance::run() { return exitOnRejection(*BC, runSteps()); }

Error MachORewriteInstance::runSteps() {
  BC->outs() << "BOLT-INFO: Target architecture: "
             << Triple::getArchTypeName(
                    (llvm::Triple::ArchType)InputFile->getArch())
             << "\n";

  if (Error E = discoverStorage())
    return E;
  if (Error E = planInstrumentation())
    return E;

  if (Error E = readSpecialSections())
    return E;

  // The code that instrumentation runs first needs an entry of the unwind
  // table.
  if (opts::Instrument && !Unwind.hasInputTable())
    return createStringError(
        errc::not_supported,
        "Mach-O instrumentation needs __TEXT,__unwind_info to describe the "
        "startup routine");

  if (Error E = adjustCommandLineOptions())
    return E;

  selectFunctionsToPrint();

  if (Error E = discoverFileObjects())
    return E;
  registerStubNames();

  if (Error E = checkRuntimeMetadata())
    return E;

  if (Error E = preprocessProfileData())
    return E;

  if (Error E = collectCodeReferences())
    return E;
  if (Error E = selectFunctionsToProcess())
    return E;

  if (Error E = disassembleFunctions())
    return E;

  if (Error E = processProfileDataPreCFG())
    return E;

  buildFunctionsCFG();

  if (Error E = processProfileData())
    return E;

  if (Error E = postProcessFunctions())
    return E;

  if (Error E = runOptimizationPasses())
    return E;

  if (Error E = emitAndLink())
    return E;

  printStatistics();

  if (Error E = finalizeLinkedCode())
    return E;

  if (opts::OutputFilename == "/dev/null") {
    BC->outs() << "BOLT-INFO: skipping writing final binary to disk\n";
    return Error::success();
  }

  return rewriteFile();
}

} // namespace bolt
} // namespace llvm
