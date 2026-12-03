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
// for what makes the runtime write the profile, the function that a dump of the
// profile replaces, the link with the runtime library, and the code that calls
// the library: its addresses, the room for it in the new segment, the entries
// of the input that are redirected to it, its contents, and its symbols.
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
#include "llvm/MC/MCDisassembler/MCDisassembler.h"
#include "llvm/Object/Archive.h"
#include "llvm/Object/MachO.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/Errc.h"
#include "llvm/Support/MemoryBuffer.h"

namespace opts {

using namespace llvm;
extern cl::opt<bool> InstrumentationFileAppendPID;

cl::opt<std::string> MachOInstrumentationDumpFunction(
    "instrumentation-dump-function", cl::value_desc("input symbol"),
    cl::desc(
        "replace an arm64 Mach-O int(void) function, by its exact input "
        "symbol, with a repeatable cumulative profile dump (0 on success); "
        "the function must have a dedicated entry address, not one shared by "
        "linker folding or deduplication, and must not be entered by falling "
        "through from the preceding code (including a return from a preceding "
        "call). Use "
        "--instrumentation-file-append-pid "
        "for forked processes"),
    cl::cat(BoltInstrCategory));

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
  if (opts::MachOInstrumentationDumpFunction.getNumOccurrences()) {
    if (!opts::Instrument || opts::MachOInstrumentationDumpFunction.empty())
      return createStringError(errc::invalid_argument,
                               "--instrumentation-dump-function requires "
                               "--instrument and a nonempty input symbol");
  }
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

// Linkers can discard N_ALT_ENTRY and give an epilogue a function start. A
// straight-line entry block that restores LR from the stack before creating
// its own frame is not an independently callable int(void) entry.
static bool restoresIncomingFrame(const BinaryContext &BC,
                                  const BinaryFunction &Hook) {
  const auto Bytes = Hook.getData();
  if (!Bytes)
    return true;
  for (uint64_t I = 0; I + 4 <= Hook.getSize(); I += 4) {
    MCInst Inst;
    uint64_t Size;
    if (BC.DisAsm->getInstruction(Inst, Size, Bytes->slice(I, 4),
                                  Hook.getAddress() + I,
                                  nulls()) != MCDisassembler::Success ||
        Size != 4)
      return true;
    auto defines = [&](MCRegister Reg) {
      return llvm::any_of(BC.MIB->defOperands(Inst), [&](const MCOperand &Op) {
        return Op.isReg() && Op.getReg() == Reg;
      });
    };
    if (BC.MIB->isPop(Inst) && defines(BC.MRI->getRARegister()))
      return true;
    if (defines(BC.MIB->getStackPointer()) || BC.MIB->isPush(Inst) ||
        BC.MIB->isCall(Inst) || BC.MIB->isBranch(Inst) ||
        BC.MIB->isReturn(Inst))
      break;
  }
  return false;
}

// A call can end a linker atom (e.g. a call to a panic handler). Its return
// must not be a path into the hook: this is part of the option's contract,
// not a noreturn property that the function-starts table can prove.
static bool callEndsPrecedingAtom(const BinaryContext &BC,
                                  const object::MachOObjectFile &Obj,
                                  uint64_t ImageBase,
                                  const BinaryFunction &Hook,
                                  uint64_t CallAddress, bool KnownNoReturn) {
  const uint64_t Entry = Hook.getAddress();
  const auto Starts = Obj.getFunctionStarts();
  if (!KnownNoReturn && !llvm::binary_search(Starts, Entry - ImageBase))
    return false;
  const BinaryFunction *Preceding =
      BC.getBinaryFunctionContainingAddress(CallAddress);
  if (!Preceding || Preceding->getAddress() % 4 ||
      Preceding->getOriginSection() != Hook.getOriginSection() ||
      restoresIncomingFrame(BC, Hook))
    return false;
  const uint64_t Start = Preceding->getAddress();
  const auto Bytes = Preceding->getData();
  if (!Bytes)
    return false;
  for (uint64_t PC = Start; PC < CallAddress; PC += 4) {
    MCInst Inst;
    uint64_t Size, Target;
    if (BC.DisAsm->getInstruction(Inst, Size, Bytes->slice(PC - Start, 4), PC,
                                  nulls()) != MCDisassembler::Success ||
        Size != 4)
      return false;
    if (!BC.MIB->isBranch(Inst) || BC.MIB->isCall(Inst) ||
        BC.MIB->isReturn(Inst))
      continue;
    if (!BC.MIB->evaluateBranch(Inst, PC, Size, Target) || Target == Entry)
      return false;
  }
  // A linker can split the preceding function at an interior label. Look
  // outside its atom too: a branch into the post-call nops, or past the
  // hook's first word, is evidence of a shared body. Direct calls and tail
  // calls from other functions to the primary entry are expected.
  for (const BinarySection &S : BC.sections()) {
    if (!S.isText() || S.isVirtual())
      continue;
    const StringRef Data = S.getContents();
    for (uint64_t I = 0; I + 4 <= Data.size(); I += 4) {
      const uint64_t PC = S.getAddress() + I;
      if (Hook.containsAddress(PC))
        continue;
      const uint32_t Insn = support::endian::read32le(Data.data() + I);
      auto To = BC.getRawCodeHandler().classify(Insn).getDirectTarget(PC);
      if (To && ((*To > CallAddress && *To < Entry) ||
                 (*To > Entry && Hook.containsAddress(*To))))
        return false;
    }
  }
  return true;
}

Error MachORewriteInstance::findManualDumpFunction() {
  StringRef Requested = opts::MachOInstrumentationDumpFunction;
  if (Requested.empty())
    return Error::success();
  auto reject = [&](const Twine &Why) {
    return createStringError(errc::invalid_argument, "manual dump function '" +
                                                         Requested +
                                                         "': " + Why);
  };
  for (const auto &Symbol : InputFile->symbols()) {
    auto Name = Symbol.getName();
    if (!Name)
      return Name.takeError();
    if (*Name != Requested)
      continue;
    const auto N = InputFile->getSymbol64TableEntry(Symbol.getRawDataRefImpl());
    if (N.n_type & MachO::N_STAB)
      continue;
    if (ManualDumpFunction)
      return reject("ambiguous input symbol");
    if ((N.n_type & MachO::N_TYPE) != MachO::N_SECT)
      return reject("not a defined section symbol");
    auto Section = Symbol.getSection();
    if (!Section)
      return Section.takeError();
    if (*Section == InputFile->section_end() || !(*Section)->isText() ||
        (InputFile->getSectionType(**Section) & MachO::SECTION_TYPE) !=
            MachO::S_REGULAR)
      return reject("not in a regular executable code section");
    const uint64_t Address = N.n_value;
    BinaryFunction *F = BC->getBinaryFunctionAtAddress(Address);
    if (!F || F->getSize() < 4 || Address % 4 || !F->getOriginSection() ||
        !F->getOriginSection()->hasSectionRef() ||
        F->getOriginSection()->getSectionRef() != **Section)
      return reject("not a primary function entry with four file-backed "
                    "instruction bytes");
    if (BC->StartFunctionAddress && Address == *BC->StartFunctionAddress)
      return reject("cannot replace LC_MAIN");
    if (F->getNames().size() != 1 || (N.n_desc & MachO::N_ALT_ENTRY) ||
        F->isMultiEntry() || FunctionsWithInteriorPointers.count(F))
      return reject("aliased or alternate function entry");
    // A linker may list an alternate entry as a function start and discard
    // N_ALT_ENTRY. Fall-through can reach it with the previous frame active.
    // Unlike an ordinary direct call, that path cannot tail-call our runtime.
    const StringRef Bytes = F->getOriginSection()->getContents();
    uint64_t Before = Address - F->getOriginSection()->getAddress();
    if (Before > Bytes.size() || Bytes.size() - Before < 4)
      return reject("entry is outside the file-backed instruction bytes");
    while (Before >= 4) {
      Before -= 4;
      const RawCodeHandler::InstInfo Prev = BC->getRawCodeHandler().classify(
          support::endian::read32le(Bytes.data() + Before));
      if (Prev.Kind == RawCodeHandler::InstKind::NoOp) // alignment nop
        continue;
      if (Prev.isEndOfExecution())
        break;
      if (Prev.Kind == RawCodeHandler::InstKind::Call ||
          Prev.Kind == RawCodeHandler::InstKind::IndirectCall) { // BL or BLR
        const uint64_t PC = F->getOriginSection()->getAddress() + Before;
        const auto Target = Prev.getDirectTarget(PC);
        const bool CallsExit =
            Target && llvm::any_of(ExitHooks->ExitStubs, [&](const auto &S) {
              return S.Address == *Target;
            });
        if (callEndsPrecedingAtom(*BC, *InputFile, ImageBase, *F, PC,
                                  CallsExit))
          break;
      }
      return reject("the preceding code can fall through into it");
    }
    if (LoadedCode.isLoaded(Address, Address + 4))
      return reject("the first instruction is also read as data");
    for (auto I = InputFile->begin_dices(), E = InputFile->end_dices(); I != E;
         ++I) {
      uint32_t O;
      uint16_t L;
      I->getOffset(O);
      I->getLength(L);
      uint64_t Begin = ImageBase + O;
      if (Begin < Address + 4 && Address < Begin + L)
        return reject("the entry overlaps linker-described data in code");
    }
    ManualDumpFunction = F;
  }
  if (!ManualDumpFunction)
    return reject("input symbol not found");

  // A compiler that sees the body of the function next to its callers can
  // replace the calls with the value that the function returns.
  const uint64_t Address = ManualDumpFunction->getAddress();
  bool IsCalled = false;
  for (const auto &[Start, Function] : BC->getBinaryFunctions()) {
    const BinarySection *Section = Function.getOriginSection();
    if (IsCalled || !Section || !Section->hasSectionRef() ||
        Function.getSize() % 4)
      continue;
    const char *Code =
        Section->getContents().data() + (Start - Section->getAddress());
    for (uint64_t Offset = 0; Offset < Function.getSize(); Offset += 4) {
      const RawCodeHandler::InstInfo Info = BC->getRawCodeHandler().classify(
          support::endian::read32le(Code + Offset));
      if (Info.Kind != RawCodeHandler::InstKind::Branch &&
          Info.Kind != RawCodeHandler::InstKind::Call)
        continue;
      if (Info.getDirectTarget(Start + Offset) == Address) {
        IsCalled = true;
        break;
      }
    }
  }
  if (!IsCalled)
    BC->errs() << "BOLT-WARNING: Mach-O instrumentation: no code of the image "
                  "calls "
               << Requested
               << " directly. A compiler may inline the calls to a function "
                  "whose body it sees: define the function in a source file "
                  "of its own\n";
  return Error::success();
}

uint64_t MachORewriteInstance::getExitWrapperAddress(size_t Index) const {
  return StartupAddress + macho_hooks::getStartupStubSize() +
         Index * macho_hooks::getExitWrapperSize();
}

bool MachORewriteInstance::hasFrontHooks() const {
  return ExitHooks && (ManualDumpFunction || !ExitHooks->ExitStubs.empty());
}

uint64_t MachORewriteInstance::reservedHookBytes() const {
  return ExitHooks->getCodeSize() +
         (ManualDumpFunction ? macho_hooks::ManualWrapperSize : 0);
}

uint64_t MachORewriteInstance::getManualWrapperAddress() const {
  return StartupAddress + ExitHooks->getCodeSize();
}

void MachORewriteInstance::countInstrumentationEntries(uint64_t &Count,
                                                       bool &Far) const {
  const uint64_t Reach = BC->getRawCodeHandler().getBranchRange().Backward;
  if (ExitHooks) {
    Count += ExitHooks->ExitStubs.size() + (ManualDumpFunction != nullptr);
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
  if (ManualDumpFunction)
    FarHooks += !RawCode
                     .encodeBranch(ManualDumpFunction->getAddress(),
                                   getManualWrapperAddress())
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
  auto Setup = Linker->lookupSymbolInfo(
      (opts::MachOInstrumentPosixExit || ManualDumpFunction)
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
  if (ManualDumpFunction) {
    auto Dump = Linker->lookupSymbolInfo("__bolt_instr_dump");
    if (!Dump)
      return createStringError(
          errc::invalid_argument,
          "missing __bolt_instr_dump in the Darwin instrumentation runtime");
    auto Wrapper = macho_hooks::buildManualWrapper(getManualWrapperAddress(),
                                                   Dump->Address);
    if (!Wrapper)
      return Wrapper.takeError();
    if (Error E = placeHook(getManualWrapperAddress(), *Wrapper,
                            macho_hooks::ManualWrapperSize))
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
  const size_t ExitEnd = Entries.size();
  if (ManualDumpFunction) {
    const uint64_t From = ManualDumpFunction->getAddress(),
                   To = getManualWrapperAddress();
    Entries.push_back({From, To, UINT64_MAX});
    NeedsIslands |= !RawCode.encodeBranch(From, To).has_value();
  }
  return ExitEnd;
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
          (S ? Twine("cannot redirect requested POSIX _exit stub")
             : Twine("cannot redirect manual dump function '") +
                   opts::MachOInstrumentationDumpFunction.getValue() + "'") +
              ": " + Why + Hint);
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
    const InstrumentationRedirects &Hooks, const EntryRedirect::Plan &Routes,
    size_t ExitEnd) const {
  using namespace EntryRedirect;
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
    if (ManualDumpFunction)
      OS << ", or the program calls " << opts::MachOInstrumentationDumpFunction;
    OS << ": no atexit import or exit() stub is usable, so exit() itself "
          "will not write a final profile";
    // Only name what is not in use yet and what this image can use.
    if (!ManualDumpFunction)
      OS << ". --instrumentation-dump-function=<symbol> replaces a dedicated "
            "int(void) function with a profile dump";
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
  if (ManualDumpFunction)
    BC->outs() << "BOLT-INFO: Mach-O manual dump function "
               << opts::MachOInstrumentationDumpFunction << " at 0x"
               << Twine::utohexstr(ManualDumpFunction->getAddress())
               << " redirects "
               << (Routes.Routes[ExitEnd].Kind == RouteKind::Direct
                       ? "directly"
                       : "via a branch island")
               << " to a repeatable cumulative profile snapshot; this replaces "
                  "the entry address, including any folded aliases removed "
                  "from the symbol table\n";
  if (opts::MachOInstrumentPosixExit) {
    BC->outs() << "BOLT-INFO: Mach-O POSIX _exit stub redirects: "
               << Hooks.DirectPosix << " direct, " << Hooks.IslandPosix
               << " via branch islands\n";
  }
  if ((opts::MachOInstrumentPosixExit || ManualDumpFunction) &&
      !opts::InstrumentationFileAppendPID) {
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
  if (ManualDumpFunction)
    Writer->addFunctionStart(getManualWrapperAddress());
  // The code has symbols if it has a section.
  if (CodeSections != 0) {
    Writer->addSymbol("__bolt_instr_startup", StartupAddress);
    if (ManualDumpFunction)
      Writer->addSymbol("__bolt_instr_dump_hook", getManualWrapperAddress());
    for (size_t I = 0; I != ExitHooks->ExitStubs.size(); ++I)
      Writer->addSymbol(("__bolt_instr_exit_stub." + Twine(I)).str(),
                        getExitWrapperAddress(I));
  }
}

} // namespace bolt
} // namespace llvm
