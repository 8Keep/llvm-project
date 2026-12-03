//===- bolt/Rewrite/JITLinkLinker.cpp - BOLTLinker using JITLink ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "bolt/Rewrite/JITLinkLinker.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryData.h"
#include "bolt/Core/BinarySection.h"
#include "llvm/ExecutionEngine/JITLink/ELF_riscv.h"
#include "llvm/ExecutionEngine/JITLink/JITLink.h"
#include "llvm/ExecutionEngine/Orc/Shared/ExecutorAddress.h"
#include "llvm/ExecutionEngine/Orc/Shared/ExecutorSymbolDef.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/MemoryBuffer.h"

#define DEBUG_TYPE "bolt"

namespace llvm {
namespace bolt {

namespace {

bool hasSymbols(const jitlink::Block &B) {
  return llvm::any_of(B.getSection().symbols(),
                      [&B](const auto &S) { return &S->getBlock() == &B; });
}

/// Liveness in JITLink is based on symbols so sections that do not contain
/// any symbols will always be pruned. This pass adds anonymous symbols to
/// needed sections to prevent pruning.
Error markSectionsLive(jitlink::LinkGraph &G) {
  for (auto &Section : G.sections()) {
    // We only need allocatable sections.
    if (Section.getMemLifetime() == orc::MemLifetime::NoAlloc)
      continue;

    // Skip empty sections.
    if (JITLinkLinker::sectionSize(Section) == 0)
      continue;

    for (auto *Block : Section.blocks()) {
      // No need to add symbols if it already has some.
      if (hasSymbols(*Block))
        continue;

      G.addAnonymousSymbol(*Block, /*Offset=*/0, /*Size=*/0,
                           /*IsCallable=*/false, /*IsLive=*/true);
    }
  }

  return jitlink::markAllSymbolsLive(G);
}

void reassignSectionAddress(jitlink::LinkGraph &LG,
                            const BinarySection &BinSection, uint64_t Address) {
  auto *JLSection = LG.findSectionByName(BinSection.getSectionID());
  assert(JLSection && "cannot find section in LinkGraph");

  auto BlockAddress = Address;
  for (auto *Block : JITLinkLinker::orderedBlocks(*JLSection)) {
    // FIXME it would seem to make sense to align here. However, in
    // non-relocation mode, we simply use the original address of functions
    // which might not be aligned with the minimum alignment used by
    // BinaryFunction (2). Example failing test when aligning:
    // bolt/test/X86/addr32.s
    Block->setAddress(orc::ExecutorAddr(BlockAddress));
    BlockAddress += Block->getSize();
  }
}

} // anonymous namespace

struct JITLinkLinker::Context : jitlink::JITLinkContext {
  JITLinkLinker &Linker;
  jitlink::JITLinkMemoryManager &Memory;
  JITLinkLinker::CheckedSectionsMapper MapSections;
  /// The destination of the failure of the link, and the flag that says whether
  /// the link is over: both are read when jitlink::link() returns.
  Error &Failure;
  bool &Done;

  Context(JITLinkLinker &Linker, jitlink::JITLinkMemoryManager &Memory,
          JITLinkLinker::CheckedSectionsMapper MapSections, Error &Failure,
          bool &Done)
      : JITLinkContext(&Linker.Dylib), Linker(Linker), Memory(Memory),
        MapSections(std::move(MapSections)), Failure(Failure), Done(Done) {}

  ~Context() { Done = true; }

  jitlink::JITLinkMemoryManager &getMemoryManager() override { return Memory; }

  bool shouldAddDefaultTargetPasses(const Triple &TT) const override {
    // The default passes manipulate DWARF sections in a way incompatible with
    // BOLT.
    // TODO check if we can actually use these passes to remove some of the
    // DWARF manipulation done in BOLT.
    return false;
  }

