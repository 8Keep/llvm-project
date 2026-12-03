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
#include "llvm/ADT/StringSet.h"
#include "llvm/ExecutionEngine/JITLink/ELF_riscv.h"
#include "llvm/ExecutionEngine/JITLink/JITLink.h"
#include "llvm/ExecutionEngine/JITLink/aarch64.h"
#include "llvm/ExecutionEngine/JITLink/riscv.h"
#include "llvm/ExecutionEngine/JITLink/x86_64.h"
#include "llvm/ExecutionEngine/Orc/Shared/ExecutorAddress.h"
#include "llvm/ExecutionEngine/Orc/Shared/ExecutorSymbolDef.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/MemoryBuffer.h"

#define DEBUG_TYPE "bolt"

namespace llvm {
namespace bolt {

char DuplicateSymbolError::ID = 0;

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

using namespace jitlink;

// This is used only to print relocation names, not to select a linker.
LinkGraph::GetEdgeKindNameFunction edgeNamesFor(const Triple &TT) {
  if (TT.isAArch64())
    return aarch64::getEdgeKindName;
  if (TT.getArch() == Triple::x86_64)
    return x86_64::getEdgeKindName;
  if (TT.isRISCV())
    return riscv::getEdgeKindName;
  return getGenericEdgeKindName;
}

// Copy the loadable part of each graph, retaining symbol identity (especially
// locals and section symbols). Only non-local names participate in resolution
// between objects. Diagnose ambiguous definitions rather than implementing
// general-purpose archive selection, weak coalescing or COMDAT selection.
// The local symbols of the first object keep their names, by which BOLT
// finds them after the link, so such a name is ambiguous too if a non-local
// symbol has it.
Expected<std::unique_ptr<LinkGraph>>
combineObjectGraphs(ArrayRef<std::unique_ptr<LinkGraph>> Inputs) {
  auto &First = *Inputs.front();
  auto G = std::make_unique<LinkGraph>(
      First.getName(), First.getSymbolStringPool(), First.getTargetTriple(),
      First.getPointerSize(), First.getFeatures(),
      edgeNamesFor(First.getTargetTriple()));
  DenseMap<const Block *, Block *> Blocks;
  DenseMap<const Symbol *, Symbol *> Symbols;
  StringMap<Symbol *> Globals, Externals;
  StringSet<> FirstObjectLocals;
  for (auto &S : First.sections())
    if (S.getMemLifetime() != orc::MemLifetime::NoAlloc)
      for (auto *Sym : S.symbols())
        if (Sym->getScope() == Scope::Local && Sym->hasName())
          FirstObjectLocals.insert(*Sym->getName());
  for (auto [I, Input] : llvm::enumerate(Inputs)) {
    SmallVector<Section *> Sections;
    for (auto &S : Input->sections())
      Sections.push_back(&S);
    llvm::sort(Sections, [](const Section *L, const Section *R) {
      return L->getOrdinal() < R->getOrdinal();
    });
    for (Section *SrcSection : Sections) {
      auto &S = *SrcSection;
      if (S.getMemLifetime() == orc::MemLifetime::NoAlloc || S.empty())
        continue;
      StringRef Name =
          I ? G->allocateName(S.getName() + ".bolt.extra." + Twine(I))
            : S.getName();
      if (Name.empty() || G->findSectionByName(Name))
        return make_error<JITLinkError>(
            "invalid or duplicate output section: " + Name);
      auto &Dest = G->createSection(Name, S.getMemProt());
      Dest.setMemLifetime(S.getMemLifetime());
      for (auto *B : S.blocks()) {
        auto *New =
            B->isZeroFill()
                ? &G->createZeroFillBlock(Dest, B->getSize(), B->getAddress(),
                                          B->getAlignment(),
                                          B->getAlignmentOffset())
                : &G->createContentBlock(Dest, B->getContent(), B->getAddress(),
                                         B->getAlignment(),
                                         B->getAlignmentOffset());
        Blocks[B] = New;
      }
      for (auto *Sym : S.symbols()) {
        auto &B = *Blocks.lookup(&Sym->getBlock());
        Symbol **Global = nullptr;
        if (Sym->getScope() != Scope::Local) {
          Global = &Globals[*Sym->getName()];
          if (*Global || FirstObjectLocals.contains(*Sym->getName()))
            return make_error<DuplicateSymbolError>(*Sym->getName());
        }
        const bool Private = I && Sym->getScope() == Scope::Local;
        // Runtime-local labels must neither satisfy external references nor
        // shadow primary function names in BOLT's symbol-address lookup.
        auto &New =
            Sym->hasName() && !Private
                ? G->addDefinedSymbol(B, Sym->getOffset(), Sym->getName(),
                                      Sym->getSize(), Sym->getLinkage(),
                                      Sym->getScope(), Sym->isCallable(), true)
                : G->addAnonymousSymbol(B, Sym->getOffset(), Sym->getSize(),
                                        Sym->isCallable(), true);
        New.setTargetFlags(Sym->getTargetFlags());
        Symbols[Sym] = &New;
        if (Global)
          *Global = &New;
      }
    }
    for (auto *Sym : Input->absolute_symbols()) {
      if (Sym->getScope() != Scope::Local && Globals.count(*Sym->getName()))
        return make_error<DuplicateSymbolError>(*Sym->getName());
      auto &New = G->addAbsoluteSymbol(Sym->getName(), Sym->getAddress(),
                                       Sym->getSize(), Sym->getLinkage(),
                                       Sym->getScope(), true);
      Symbols[Sym] = &New;
      if (Sym->getScope() != Scope::Local)
        Globals[*Sym->getName()] = &New;
    }
  }

  for (auto [Src, Dst] : Blocks) {
    for (const auto &E : Src->edges()) {
      auto &T = E.getTarget();
      auto *Target = Symbols.lookup(&T);
      if (!Target) {
        if (!T.isExternal())
          return make_error<JITLinkError>(
              "allocated section references discarded section " +
              T.getSection().getName());
        StringRef Name = *T.getName();
        Target = Globals.lookup(Name);
        if (!Target) {
          auto &External = Externals[Name];
          if (!External)
            External = &G->addExternalSymbol(T.getName(), T.getSize(),
                                             T.isWeaklyReferenced());
          else if (!T.isWeaklyReferenced())
            External->setWeaklyReferenced(false);
          Target = External;
        }
      }
      Dst->addEdge(E.getKind(), E.getOffset(), *Target, E.getAddend());
    }
  }
  return G;
}

// The memory manager leaves each block's section-relative buffer offset in
// its address. Rebase those exact offsets; never lay the blocks out twice.
Error mapObjectSections(LinkGraph &G, BinaryContext &BC,
                        JITLinkLinker::CheckedSectionsMapper &MapSections) {
  DenseSet<Section *> Mapped;
  SmallVector<std::pair<uint64_t, uint64_t>> Ranges;
  std::string Problem;
  Error MapperError = MapSections([&](const BinarySection &BS,
                                      uint64_t Address) {
    if (!Problem.empty())
      return;
    auto *S = BS.hasValidSectionID() ? G.findSectionByName(BS.getSectionID())
                                     : nullptr;
    if (!S || BS.isLinkOnly() || !Mapped.insert(S).second) {
      Problem = ("invalid or duplicate mapping for " + BS.getName()).str();
      return;
    }
    if ((Address & (BS.getAlignment() - 1)) ||
        BS.getOutputSize() > UINT64_MAX - Address) {
      Problem = ("unaligned or overflowing mapping for " + S->getName()).str();
      return;
    }
    if (BS.getOutputSize())
      Ranges.emplace_back(Address, Address + BS.getOutputSize());
    for (auto *B : S->blocks())
      B->setAddress(B->getAddress() + Address);
  });
  if (MapperError)
    return MapperError;
  if (!Problem.empty())
    return make_error<JITLinkError>(Problem);
  for (auto &S : G.sections()) {
    if (S.empty() || Mapped.contains(&S))
      continue;
    auto BS = BC.getUniqueSectionByName(S.getName());
    if (!BS || !BS->isLinkOnly())
      return make_error<JITLinkError>("unmapped section " + S.getName());
  }
  llvm::sort(Ranges);
  for (size_t I = 1; I < Ranges.size(); ++I)
    if (Ranges[I - 1].second > Ranges[I].first)
      return make_error<JITLinkError>("overlapping sections");
  return Error::success();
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

/// The memory of a link of several objects: one aligned layout for each
/// section.
class GroupedLinkMemory : public jitlink::JITLinkMemoryManager {
  ExecutableFileMemoryManager &MM;

public:
  explicit GroupedLinkMemory(ExecutableFileMemoryManager &MM) : MM(MM) {}

  void allocate(const jitlink::JITLinkDylib *JD, jitlink::LinkGraph &G,
                OnAllocatedFunction OnAllocated) override {
    MM.allocateSections(G, std::move(OnAllocated), /*UseSectionOffsets=*/true);
  }

  void deallocate(std::vector<FinalizedAlloc> Allocs,
                  OnDeallocatedFunction OnDeallocated) override {
    MM.deallocate(std::move(Allocs), std::move(OnDeallocated));
  }
};

} // anonymous namespace

struct JITLinkLinker::Context : jitlink::JITLinkContext {
  JITLinkLinker &Linker;
  jitlink::JITLinkMemoryManager &Memory;
  JITLinkLinker::CheckedSectionsMapper MapSections;
  /// A link of several objects. The sections keep the layout that the memory
  /// manager gave them, and every symbol has to be found.
  const bool Grouped;
  /// The destination of the failure of the link, and the flag that says whether
  /// the link is over: both are read when jitlink::link() returns.
  Error &Failure;
  bool &Done;

