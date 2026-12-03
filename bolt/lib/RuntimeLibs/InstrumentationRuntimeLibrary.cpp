//===- bolt/RuntimeLibs/InstrumentationRuntimeLibrary.cpp -----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file implements the InstrumentationRuntimeLibrary class.
//
//===----------------------------------------------------------------------===//

#include "bolt/RuntimeLibs/InstrumentationRuntimeLibrary.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Core/JumpTable.h"
#include "bolt/Core/Linker.h"
#include "bolt/Utils/CommandLineOpts.h"
#include "llvm/BinaryFormat/ELF.h"
#include "llvm/BinaryFormat/MachO.h"
#include "llvm/MC/MCStreamer.h"
#include "llvm/Object/Archive.h"
#include "llvm/Object/ELFObjectFile.h"
#include "llvm/Object/MachO.h"
#include "llvm/Object/ObjectFile.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Errc.h"
#include "llvm/Support/MemoryBuffer.h"

using namespace llvm;
using namespace bolt;

namespace opts {

cl::opt<std::string> RuntimeInstrumentationLib(
    "runtime-instrumentation-lib",
    cl::desc("specify path of the runtime instrumentation library"),
    cl::init("libbolt_rt_instr.a"), cl::cat(BoltOptCategory));

extern cl::opt<bool> InstrumentationFileAppendPID;
extern cl::opt<bool> ConservativeInstrumentation;
extern cl::opt<std::string> InstrumentationFilename;
extern cl::opt<std::string> InstrumentationBinpath;
extern cl::opt<uint32_t> InstrumentationMaxSize;
extern cl::opt<uint32_t> InstrumentationSleepTime;
extern cl::opt<bool> InstrumentationNoCountersClear;
extern cl::opt<bool> InstrumentationWaitForks;
extern cl::opt<JumpTableSupportLevel> JumpTables;

} // namespace opts

std::string
InstrumentationRuntimeLibrary::getRuntimePath(StringRef ToolPath) const {
  return getLibPath(ToolPath, getRuntimeFileName());
}

StringRef InstrumentationRuntimeLibrary::getRuntimeFileName() const {
  return ABI.ArchiveName.empty() ||
                 opts::RuntimeInstrumentationLib.getNumOccurrences()
             ? StringRef(opts::RuntimeInstrumentationLib)
             : StringRef(ABI.ArchiveName);
}

/// Return true if \p Section has instructions and is loaded. A section of
/// an ELF file can have instructions and not be loaded; a section of a
/// Mach-O file can have instructions and data.
static bool isLoadedCode(const object::SectionRef &Section) {
  const object::ObjectFile *File = Section.getObject();
  if (File->isELF())
    return Section.isText() &&
           (object::ELFSectionRef(Section).getFlags() & ELF::SHF_ALLOC) != 0;
  if (const auto *MachO = dyn_cast<object::MachOObjectFile>(File)) {
    const DataRefImpl Ref = Section.getRawDataRefImpl();
    const uint32_t Flags = MachO->is64Bit() ? MachO->getSection64(Ref).flags
                                            : MachO->getSection(Ref).flags;
    return (Flags & (MachO::S_ATTR_PURE_INSTRUCTIONS |
                     MachO::S_ATTR_SOME_INSTRUCTIONS)) != 0;
  }
  return Section.isText();
}

/// Return the size of the code sections of \p Object, each with the padding
/// of its alignment, or the size of the file if it is not an object file.
static uint64_t getSizeOfCodeSections(MemoryBufferRef Object) {
  Expected<std::unique_ptr<object::ObjectFile>> File =
      object::ObjectFile::createObjectFile(Object);
  if (!File) {
    consumeError(File.takeError());
    return Object.getBufferSize();
  }
  uint64_t Size = 0;
  for (const object::SectionRef &Section : (*File)->sections())
    if (isLoadedCode(Section))
      Size += Section.getSize() + Section.getAlignment().value();
  return Size;
}

