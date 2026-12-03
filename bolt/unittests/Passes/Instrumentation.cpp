//===- Instrumentation.cpp - Instrumentation runtime ABI tests ------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "bolt/Passes/Instrumentation.h"
#include "../AArch64TestImage.h"
#include "bolt/RuntimeLibs/InstrumentationRuntimeLibrary.h"
#include "bolt/Utils/CommandLineOpts.h"
#include "llvm/Object/ELFObjectFile.h"
#include "llvm/Support/DataExtractor.h"
#include "llvm/Support/SaveAndRestore.h"
#include "llvm/Testing/Support/SupportHelpers.h"
#include <map>

using namespace llvm;
using namespace llvm::bolt;

#ifdef AARCH64_AVAILABLE
namespace {

std::unique_ptr<MemoryBuffer> emitRuntimeData(BinaryContext &BC) {
  SmallString<256> Bytes;
  raw_svector_ostream OS(Bytes);
  auto Streamer = BC.createStreamer(OS);
  BC.getRuntimeLibrary()->emitBinary(BC, *Streamer);
  Streamer->finish();
  return MemoryBuffer::getMemBufferCopy(Bytes);
}

struct TestLinker : BOLTLinker {
  mutable SmallVector<StringRef> Lookups;
  void loadObject(MemoryBufferRef, SectionsMapper) override { ADD_FAILURE(); }
  std::optional<SymbolInfo> lookupSymbolInfo(StringRef Name) const override {
    Lookups.push_back(Name);
    return SymbolInfo{0x8000 + Lookups.size(), 0};
  }
};

// Section flags, serialized bytes, and the offsets of counters and config are
// the ABI between the emitter and the runtime that consumes them.
using RuntimeKind = InstrumentationRuntimeABI::Kind;

TEST(InstrumentationTest, TableStorage) {
  for (auto Kind : {RuntimeKind::FileBacked, RuntimeKind::Loaded}) {
    AArch64TestImage Image;
    Image.addSection(".text", 0x1000).emit(a64::ret());
    ASSERT_TRUE(Image.create());
    auto &BC = Image.getBC();
    InstrumentationRuntimeABI ABI;
    ABI.Layout = Kind;
    BC.setCodeMovementMode(Kind == RuntimeKind::Loaded
                               ? CodeMovementMode::EntryRedirect
                               : CodeMovementMode::Relocations);
    BC.setRuntimeLibrary(std::make_unique<InstrumentationRuntimeLibrary>(ABI));
    ASSERT_EQ(toString(Instrumentation(opts::Instrument).runOnFunctions(BC)),
              "");

    // A file note is reserved now and filled only after final addresses exist.
    auto Note = BC.getUniqueSectionByName(".bolt.instr.tables");
    EXPECT_EQ(bool(Note), Kind == RuntimeKind::FileBacked);
    if (Note) {
      EXPECT_EQ(Note->getELFType(), ELF::SHT_NOTE);
      EXPECT_FALSE(Note->isAllocatable());
      EXPECT_EQ(Note->getSize(), 0u);
    }

    // Loaded tables must already be in the object that will be linked.
    auto Bytes = emitRuntimeData(BC);
    auto Obj = cantFail(
        object::ObjectFile::createObjectFile(Bytes->getMemBufferRef()));
    bool Found = false;
    for (auto &Section : Obj->sections()) {
      if (cantFail(Section.getName()) != ".bolt.instr.tables")
        continue;
      Found = true;
      object::ELFSectionRef ELFSection(Section);
      EXPECT_EQ(ELFSection.getType(), ELF::SHT_PROGBITS);
      EXPECT_EQ(ELFSection.getFlags(), ELF::SHF_ALLOC);
      EXPECT_EQ(Section.getAlignment(), Align(8));
      EXPECT_EQ(cantFail(Section.getContents()), std::string(13, '\0'));
    }
    EXPECT_EQ(Found, Kind == RuntimeKind::Loaded);
  }
}

TEST(InstrumentationTest, CounterPlacement) {
  for (auto Kind : {RuntimeKind::FileBacked, RuntimeKind::Loaded}) {
    AArch64TestImage Image;
    Image.addSection(".text", 0x1000).emit(a64::ret());
    ASSERT_TRUE(Image.create());
    auto &BC = Image.getBC();
    BC.RegularPageSize = 512;
    InstrumentationRuntimeABI ABI;
    ABI.Layout = Kind;
    if (Kind == RuntimeKind::Loaded) {
      BC.setCodeMovementMode(CodeMovementMode::EntryRedirect);
      ABI.SlideWord = "slide";
    }
    auto RT = std::make_unique<InstrumentationRuntimeLibrary>(ABI);
    auto Summary = std::make_unique<InstrumentationSummary>();
    Summary->IndCallCounterFuncPtr = BC.Ctx->getOrCreateSymbol("call");
    Summary->IndTailCallCounterFuncPtr = BC.Ctx->getOrCreateSymbol("tail_call");
    Summary->Counters = {BC.Ctx->getOrCreateSymbol("first"),
                         BC.Ctx->getOrCreateSymbol("second")};
    RT->setSummary(std::move(Summary));
    BC.setRuntimeLibrary(std::move(RT));
    auto Bytes = emitRuntimeData(BC);
    auto Obj = cantFail(
        object::ObjectFile::createObjectFile(Bytes->getMemBufferRef()));
    std::map<std::string, uint64_t> Offsets;
    for (auto &Symbol : Obj->symbols())
      Offsets[cantFail(Symbol.getName()).str()] = cantFail(Symbol.getAddress());
    const uint64_t First = Kind == RuntimeKind::FileBacked ? 0 : 512;
    const uint64_t Config = Kind == RuntimeKind::FileBacked ? 512 : 0;
    EXPECT_EQ(Offsets.at("__bolt_instr_locations"), First);
    EXPECT_EQ(Offsets.at("first"), First);
    EXPECT_EQ(Offsets.at("second"), First + 8);
    EXPECT_EQ(Offsets.at("__bolt_instr_max_size"), Config);
    EXPECT_EQ(Offsets.at("__bolt_instr_sleep_time"), Config + 4);
    EXPECT_EQ(Offsets.count("slide"), Kind == RuntimeKind::Loaded ? 1u : 0u);
    if (Kind == RuntimeKind::Loaded) {
      EXPECT_EQ(Offsets.at("slide"),
                alignTo(Offsets.at("__bolt_instr_use_pid") + 1, 8));
      EXPECT_LE(Offsets.at("slide") + 8, First);
    }

    for (auto &Section : Obj->sections()) {
      if (cantFail(Section.getName()) != ".bolt.instr.counters")
        continue;
      EXPECT_EQ(Section.getAlignment(), Align(512));
      StringRef Data = cantFail(Section.getContents());
      EXPECT_EQ(Data.substr(First, 16), std::string(16, '\0'));
      EXPECT_EQ(Data.size(), Kind == RuntimeKind::Loaded
                                 ? First + 16
                                 : Offsets.at("__bolt_instr_use_pid") + 1);
    }
  }
}

TEST(InstrumentationTest, ProfileEntryAddresses) {
  for (auto Mode :
       {CodeMovementMode::Relocations, CodeMovementMode::EntryRedirect}) {
    AArch64TestImage Image;
    Image.addSection(".text", 0x1000).emit({a64::ret(), a64::ret()});
    ASSERT_TRUE(Image.create());
    auto &BC = Image.getBC();
    BC.setCodeMovementMode(Mode);
    BinaryFunction &Func = Image.addFunction("f", 0x1000, 2);
    Func.addEntryPointAtOffset(4);
    ASSERT_EQ(toString(Func.disassemble()), "");
    ASSERT_EQ(toString(Func.buildCFG(/*AllocatorId=*/0)), "");

    // The secondary entry moves ahead of the primary one. New instrumentation
    // precedes the first original instruction at the primary entry.
    Func.setOutputAddress(0x3000);
    for (auto [Offset, Address] : {std::pair{0, 0x3010}, {4, 0x2000}}) {
      BinaryBasicBlock *BB = Func.getBasicBlockAtOffset(Offset);
      ASSERT_NE(BB, nullptr);
      BB->setOutputStartAddress(Address);
      BB->setOutputEndAddress(Address + 4);
    }
    Func.setEmitted(/*KeepCFG=*/true);

    auto S = std::make_unique<InstrumentationSummary>();
    S->IndCallCounterFuncPtr = BC.Ctx->getOrCreateSymbol("call");
    S->IndTailCallCounterFuncPtr = BC.Ctx->getOrCreateSymbol("tail_call");
    S->IndCallTargetDescriptions = {{{0, 0}, &Func}, {{0, 4}, &Func}};
    FunctionDescription &Desc = S->FunctionDescriptions.emplace_back();
    Desc.Function = &Func;
    Desc.Calls.push_back({{0, 0}, 0, {0, 4}, 0, &Func});
    Desc.EntryNodes = {{0, 0}, {1, 4}};
    S->StringTable.assign("f\0", 2);
    const bool Redirect = Mode == CodeMovementMode::EntryRedirect;
    unittest::TempFile Archive("bolt-runtime", "a", "!<arch>\n",
                               /*Unique=*/true);
    ASSERT_FALSE(Archive.path().empty());
    InstrumentationRuntimeABI ABI;
    ABI.ArchiveName = Archive.path();
    if (Redirect)
      ABI.Layout = RuntimeKind::Loaded;
    auto RT = std::make_unique<InstrumentationRuntimeLibrary>(ABI);
    RT->setSummary(std::move(S));
    BC.setRuntimeLibrary(std::move(RT));
    std::string Tables;
    if (Redirect) {
      auto Bytes = emitRuntimeData(BC);
      auto Obj = cantFail(
          object::ObjectFile::createObjectFile(Bytes->getMemBufferRef()));
      for (auto &Section : Obj->sections())
        if (cantFail(Section.getName()) == ".bolt.instr.tables")
          Tables = cantFail(Section.getContents()).str();
    } else {
      TestLinker Linker;
      BC.getRuntimeLibrary()->link(BC, "bolt", Linker, {});
      EXPECT_EQ(Linker.Lookups, SmallVector<StringRef>(
                                    {"__bolt_instr_fini", "__bolt_instr_start",
                                     "__bolt_instr_clear_counters"}));
      EXPECT_EQ(BC.getRuntimeLibrary()->getRuntimeFiniAddress(), 0x8001u);
      EXPECT_EQ(BC.getRuntimeLibrary()->getRuntimeStartAddress(), 0x8002u);
      auto Section = BC.getUniqueSectionByName(".bolt.instr.tables");
      ASSERT_TRUE(Section);
      DataExtractor Note(Section->getOutputContents(), /*IsLittleEndian=*/true);
      DataExtractor::Cursor Header(0);
      uint32_t NameSize = Note.getU32(Header), DescSize = Note.getU32(Header);
      EXPECT_EQ(Note.getU32(Header),
                BinarySection::NT_BOLT_INSTRUMENTATION_TABLES);
      Note.skip(Header, alignTo(NameSize, 4));
      Tables = Note.getBytes(Header, DescSize).str();
      ASSERT_EQ(toString(Header.takeError()), "");
    }
    ASSERT_FALSE(Tables.empty());
    const uint64_t Primary = Redirect ? 0x1000 : 0x3000;
    const uint64_t Secondary = Redirect ? 0x1004 : 0x2000;
    DataExtractor Data(Tables, /*IsLittleEndian=*/true);
    DataExtractor::Cursor C(0);
    EXPECT_EQ(Data.getU32(C), 0u);  // No indirect call sites.
    EXPECT_EQ(Data.getU32(C), 32u); // Two indirect targets in lookup order.
    for (bool IsPrimary : {Redirect, !Redirect}) {
      Data.skip(C, 4); // String table offset.
      EXPECT_EQ(Data.getU32(C), IsPrimary ? 0u : 4u);
      EXPECT_EQ(Data.getU64(C), IsPrimary ? Primary : Secondary);
    }
    Data.skip(C, 4);               // Function description size.
    EXPECT_EQ(Data.getU32(C), 0u); // No leaves.
    EXPECT_EQ(Data.getU32(C), 0u); // No edges.
    EXPECT_EQ(Data.getU32(C), 1u); // One call to the secondary entry.
    Data.skip(C, 6 * sizeof(uint32_t));
    EXPECT_EQ(Data.getU64(C), Secondary);
    EXPECT_EQ(Data.getU32(C), 2u); // Both entry nodes, in CFG order.
    for (uint64_t Address : {Primary, Secondary}) {
      Data.skip(C, 8); // Node index.
      EXPECT_EQ(Data.getU64(C), Address);
    }
    EXPECT_EQ(toString(C.takeError()), "");
  }
}

TEST(InstrumentationTest, RuntimeEntryHooks) {
  for (auto Kind : {RuntimeKind::FileBacked, RuntimeKind::Loaded}) {
    AArch64TestImage Image;
    Image.addSection(".text", 0x1000).emit(a64::ret());
    ASSERT_TRUE(Image.create());
    auto &BC = Image.getBC();
    // Without LSE the exclusive-increment helper also occupies a slot in the
    // output function order: first for writer-installed hooks, last otherwise.
    SaveAndRestore NoLSE(opts::NoLSEAtomics.getValue(), true);
    BC.StartFunctionAddress = 0x1000;
    Image.addFunction("start", 0x1000, 1).setIgnored();
    InstrumentationRuntimeABI ABI;
    ABI.Layout = Kind;
    BC.setRuntimeLibrary(std::make_unique<InstrumentationRuntimeLibrary>(ABI));
    ASSERT_EQ(toString(Instrumentation(opts::Instrument).runOnFunctions(BC)),
              "");

    SmallVector<StringRef> Names;
    for (const BinaryFunction *F : BC.getInjectedBinaryFunctions())
      Names.push_back(F->getOneName());
    SmallVector<StringRef> Expected = {
        "__bolt_instr_ind_call_handler", "__bolt_instr_ind_call_handler_func",
        "__bolt_instr_ind_tail_call_handler",
        "__bolt_instr_ind_tailcall_handler_func"};
    if (Kind == RuntimeKind::FileBacked)
      Expected.append(
          {"__bolt_num_counters_getter", "__bolt_instr_locations_getter",
           "__bolt_instr_tables_getter", "__bolt_instr_num_funcs_getter",
           "__bolt_start_trampoline", "__bolt_fini_trampoline",
           "__bolt_instr_counter_incr"});
    else
      Expected.insert(Expected.begin(), "__bolt_instr_counter_incr");
    EXPECT_EQ(Names, Expected);
  }
}

} // namespace
#endif