  Error modifyPassConfig(jitlink::LinkGraph &G,
                         jitlink::PassConfiguration &Config) override {
    Config.PrePrunePasses.push_back(markSectionsLive);
    Config.PostAllocationPasses.push_back([this](auto &G) -> Error {
      return MapSections([&G](const BinarySection &Section, uint64_t Address) {
        reassignSectionAddress(G, Section, Address);
      });
    });

    if (G.getTargetTriple().isRISCV()) {
      Config.PostAllocationPasses.push_back(
          jitlink::createRelaxationPass_ELF_riscv());
    }

    return Error::success();
  }

  void notifyFailed(Error Err) override {
    Failure = joinErrors(std::move(Failure), std::move(Err));
  }

  void
  lookup(LookupMap Symbols,
         std::unique_ptr<jitlink::JITLinkAsyncLookupContinuation> LC) override {
    jitlink::AsyncLookupResult AllResults;

    for (const auto &Symbol : Symbols) {
      std::string SymName = (*Symbol.first).str();
      LLVM_DEBUG(dbgs() << "BOLT: looking for " << SymName << "\n");

      if (auto SymInfo = Linker.lookupSymbolInfo(SymName)) {
        LLVM_DEBUG(dbgs() << "Resolved to address 0x"
                          << Twine::utohexstr(SymInfo->Address) << "\n");
        AllResults[Symbol.first] = orc::ExecutorSymbolDef(
            orc::ExecutorAddr(SymInfo->Address), JITSymbolFlags());
        continue;
      }

      if (const BinaryData *I = Linker.BC.getBinaryDataByName(SymName)) {
        uint64_t Address = I->isMoved() && !I->isJumpTable()
                               ? I->getOutputAddress()
                               : I->getAddress();
        LLVM_DEBUG(dbgs() << "Resolved to address 0x"
                          << Twine::utohexstr(Address) << "\n");
        AllResults[Symbol.first] = orc::ExecutorSymbolDef(
            orc::ExecutorAddr(Address), JITSymbolFlags());
        continue;
      }

      if (Linker.BC.isGOTSymbol(SymName)) {
        if (const BinaryData *I = Linker.BC.getGOTSymbol()) {
          uint64_t Address =
              I->isMoved() ? I->getOutputAddress() : I->getAddress();
          LLVM_DEBUG(dbgs() << "Resolved to address 0x"
                            << Twine::utohexstr(Address) << "\n");
          AllResults[Symbol.first] = orc::ExecutorSymbolDef(
              orc::ExecutorAddr(Address), JITSymbolFlags());
          continue;
        }
      }

      LLVM_DEBUG(dbgs() << "Resolved to address 0x0\n");
      AllResults[Symbol.first] =
          orc::ExecutorSymbolDef(orc::ExecutorAddr(0), JITSymbolFlags());
    }

    LC->run(std::move(AllResults));
  }

  Error notifyResolved(jitlink::LinkGraph &G) override {
    for (auto *Symbol : G.defined_symbols()) {
      SymbolInfo Info{Symbol->getAddress().getValue(), Symbol->getSize()};
      auto Name =
          Symbol->hasName() ? (*Symbol->getName()).str() : std::string();
      Linker.Symtab.insert({std::move(Name), Info});
    }

    return Error::success();
  }

