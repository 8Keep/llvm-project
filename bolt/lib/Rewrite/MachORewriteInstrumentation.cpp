//===- bolt/Rewrite/MachORewriteInstrumentation.cpp - MachO profiling -----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file implements the parts of MachORewriteInstance that are only for
// instrumentation: the options and their requirements on the image, the plan
// for what makes the runtime write the profile, the link with the runtime
// library, and the code that calls the library: its addresses, the room for it
// in the new segment, the entries of the input that are redirected to it, its
// contents, and its symbols.
//
//===----------------------------------------------------------------------===//

#include "MachORewriteInstrumentation.h"
#include "MachOInstrumentationHooks.h"
#include "MachOInstrumentationLinker.h"
#include "MachORewriteInternal.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Core/MCPlusBuilder.h"
#include "bolt/Rewrite/MachORewriteInstance.h"
#include "bolt/RuntimeLibs/InstrumentationRuntimeLibrary.h"
#include "bolt/Utils/CommandLineOpts.h"
#include "llvm/BinaryFormat/MachO.h"
#include "llvm/Object/Archive.h"
#include "llvm/Object/MachO.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/Errc.h"
#include "llvm/Support/MemoryBuffer.h"

namespace opts {

using namespace llvm;
extern cl::opt<bool> InstrumentationFileAppendPID;

cl::opt<bool> MachOInstrumentPosixExit(
    "macho-instrument-posix-exit",
    cl::desc(
        "dump the Mach-O instrumentation profile before the executable's "
        "verified POSIX _exit stub; do not use if the stub can run in a "
        "signal handler or a vfork child before exec. Use "
        "--instrumentation-file-append-pid for separate fork-child profiles"),
    cl::init(false), cl::cat(BoltInstrCategory));

cl::opt<bool> MachOInstrumentPartial(
    "macho-instrument-partial",
    cl::desc(
        "instrument an arm64 Mach-O file although the file has no room for "
        "the new code of all functions or for the redirection of all their "
        "entries: execution of the other functions, and of original code "
        "that is entered through the other entries, is not counted. Without "
        "this option BOLT stops and says how to link the input for that room"),
    cl::init(false), cl::cat(BoltInstrCategory));

} // namespace opts

