//===- bolt/Rewrite/MachORewriteInstance.cpp - MachO rewriter -------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Reads linked arm64 Mach-O images for inspection.
//
//===----------------------------------------------------------------------===//

#include "bolt/Rewrite/MachORewriteInstance.h"
#include "MachORewriteInternal.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Core/MCPlusBuilder.h"
#include "bolt/Passes/BinaryPasses.h"
#include "bolt/Passes/PLTCall.h"
#include "bolt/Profile/ProfileReaderBase.h"
#include "bolt/Rewrite/MachOWriter.h"
#include "bolt/Rewrite/RewriteInstance.h"
#include "bolt/Utils/CommandLineOpts.h"
#include "bolt/Utils/Utils.h"
#include "llvm/BinaryFormat/MachO.h"
#include "llvm/Object/MachO.h"
#include "llvm/Support/Errc.h"
#include "llvm/Support/FileSystem.h"
#include <map>
#include <memory>

namespace opts {

using namespace llvm;
extern cl::opt<bolt::FrameOptimizationType> FrameOptimization;
extern cl::opt<bolt::IndirectCallPromotionType> ICP;
extern cl::opt<bolt::PLTCall::OptType> PLT;
extern cl::opt<std::string> PrintOnlyFile;
extern cl::opt<bool> Lite;
extern cl::opt<bool> PrintAll;
extern cl::opt<bool> PrintCFG;
extern cl::opt<bool> PrintDisasm;
extern cl::opt<std::string> SaveProfile;
// The check that the inliner makes before it does anything.
extern bool inliningEnabled();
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
  BC->initializeRelocationHandler(
      createRelocationHandler(BC->TheTriple->getArch()));
  BC->initializeRawCodeHandler(createRawCodeHandler(BC->TheTriple->getArch()));
  BC->initializeTarget(std::unique_ptr<MCPlusBuilder>(
      createMCPlusBuilder(BC->TheTriple->getArch(), BC->MIA.get(),
                          BC->MII.get(), BC->MRI.get(), BC->STI.get())));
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

  ImageBase = Writer->getImageBase();
  NewSegmentAddress = Writer->getNewSegmentAddress();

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

  if (Error E = Unwind.read(*BC, ImageBase))
    return createRejection(toString(std::move(E)));
  return Error::success();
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
  if (opts::Lite.getNumOccurrences() == 0)
    opts::Lite = true;
  if (opts::Lite)
    BC->outs() << "BOLT-INFO: enabling lite mode\n";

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

void MachORewriteInstance::postProcessFunctions() {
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
  // Without relocations, BOLT cannot find every destination of an indirect
  // branch and all the data that refers to the code. A function is emitted only
  // if its control flow is complete. Its original code stays in place for
  // references that were not seen.
  for (auto &BFI : BC->getBinaryFunctions()) {
    BinaryFunction &Function = BFI.second;
    if (Function.isIgnored())
      continue;
    if (!Function.isSimple() || !Function.hasCFG()) {
      skipFunction(Function, SkipReason::UnsupportedControlFlow);
      continue;
    }
  }
}

Error MachORewriteInstance::run() { return exitOnRejection(*BC, runSteps()); }

Error MachORewriteInstance::runSteps() {
  BC->outs() << "BOLT-INFO: Target architecture: "
             << Triple::getArchTypeName(
                    (llvm::Triple::ArchType)InputFile->getArch())
             << "\n";

  if (Error E = discoverStorage())
    return E;
  if (Error E = readSpecialSections())
    return E;

  if (Error E = adjustCommandLineOptions())
    return E;

  selectFunctionsToPrint();

  if (Error E = discoverFileObjects())
    return E;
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

  postProcessFunctions();
  checkSectionBounds();

  uint64_t TotalSize = 0;
  for (const auto &BFI : BC->getBinaryFunctions())
    TotalSize += BFI.second.getSize();
  Skipped.print(BC->outs(), TotalSize);
  if (opts::Instrument || opts::OutputFilename != "/dev/null")
    return createRejection("arm64 Mach-O rewriting is not supported; use "
                           "-v=2 -o /dev/null to inspect the input");
  BC->outs() << "BOLT-INFO: skipping writing final binary to disk\n";
  return Error::success();
}

} // namespace bolt
} // namespace llvm