  void notifyFinalized(
      jitlink::JITLinkMemoryManager::FinalizedAlloc Alloc) override {
    if (Alloc)
      Linker.Allocs.push_back(std::move(Alloc));
    ++Linker.MM->ObjectsLoaded;
  }
};

JITLinkLinker::JITLinkLinker(BinaryContext &BC,
                             std::unique_ptr<ExecutableFileMemoryManager> MM)
    : BC(BC), MM(std::move(MM)) {}

JITLinkLinker::~JITLinkLinker() { cantFail(MM->deallocate(std::move(Allocs))); }

bool JITLinkLinker::isFresh() const {
  // Only a link gives a section an ID.
  return !MM->ObjectsLoaded && !LinkFailed &&
         llvm::none_of(BC.sections(), [](const BinarySection &Section) {
           return Section.hasValidSectionID();
         });
}

void JITLinkLinker::loadObject(MemoryBufferRef Obj,
                               SectionsMapper MapSections) {
  auto LG = jitlink::createLinkGraphFromObject(Obj, BC.getSymbolStringPool());
  if (auto E = LG.takeError()) {
    errs() << "BOLT-ERROR: JITLink failed: " << E << '\n';
    exit(1);
  }

  if ((*LG)->getTargetTriple().getArch() != BC.TheTriple->getArch()) {
    errs() << "BOLT-ERROR: linking object with arch "
           << (*LG)->getTargetTriple().getArchName()
           << " into context with arch " << BC.TheTriple->getArchName() << "\n";
    exit(1);
  }

  Error Failure = linkGraph(std::move(*LG), [&](SectionMapper MapSection) {
    MapSections(std::move(MapSection));
    return Error::success();
  });
  if (Failure) {
    errs() << "BOLT-ERROR: JITLink failed: " << Failure << '\n';
    // It is printed. Destroy it: a leak checker reports the payload of a
    // live Error, which is after a tagged pointer, as possibly lost.
    consumeError(std::move(Failure));
    exit(1);
  }
}

Error JITLinkLinker::linkGraph(std::unique_ptr<jitlink::LinkGraph> G,
                               CheckedSectionsMapper MapSections) {
  assert(!LinkFailed && "a linker cannot be used after a failed link");
  Error Failure = Error::success();
  bool Done = false;
  jitlink::link(std::move(G),
                std::make_unique<Context>(*this, *MM, std::move(MapSections),
                                          Failure, Done));
  assert(Done && "the link continues after jitlink::link() has returned");
  return Failure;
}

Error JITLinkLinker::linkObject(MemoryBufferRef Obj,
                                CheckedSectionsMapper MapSections) {
  if (!isFresh())
    return make_error<jitlink::JITLinkError>("expected a fresh linker");
  auto G = jitlink::createLinkGraphFromObject(Obj, BC.getSymbolStringPool());
  if (!G)
    return G.takeError();
  if ((*G)->getTargetTriple().getArch() != BC.TheTriple->getArch())
    return make_error<jitlink::JITLinkError>("incompatible target for " +
                                             Obj.getBufferIdentifier());
  // A section gets its name as its ID, by which discardFailedLink() finds
  // the sections of this link. Every section that is not empty can get
  // memory, even one that is not loaded.
  for (const jitlink::Section &S : (*G)->sections())
    if (S.getName().empty() && !S.empty())
      return make_error<jitlink::JITLinkError>("section without a name in " +
                                               Obj.getBufferIdentifier());
  Error Failure = linkGraph(std::move(*G), std::move(MapSections));
  if (Failure)
    discardFailedLink();
  return Failure;
}

void JITLinkLinker::discardFailedLink() {
  LinkFailed = true;
  // The addresses of a link that did not finish.
  Symtab.clear();
  // The linker was fresh, so every section with an ID took part in this
  // link, whose memory is released. No section may point into it.
  for (BinarySection &Section : BC.sections()) {
    if (!Section.hasValidSectionID())
      continue;
    Section.updateContents(nullptr, 0);
    // Only a section of the input has contents that are not from a link. A
    // section that the link registered has the buffer of the link, and one
    // that had a buffer of its own lost it when the link replaced it.
    if (!Section.hasSectionRef())
      Section.clearContents();
  }
}

std::optional<JITLinkLinker::SymbolInfo>
JITLinkLinker::lookupSymbolInfo(StringRef Name) const {
  auto It = Symtab.find(Name.data());
  if (It == Symtab.end())
    return std::nullopt;

  return It->second;
}

SmallVector<jitlink::Block *, 2>
JITLinkLinker::orderedBlocks(const jitlink::Section &Section) {
  SmallVector<jitlink::Block *, 2> Blocks(Section.blocks());
  llvm::sort(Blocks, [](const auto *LHS, const auto *RHS) {
    return LHS->getAddress() < RHS->getAddress();
  });
  return Blocks;
}

size_t JITLinkLinker::sectionSize(const jitlink::Section &Section) {
  size_t Size = 0;

  for (const auto *Block : orderedBlocks(Section)) {
    Size = jitlink::alignToBlock(Size, *Block);
    Size += Block->getSize();
  }

  return Size;
}

} // namespace bolt
} // namespace llvm