uint64_t
InstrumentationRuntimeLibrary::getRuntimeSizeBound(StringRef ToolPath) const {
  const std::string Path = findLibPath(ToolPath, getRuntimeFileName());
  if (Path.empty())
    return 0;
  ErrorOr<std::unique_ptr<MemoryBuffer>> Buffer = MemoryBuffer::getFile(
      Path, /*IsText=*/false, /*RequiresNullTerminator=*/false);
  if (!Buffer)
    return 0;
  Expected<std::unique_ptr<object::Archive>> Archive =
      object::Archive::create((*Buffer)->getMemBufferRef());
  if (!Archive) {
    consumeError(Archive.takeError());
    return getSizeOfCodeSections((*Buffer)->getMemBufferRef());
  }
  // A member of a thin archive is a file of its own.
  uint64_t Size = 0;
  Error Err = Error::success();
  for (const object::Archive::Child &Member : (*Archive)->children(Err)) {
    Expected<MemoryBufferRef> Object = Member.getMemoryBufferRef();
    if (Object)
      Size += getSizeOfCodeSections(*Object);
    else
      consumeError(Object.takeError());
  }
  consumeError(std::move(Err));
  return Size;
}

Error InstrumentationRuntimeLibrary::adjustCommandLineOptions(
    const BinaryContext &BC) const {
  // Instrumented functions are larger than those of the input: they have to
  // be emitted at new addresses.
  if (!BC.relocatesFunctions())
    return createStringError(
        errc::invalid_argument,
        "instrumentation runtime libraries require code that BOLT can move "
        "(relocation mode for an ELF file)");
  if (opts::JumpTables != JTS_MOVE) {
    opts::JumpTables = JTS_MOVE;
    BC.outs() << "BOLT-INFO: forcing -jump-tables=move for instrumentation\n";
  }
  if (!BC.StartFunctionAddress)
    return createStringError(errc::invalid_argument,
                             "instrumentation runtime libraries require a "
                             "known entry point of the input binary");

  if (BC.IsStaticExecutable && !opts::InstrumentationSleepTime)
    return createStringError(
        errc::invalid_argument,
        "instrumentation of static binary currently does not support profile "
        "output on binary finalization, so it requires "
        "-instrumentation-sleep-time=N (N>0) usage");

  if (opts::InstrumentationWaitForks && opts::InstrumentationFileAppendPID)
    return createStringError(
        errc::invalid_argument,
        "instrumentation-file-append-pid is not compatible with "
        "instrumentation-wait-forks. If you want a separate profile for each "
        "fork, it can only be dumped in the end of process when "
        "instrumentation-file-append-pid is used.");

  return Error::success();
}