namespace llvm {
namespace bolt {

void MachORewriteInstance::setInstrumentationRuntime() {
  InstrumentationRuntimeABI ABI;
  ABI.Layout = InstrumentationRuntimeABI::Kind::Loaded;
  ABI.SlideWord = "__bolt_instr_linktime_address";
  ABI.ArchiveName = "libbolt_rt_instr_osx.a";
  BC->setRuntimeLibrary(std::make_unique<InstrumentationRuntimeLibrary>(ABI));
}

Error MachORewriteInstance::planInstrumentation() {
  if (opts::MachOInstrumentPosixExit && !opts::Instrument)
    return createStringError(
        errc::invalid_argument,
        "--macho-instrument-posix-exit requires --instrument");
  if (opts::MachOInstrumentPartial && !opts::Instrument)
    return createStringError(
        errc::invalid_argument,
        "--macho-instrument-partial requires --instrument");
  if (opts::MachOAllowSectionless && opts::Instrument)
    return createStringError(
        errc::invalid_argument,
        "--macho-allow-sectionless is not supported with --instrument: Mach-O "
        "instrumentation requires section headers for __BOLT and __BOLT_DATA");
  if (opts::Instrument) {
    if (InputFile->getHeader().filetype != MachO::MH_EXECUTE)
      return createStringError(
          errc::not_supported,
          "Mach-O instrumentation requires an executable with LC_MAIN; dylibs "
          "and bundles are not supported");
    for (const auto &LC : InputFile->load_commands())
      if (LC.C.cmd == MachO::LC_MAIN)
        BC->StartFunctionAddress =
            ImageBase + InputFile->getEntryPointCommand(LC).entryoff;
    if (!BC->StartFunctionAddress)
      return createStringError(errc::not_supported,
                               "Mach-O instrumentation requires LC_MAIN");
    ExitHooks = std::make_unique<macho_hooks::ExitHookPlan>(
        macho_hooks::planExitHook(*InputFile, opts::MachOInstrumentPosixExit));
    // Nothing of a program runs after _Exit().
    for (const object::SymbolRef &Symbol : InputFile->symbols()) {
      Expected<uint32_t> Flags = Symbol.getFlags();
      Expected<StringRef> Name = Symbol.getName();
      if (!Flags || !Name) {
        if (!Flags)
          consumeError(Flags.takeError());
        if (!Name)
          consumeError(Name.takeError());
        continue;
      }
      if (!(*Flags & object::SymbolRef::SF_Undefined) || *Name != "__Exit")
        continue;
      BC->errs() << "BOLT-WARNING: Mach-O instrumentation: the image imports "
                    "_Exit(); a program that ends through it writes no "
                    "profile\n";
      break;
    }
  }
  return Error::success();
}

uint64_t MachORewriteInstance::getExitWrapperAddress(size_t Index) const {
  return StartupAddress + macho_hooks::getStartupStubSize() +
         Index * macho_hooks::getExitWrapperSize();
}

bool MachORewriteInstance::hasFrontHooks() const {
  return ExitHooks && !ExitHooks->ExitStubs.empty();
}

uint64_t MachORewriteInstance::reservedHookBytes() const {
  return ExitHooks->getCodeSize();
}

void MachORewriteInstance::countInstrumentationEntries(uint64_t &Count,
                                                       bool &Far) const {
  const uint64_t Reach = BC->getRawCodeHandler().getBranchRange().Backward;
  if (ExitHooks) {
    Count += ExitHooks->ExitStubs.size();
    for (const auto &S : ExitHooks->ExitStubs)
      Far |= NewSegmentAddress >= S.Address &&
             NewSegmentAddress - S.Address >= Reach;
  }
}

Expected<uint64_t>
MachORewriteInstance::placeFrontInstrumentationHooks(uint64_t &Front) {
  uint64_t FarHooks = 0;
  StartupAddress = NewSegmentAddress;
  const uint64_t Size = reservedHookBytes();
  if (Front > UINT64_MAX - Size)
    return createRejection(
        "Mach-O hook addresses overflow",
        errorCodeToError(make_error_code(errc::result_out_of_range)));
  Front += Size;
  BC->LayoutStartAddress = Front;
  const RawCodeHandler &RawCode = BC->getRawCodeHandler();
  for (auto [I, Stub] : enumerate(ExitHooks->ExitStubs))
    FarHooks += !RawCode.encodeBranch(Stub.Address, getExitWrapperAddress(I))
                     .has_value();
  return FarHooks;
}

Expected<uint64_t>
MachORewriteInstance::reserveInstrumentationHooks(uint64_t Address) {
  if (hasFrontHooks())
    return Address;
  StartupAddress = alignTo<4>(Address);
  const uint64_t Size = reservedHookBytes();
  if (StartupAddress > UINT64_MAX - Size)
    return createRejection(
        "Mach-O instrumentation hook addresses overflow",
        errorCodeToError(make_error_code(errc::result_out_of_range)));
  return StartupAddress + Size;
}

Error MachORewriteInstance::linkInstrumentationRuntime(
    JITLinkLinker &JITLinker, MemoryBufferRef Object,
    std::function<Error(BOLTLinker::SectionMapper)> MapSections) {
  std::string Path =
      InstrumentationRuntimeLibrary::get(*BC).getRuntimePath(ToolPath);
  auto Buf = MemoryBuffer::getFile(Path, false, false);
  if (!Buf)
    return createFileError(Path, Buf.getError());
  auto Lib = object::Archive::create((*Buf)->getMemBufferRef());
  if (!Lib)
    return createFileError(Path, Lib.takeError());
  SmallVector<MemoryBufferRef> Objects{Object};
  Error Err = Error::success();
  for (const object::Archive::Child &Member : (*Lib)->children(Err)) {
    auto Ref = Member.getMemoryBufferRef();
    if (!Ref)
      return joinErrors(std::move(Err), Ref.takeError());
    Objects.push_back(*Ref);
  }
  if (Err)
    return createFileError(Path, std::move(Err));
  if (Objects.size() == 1)
    return createStringError(errc::invalid_argument,
                             "empty Mach-O instrumentation runtime archive: " +
                                 Path);
  return rejectFailedLink(linkMachOInstrumentation(
      JITLinker, *BC, Objects, std::move(MapSections), Path));
}

Error MachORewriteInstance::installInstrumentationHooks(
    MachOWriter::Segment &Code, MachOWriter::Segment &Data) {
  auto Setup = Linker->lookupSymbolInfo(opts::MachOInstrumentPosixExit
                                            ? "__bolt_instr_setup_for_forks"
                                            : "__bolt_instr_setup");
  auto Fini = Linker->lookupSymbolInfo("__bolt_instr_fini");
  auto RegFailed = Linker->lookupSymbolInfo("__bolt_instr_registration_failed");
  if (!Setup || !Fini || !RegFailed)
    return createStringError(errc::invalid_argument,
                             "missing Mach-O runtime setup, finalizer or "
                             "registration-failure routine");
  uint64_t Enter = *BC->StartFunctionAddress;
  if (BinaryFunction *Main = BC->getBinaryFunctionAtAddress(Enter))
    if (Main->isEmitted())
      Enter = Main->getOutputAddress();
  auto Stub = macho_hooks::buildStartupStub(
      ExitHooks->Import, {StartupAddress, Enter, Setup->Address, Fini->Address,
                          ImageBase, RegFailed->Address});
  if (!Stub)
    return Stub.takeError();
  auto placeHook = [&](uint64_t Address, const auto &Hook,
                       uint64_t ReservedSize) -> Error {
    if (Address < Code.Address ||
        Address - Code.Address > Code.Contents.size() ||
        Hook.Bytes.size() != ReservedSize || Hook.CodeSize > ReservedSize ||
        ReservedSize > Code.Contents.size() - (Address - Code.Address))
      return createStringError(
          errc::invalid_argument,
          "Mach-O instrumentation hook outside its reserved slot");
    memcpy(Code.Contents.data() + (Address - Code.Address), Hook.Bytes.data(),
           ReservedSize);
    for (const auto &R : Hook.Unwind)
      HookUnwind.push_back(
          {{Address + R.Begin, R.Encoding, 0, 0}, Address + R.End});
    return Error::success();
  };
  if (Error E =
          placeHook(StartupAddress, *Stub, macho_hooks::getStartupStubSize()))
    return E;
  for (auto [I, S] : enumerate(ExitHooks->ExitStubs)) {
    const uint64_t Address = getExitWrapperAddress(I);
    auto Wrapper = macho_hooks::buildExitWrapper(S, Address, Fini->Address);
    if (!Wrapper)
      return Wrapper.takeError();
    if (Error E =
            placeHook(Address, *Wrapper, macho_hooks::getExitWrapperSize()))
      return E;
  }
  auto Word = Linker->lookupSymbolInfo(
      InstrumentationRuntimeLibrary::get(*BC).getABI().SlideWord);
  if (!Word || Word->Address < Data.Address ||
      Word->Address - Data.Address > Data.VMSize ||
      Data.VMSize - (Word->Address - Data.Address) < 8)
    return createStringError(
        errc::invalid_argument,
        "missing Mach-O runtime slide reference in __BOLT_DATA");
  uint64_t Offset = Word->Address - Data.Address;
  if (Data.Contents.size() < Offset + 8)
    Data.Contents.resize(Offset + 8);
  support::endian::write64le(Data.Contents.data() + Offset, Word->Address);
  // Section-based tools, including llvm-strip, rebuild a segment from its
  // sections. Describe both the initialized bytes and the zero-filled tail.
  uint64_t InitSize =
      std::min(alignTo<16>(uint64_t(Data.Contents.size())), Data.VMSize);
  Data.Contents.resize(InitSize);
  Data.Sections.push_back(
      {"__data", Data.Address, InitSize, 4, MachO::S_REGULAR});
  if (InitSize < Data.VMSize)
    Data.Sections.push_back({"__bss", Data.Address + InitSize,
                             Data.VMSize - InitSize, 4, MachO::S_ZEROFILL});
  DataSections = Data.Sections.size();
  return Error::success();
}

size_t MachORewriteInstance::addInstrumentationEntries(
    std::vector<EntryRedirect::Entry> &Entries, bool &NeedsIslands) const {
  using namespace EntryRedirect;
  const RawCodeHandler &RawCode = BC->getRawCodeHandler();
  if (ExitHooks) {
    for (auto [I, S] : enumerate(ExitHooks->ExitStubs)) {
      // The exit hooks have priority when branch islands are scarce.
      const uint64_t To = getExitWrapperAddress(I);
      Entries.push_back({S.Address, To,
                         S.Kind == macho_hooks::ExitStubKind::PosixExit
                             ? UINT64_MAX
                             : UINT64_MAX - 1});
      NeedsIslands |= !RawCode.encodeBranch(S.Address, To).has_value();
    }
  }
  return Entries.size();
}

Expected<MachORewriteInstance::InstrumentationRedirects>
MachORewriteInstance::checkInstrumentationRedirects(
    ArrayRef<EntryRedirect::Entry> Entries, const EntryRedirect::Plan &Routes,
    size_t NumFunctions, size_t ExitEnd, const MachOWriter::LayoutPlan &Layout,
    const std::string &Table) const {
  using namespace EntryRedirect;
  InstrumentationRedirects Hooks;
  for (size_t I = NumFunctions; I != Entries.size(); ++I) {
    const Route &R = Routes.Routes[I];
    const auto *S =
        I < ExitEnd ? &ExitHooks->ExitStubs[I - NumFunctions] : nullptr;
    if (!R.isRedirected()) {
      const std::string Why = (getRouteKindName(R.Kind) + " at 0x" +
                               Twine::utohexstr(Entries[I].OldAddress))
                                  .str();
      if (S && S->Kind == macho_hooks::ExitStubKind::Exit) {
        BC->outs() << "BOLT-INFO: calls through the original libc exit stub "
                      "are not profiled: "
                   << Why << '\n';
        continue;
      }
      const RoomAdvice Advice = getAdviceForAll(/*ForTable=*/false);
      const std::string Hint =
          Advice.Text.empty() ? std::string() : ". " + Advice.Text;
      return createStringError(
          errc::not_supported,
          "cannot redirect requested POSIX _exit stub: " + Why + Hint);
    }
    const bool Direct = R.Kind == RouteKind::Direct;
    Hooks.DirectHooks += Direct;
    Hooks.IslandHooks += !Direct;
    if (!S)
      continue;
    Hooks.ActiveExits.push_back(*S);
    if (S->Kind == macho_hooks::ExitStubKind::PosixExit) {
      Hooks.DirectPosix += Direct;
      Hooks.IslandPosix += !Direct;
    } else {
      Hooks.DirectExit += Direct;
      Hooks.IslandExit += !Direct;
    }
  }
  return Hooks;
}

void MachORewriteInstance::printInstrumentationRedirects(
    const InstrumentationRedirects &Hooks) const {
  auto Active = *ExitHooks;
  Active.ExitStubs.assign(Hooks.ActiveExits.begin(), Hooks.ActiveExits.end());
  if (Active.ExitStubs.empty() && !Active.Import.isUsable())
    Active.Mode = macho_hooks::ExitHookMode::ReturnFromMain;
  BC->outs() << "BOLT-INFO: Mach-O instrumentation: " << Active.describe()
             << '\n';
  if (Hooks.DirectExit || Hooks.IslandExit)
    BC->outs() << "BOLT-INFO: Mach-O exit stub redirects: " << Hooks.DirectExit
               << " direct, " << Hooks.IslandExit << " via branch islands\n";
  // Without a registration and without a redirected stub of exit(), a return
  // from main is the only exit of the program that llvm-bolt hooked by default.
  if (!Active.Import.isUsable() && !Hooks.DirectExit && !Hooks.IslandExit) {
    raw_ostream &OS = BC->errs();
    OS << "BOLT-WARNING: Mach-O instrumentation: profiles are written only "
          "when main returns";
    if (Hooks.DirectPosix || Hooks.IslandPosix)
      OS << ", or the image calls _exit() through a redirected stub";
    OS << ": no atexit import or exit() stub is usable, so exit() itself "
          "will not write a final profile";
    if (!opts::MachOInstrumentPosixExit &&
        llvm::any_of(macho_hooks::planExitHook(*InputFile, true).ExitStubs,
                     [](const macho_hooks::ExitStub &S) {
                       return S.Kind == macho_hooks::ExitStubKind::PosixExit;
                     }))
      OS << ". --macho-instrument-posix-exit also writes one at _exit(); do "
            "not use it if a signal handler or a vfork child before exec "
            "calls _exit()";
    OS << '\n';
  }
  if (opts::MachOInstrumentPosixExit) {
    BC->outs() << "BOLT-INFO: Mach-O POSIX _exit stub redirects: "
               << Hooks.DirectPosix << " direct, " << Hooks.IslandPosix
               << " via branch islands\n";
  }
  if (opts::MachOInstrumentPosixExit && !opts::InstrumentationFileAppendPID) {
    BC->outs()
        << "BOLT-INFO: fork descendants can dump inherited counters; use "
           "--instrumentation-file-append-pid for separate process profiles. "
           "A shared path can overwrite another process's profile\n";
  }
  if (ExitHooks->Import.isUsable())
    for (const auto &Note : ExitHooks->Import.Notes)
      BC->outs() << "BOLT-INFO: " << Note << '\n';
}

void MachORewriteInstance::registerInstrumentationHooks() {
  Writer->setEntryAddress(StartupAddress);
  Writer->addFunctionStart(StartupAddress);
  for (size_t I = 0; I != ExitHooks->ExitStubs.size(); ++I)
    Writer->addFunctionStart(getExitWrapperAddress(I));
  // The code has symbols if it has a section.
  if (CodeSections != 0) {
    Writer->addSymbol("__bolt_instr_startup", StartupAddress);
    for (size_t I = 0; I != ExitHooks->ExitStubs.size(); ++I)
      Writer->addSymbol(("__bolt_instr_exit_stub." + Twine(I)).str(),
                        getExitWrapperAddress(I));
  }
}

} // namespace bolt
} // namespace llvm