  Context(JITLinkLinker &Linker, jitlink::JITLinkMemoryManager &Memory,
          JITLinkLinker::CheckedSectionsMapper MapSections, bool Grouped,
          Error &Failure, bool &Done)
      : JITLinkContext(&Linker.Dylib), Linker(Linker), Memory(Memory),
        MapSections(std::move(MapSections)), Grouped(Grouped), Failure(Failure),
        Done(Done) {}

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
      if (Grouped)
        return mapObjectSections(G, Linker.BC, MapSections);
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

      if (Grouped &&
          Symbol.second == jitlink::SymbolLookupFlags::RequiredSymbol) {
        LC->run(
            make_error<jitlink::JITLinkError>("unresolved symbol: " + SymName));
        return;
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

  Error Failure = linkGraph(
      std::move(*LG),
      [&](SectionMapper MapSection) {
        MapSections(std::move(MapSection));
        return Error::success();
      },
      /*Grouped=*/false);
  if (Failure) {
    errs() << "BOLT-ERROR: JITLink failed: " << Failure << '\n';
    // It is printed. Destroy it: a leak checker reports the payload of a
    // live Error, which is after a tagged pointer, as possibly lost.
    consumeError(std::move(Failure));
    exit(1);
  }
}

Error JITLinkLinker::linkGraph(std::unique_ptr<jitlink::LinkGraph> G,
                               CheckedSectionsMapper MapSections,
                               bool Grouped) {
  assert(!LinkFailed && "a linker cannot be used after a failed link");
  Error Failure = Error::success();
  bool Done = false;
  GroupedLinkMemory GroupedMemory(*MM);
  jitlink::JITLinkMemoryManager &Memory =
      Grouped ? static_cast<jitlink::JITLinkMemoryManager &>(GroupedMemory)
              : *MM;
  jitlink::link(std::move(G),
                std::make_unique<Context>(*this, Memory, std::move(MapSections),
                                          Grouped, Failure, Done));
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
  Error Failure =
      linkGraph(std::move(*G), std::move(MapSections), /*Grouped=*/false);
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

Error JITLinkLinker::loadObjects(
    ArrayRef<MemoryBufferRef> Objects, CheckedSectionsMapper MapSections,
    function_ref<Error(jitlink::LinkGraph &)> Prepare) {
  if (Objects.empty() || !isFresh())
    return make_error<jitlink::JITLinkError>(
        "expected objects and a fresh linker");
  SmallVector<std::unique_ptr<jitlink::LinkGraph>> Inputs;
  for (auto Obj : Objects) {
    auto G = jitlink::createLinkGraphFromObject(Obj, BC.getSymbolStringPool());
    if (!G)
      return G.takeError();
    if ((*G)->getTargetTriple().getArch() != BC.TheTriple->getArch() ||
        (!Inputs.empty() &&
         (*G)->getTargetTriple() != Inputs.front()->getTargetTriple()))
      return make_error<jitlink::JITLinkError>("incompatible target for " +
                                               Obj.getBufferIdentifier());
    Inputs.push_back(std::move(*G));
  }
  auto G = combineObjectGraphs(Inputs);
  if (!G)
    return G.takeError();
  if (Prepare)
    if (Error E = Prepare(**G))
      return E;
  Error Failure =
      linkGraph(std::move(*G), std::move(MapSections), /*Grouped=*/true);
  if (Failure)
    discardFailedLink();
  return Failure;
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