void InstrumentationRuntimeLibrary::emitBinary(BinaryContext &BC,
                                               MCStreamer &Streamer) {
  MCSection *Section = BC.Ctx->getELFSection(
      ".bolt.instr.counters", ELF::SHT_PROGBITS,
      BinarySection::getFlags(/*IsReadOnly=*/false, /*IsText=*/false,
                              /*IsAllocatable=*/true));

  Section->setAlignment(llvm::Align(BC.RegularPageSize));
  Streamer.switchSection(Section);

  // EmitOffset is used to determine padding size for data alignment
  uint64_t EmitOffset = 0;

  auto emitLabel = [&Streamer](MCSymbol *Symbol, bool IsGlobal = true) {
    Streamer.emitLabel(Symbol);
    if (IsGlobal)
      Streamer.emitSymbolAttribute(Symbol, MCSymbolAttr::MCSA_Global);
  };

  auto emitLabelByName = [&BC, emitLabel](StringRef Name,
                                          bool IsGlobal = true) {
    MCSymbol *Symbol = BC.Ctx->getOrCreateSymbol(Name);
    emitLabel(Symbol, IsGlobal);
  };

  auto emitPadding = [&Streamer, &EmitOffset](unsigned Size) {
    const uint64_t Padding = alignTo(EmitOffset, Size) - EmitOffset;
    if (Padding) {
      Streamer.emitFill(Padding, 0);
      EmitOffset += Padding;
    }
  };

  auto emitDataSize = [&EmitOffset](unsigned Size) { EmitOffset += Size; };

  auto emitDataPadding = [emitPadding, emitDataSize](unsigned Size) {
    emitPadding(Size);
    emitDataSize(Size);
  };

  auto emitFill = [&Streamer, emitDataSize,
                   emitLabel](unsigned Size, MCSymbol *Symbol = nullptr,
                              uint8_t Byte = 0) {
    emitDataSize(Size);
    if (Symbol)
      emitLabel(Symbol, /*IsGlobal*/ false);
    Streamer.emitFill(Size, Byte);
  };

  auto emitValue = [&BC, &Streamer, emitDataPadding,
                    emitLabel](MCSymbol *Symbol, const MCExpr *Value) {
    const unsigned Psize = BC.AsmInfo->getCodePointerSize();
    emitDataPadding(Psize);
    emitLabel(Symbol);
    if (Value)
      Streamer.emitValue(Value, Psize);
    else
      Streamer.emitFill(Psize, 0);
  };

  auto emitIntValue = [&Streamer, emitDataPadding, emitLabelByName](
                          StringRef Name, uint64_t Value, unsigned Size = 4) {
    emitDataPadding(Size);
    emitLabelByName(Name);
    Streamer.emitIntValue(Value, Size);
  };

  auto emitString = [&Streamer, emitDataSize, emitLabelByName,
                     emitFill](StringRef Name, StringRef Contents) {
    emitDataSize(Contents.size());
    emitLabelByName(Name);
    Streamer.emitBytes(Contents);
    emitFill(1);
  };

  // All of the following symbols will be exported as globals to be used by the
  // instrumentation runtime library to dump the instrumentation data to disk.
  // Label marking start of the memory region containing instrumentation
  // counters, total vector size is Counters.size() 8-byte counters
  auto emitCounters = [&]() {
    emitLabelByName("__bolt_instr_locations");
    for (MCSymbol *const &Label : Summary->Counters)
      emitFill(sizeof(uint64_t), Label);
  };

  if (ABI.Layout == InstrumentationRuntimeABI::Kind::FileBacked) {
    emitCounters();
    emitPadding(BC.RegularPageSize);
  }
  emitIntValue("__bolt_instr_max_size", opts::InstrumentationMaxSize);
  emitIntValue("__bolt_instr_sleep_time", opts::InstrumentationSleepTime);
  emitIntValue("__bolt_instr_no_counters_clear",
               !!opts::InstrumentationNoCountersClear, 1);
  emitIntValue("__bolt_instr_conservative", !!opts::ConservativeInstrumentation,
               1);
  emitIntValue("__bolt_instr_wait_forks", !!opts::InstrumentationWaitForks, 1);
  emitIntValue("__bolt_num_counters", Summary->Counters.size());
  emitValue(Summary->IndCallCounterFuncPtr, nullptr);
  emitValue(Summary->IndTailCallCounterFuncPtr, nullptr);
  emitIntValue("__bolt_instr_num_ind_calls",
               Summary->IndCallDescriptions.size());
  emitIntValue("__bolt_instr_num_ind_targets",
               Summary->IndCallTargetDescriptions.size());
  emitIntValue("__bolt_instr_num_funcs", Summary->FunctionDescriptions.size());
  emitString("__bolt_instr_filename", opts::InstrumentationFilename);
  emitString("__bolt_instr_binpath", opts::InstrumentationBinpath);
  emitIntValue("__bolt_instr_use_pid", !!opts::InstrumentationFileAppendPID, 1);

  // The rewriter stores the unslid address here after final layout. It is a
  // number, not a pointer: the loader must not adjust it.
  if (!ABI.SlideWord.empty())
    emitIntValue(ABI.SlideWord, 0, sizeof(uint64_t));

  if (ABI.Layout == InstrumentationRuntimeABI::Kind::Loaded) {
    // The counters come last, as a segment needs no file contents for the
    // zeros at its end.
    emitPadding(BC.RegularPageSize);
    emitCounters();

    // Loaded tables are linked with the generated code: their function
    // addresses must already be final, not await layout of the new code.
    assert(BC.getCodeMovementMode() == CodeMovementMode::EntryRedirect &&
           "loaded instrumentation tables require input entry addresses");
    MCSection *TablesSection = BC.Ctx->getELFSection(
        ".bolt.instr.tables", ELF::SHT_PROGBITS,
        BinarySection::getFlags(/*IsReadOnly=*/true, /*IsText=*/false,
                                /*IsAllocatable=*/true));
    TablesSection->setAlignment(llvm::Align(sizeof(uint64_t)));
    Streamer.switchSection(TablesSection);
    emitString("__bolt_instr_tables", buildTables(BC));
  }
}

void InstrumentationRuntimeLibrary::link(
    BinaryContext &BC, StringRef ToolPath, BOLTLinker &Linker,
    BOLTLinker::SectionsMapper MapSections) {
  std::string LibPath = getRuntimePath(ToolPath);
  loadLibrary(LibPath, Linker, MapSections);
  resolveEntryHooks(LibPath, Linker);
  if (ABI.Layout == InstrumentationRuntimeABI::Kind::FileBacked)
    emitTablesAsELFNote(BC);
}

void InstrumentationRuntimeLibrary::resolveEntryHooks(StringRef LibPath,
                                                      BOLTLinker &Linker) {
  // A rewriter-installed entry calls setup itself. It does not replace the
  // program entry and finalizer with the runtime's trampoline entry points.
  if (ABI.usesRewriterHooks()) {
    if (!Linker.lookupSymbolInfo("__bolt_instr_setup")) {
      errs() << "BOLT-ERROR: instrumentation library does not define "
                "__bolt_instr_setup: "
             << LibPath << "\n";
      exit(1);
    }
    return;
  }

  std::optional<BOLTLinker::SymbolInfo> FiniSymInfo =
      Linker.lookupSymbolInfo("__bolt_instr_fini");
  if (!FiniSymInfo) {
    errs() << "BOLT-ERROR: instrumentation library does not define "
              "__bolt_instr_fini: "
           << LibPath << "\n";
    exit(1);
  }
  RuntimeFiniAddress = FiniSymInfo->Address;

  std::optional<BOLTLinker::SymbolInfo> StartSymInfo =
      Linker.lookupSymbolInfo("__bolt_instr_start");
  if (!StartSymInfo) {
    errs() << "BOLT-ERROR: instrumentation library does not define "
              "__bolt_instr_start: "
           << LibPath << "\n";
    exit(1);
  }
  RuntimeStartAddress = StartSymInfo->Address;

  outs() << "BOLT-INFO: output linked against instrumentation runtime "
            "library, lib entry point is 0x"
         << Twine::utohexstr(RuntimeStartAddress) << "\n";

  std::optional<BOLTLinker::SymbolInfo> ClearSymInfo =
      Linker.lookupSymbolInfo("__bolt_instr_clear_counters");
  const uint64_t ClearSymAddress = ClearSymInfo ? ClearSymInfo->Address : 0;
  outs() << "BOLT-INFO: clear procedure is 0x"
         << Twine::utohexstr(ClearSymAddress) << "\n";
}

std::string InstrumentationRuntimeLibrary::buildTables(BinaryContext &BC) {
  std::string TablesStr;
  raw_string_ostream OS(TablesStr);

  // This is sync'ed with runtime/instr.cpp:readDescriptions()
  //
  // In entry-redirect mode pointers and calls from unmodified code still
  // refer to input addresses, including addresses of secondary entries.
  auto getProfileAddress = [&BC](const BinaryFunction &Func,
                                 uint64_t Offset) -> uint64_t {
    if (BC.getCodeMovementMode() == CodeMovementMode::EntryRedirect)
      return Func.getAddress() + Offset;
    return Offset == 0
               ? Func.getOutputAddress()
               : Func.translateInputToOutputAddress(Func.getAddress() + Offset);
  };

  // Indirect targets need to be sorted for fast lookup during runtime
  llvm::sort(Summary->IndCallTargetDescriptions,
             [&](const IndCallTargetDescription &A,
                 const IndCallTargetDescription &B) {
               return getProfileAddress(*A.Target, A.ToLoc.Offset) <
                      getProfileAddress(*B.Target, B.ToLoc.Offset);
             });

  // Start of the vector with descriptions (one CounterDescription for each
  // counter), vector size is Counters.size() CounterDescription-sized elmts
  const size_t IDSize =
      Summary->IndCallDescriptions.size() * sizeof(IndCallDescription);
  OS.write(reinterpret_cast<const char *>(&IDSize), 4);
  for (const IndCallDescription &Desc : Summary->IndCallDescriptions) {
    OS.write(reinterpret_cast<const char *>(&Desc.FromLoc.FuncString), 4);
    OS.write(reinterpret_cast<const char *>(&Desc.FromLoc.Offset), 4);
  }

  const size_t ITDSize = Summary->IndCallTargetDescriptions.size() *
                         sizeof(IndCallTargetDescription);
  OS.write(reinterpret_cast<const char *>(&ITDSize), 4);
  for (const IndCallTargetDescription &Desc :
       Summary->IndCallTargetDescriptions) {
    OS.write(reinterpret_cast<const char *>(&Desc.ToLoc.FuncString), 4);
    OS.write(reinterpret_cast<const char *>(&Desc.ToLoc.Offset), 4);
    uint64_t TargetFuncAddress =
        getProfileAddress(*Desc.Target, Desc.ToLoc.Offset);
    OS.write(reinterpret_cast<const char *>(&TargetFuncAddress), 8);
  }

  uint32_t FuncDescSize = Summary->getFDSize();
  OS.write(reinterpret_cast<const char *>(&FuncDescSize), 4);
  for (const FunctionDescription &Desc : Summary->FunctionDescriptions) {
    const size_t LeafNum = Desc.LeafNodes.size();
    OS.write(reinterpret_cast<const char *>(&LeafNum), 4);
    for (const InstrumentedNode &LeafNode : Desc.LeafNodes) {
      OS.write(reinterpret_cast<const char *>(&LeafNode.Node), 4);
      OS.write(reinterpret_cast<const char *>(&LeafNode.Counter), 4);
    }
    const size_t EdgesNum = Desc.Edges.size();
    OS.write(reinterpret_cast<const char *>(&EdgesNum), 4);
    for (const EdgeDescription &Edge : Desc.Edges) {
      OS.write(reinterpret_cast<const char *>(&Edge.FromLoc.FuncString), 4);
      OS.write(reinterpret_cast<const char *>(&Edge.FromLoc.Offset), 4);
      OS.write(reinterpret_cast<const char *>(&Edge.FromNode), 4);
      OS.write(reinterpret_cast<const char *>(&Edge.ToLoc.FuncString), 4);
      OS.write(reinterpret_cast<const char *>(&Edge.ToLoc.Offset), 4);
      OS.write(reinterpret_cast<const char *>(&Edge.ToNode), 4);
      OS.write(reinterpret_cast<const char *>(&Edge.Counter), 4);
    }
    const size_t CallsNum = Desc.Calls.size();
    OS.write(reinterpret_cast<const char *>(&CallsNum), 4);
    for (const CallDescription &Call : Desc.Calls) {
      OS.write(reinterpret_cast<const char *>(&Call.FromLoc.FuncString), 4);
      OS.write(reinterpret_cast<const char *>(&Call.FromLoc.Offset), 4);
      OS.write(reinterpret_cast<const char *>(&Call.FromNode), 4);
      OS.write(reinterpret_cast<const char *>(&Call.ToLoc.FuncString), 4);
      OS.write(reinterpret_cast<const char *>(&Call.ToLoc.Offset), 4);
      OS.write(reinterpret_cast<const char *>(&Call.Counter), 4);
      uint64_t TargetFuncAddress =
          getProfileAddress(*Call.Target, Call.ToLoc.Offset);
      OS.write(reinterpret_cast<const char *>(&TargetFuncAddress), 8);
    }
    const size_t EntryNum = Desc.EntryNodes.size();
    OS.write(reinterpret_cast<const char *>(&EntryNum), 4);
    for (const EntryNode &EntryNode : Desc.EntryNodes) {
      OS.write(reinterpret_cast<const char *>(&EntryNode.Node), 8);
      uint64_t TargetFuncAddress =
          getProfileAddress(*Desc.Function, EntryNode.Address);
      OS.write(reinterpret_cast<const char *>(&TargetFuncAddress), 8);
    }
  }
  // Our string table lives immediately after descriptions vector
  OS << Summary->StringTable;

  return TablesStr;
}

void InstrumentationRuntimeLibrary::emitTablesAsELFNote(BinaryContext &BC) {
  std::string TablesStr = buildTables(BC);
  const std::string BoltInfo = BinarySection::encodeELFNote(
      "BOLT", TablesStr, BinarySection::NT_BOLT_INSTRUMENTATION_TABLES);
  BC.registerOrUpdateNoteSection(".bolt.instr.tables", copyByteArray(BoltInfo),
                                 BoltInfo.size(),
                                 /*Alignment=*/1,
                                 /*IsReadOnly=*/true, ELF::SHT_NOTE);
}
