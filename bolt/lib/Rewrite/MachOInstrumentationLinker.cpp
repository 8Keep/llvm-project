//===- MachOInstrumentationLinker.cpp - Link the Mach-O runtime -----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "MachOInstrumentationLinker.h"
#include "MachORewriteInternal.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryData.h"
#include "bolt/Rewrite/JITLinkLinker.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ExecutionEngine/JITLink/aarch64.h"
#include "llvm/Object/ELF.h"
#include "llvm/Support/MemoryBuffer.h"

using namespace llvm;
using namespace llvm::bolt;
using namespace llvm::jitlink;

namespace {

struct AbsoluteDefinition {
  StringRef Name;
  uint64_t Value;
};

// The ELF graph builder parses relocations even in debug sections. Discard
// those relocation tables before graph construction (including kinds the
// AArch64 backend cannot parse), without changing the caller's object.
Expected<MemoryBufferRef>
instrumentationObject(MemoryBufferRef Obj, StringRef ArchivePath,
                      std::unique_ptr<WritableMemoryBuffer> &Copy,
                      SmallVectorImpl<AbsoluteDefinition> &AbsoluteDefinitions,
                      SmallVectorImpl<StringRef> *Undefined) {
  auto File = object::ELF64LEFile::create(Obj.getBuffer());
  if (!File)
    return File.takeError();
  const auto &Header = File->getHeader();
  if (!Header.checkMagic() || Header.getFileClass() != ELF::ELFCLASS64 ||
      !File->isLE() || Header.e_machine != ELF::EM_AARCH64 ||
      Header.e_type != ELF::ET_REL) {
    constexpr StringLiteral Expected =
        "expected a little-endian AArch64 ELF relocatable object";
    if (ArchivePath.empty())
      return make_error<JITLinkError>(Expected + ": " +
                                      Obj.getBufferIdentifier());
    return make_error<JITLinkError>(
        ArchivePath + "(" + Obj.getBufferIdentifier() + "): " + Expected +
        "; use --runtime-instrumentation-lib to specify a Darwin arm64 "
        "runtime built on Linux or an arm64 Mac");
  }
  auto Sections = File->sections();
  if (!Sections)
    return Sections.takeError();
  auto editHeader =
      [&](const object::ELF64LE::Shdr &Sec) -> object::ELF64LE::Shdr & {
    if (!Copy) {
      Copy = WritableMemoryBuffer::getNewUninitMemBuffer(
          Obj.getBufferSize(), Obj.getBufferIdentifier());
      memcpy(Copy->getBufferStart(), Obj.getBufferStart(), Obj.getBufferSize());
    }
    auto Offset = reinterpret_cast<const char *>(&Sec) - Obj.getBufferStart();
    return *reinterpret_cast<object::ELF64LE::Shdr *>(Copy->getBufferStart() +
                                                      Offset);
  };
  StringMap<const object::ELF64LE::Shdr *> FirstByName;
  for (const auto &Sec : *Sections) {
    if (Sec.sh_type == ELF::SHT_NULL)
      continue;
    auto Name = File->getSectionName(Sec);
    if (!Name)
      return Name.takeError();
    if (Sec.sh_type == ELF::SHT_SYMTAB) {
      auto Syms = File->symbols(&Sec);
      if (!Syms)
        return Syms.takeError();
      auto Strings = File->getStringTableForSymtab(Sec, *Sections);
      if (!Strings)
        return Strings.takeError();
      // ELFLinkGraphBuilder omits SHN_ABS definitions. Preserve exported
      // numeric constants for references from the other input objects.
      for (const auto &Sym : *Syms) {
        if (Sym.getBinding() == ELF::STB_LOCAL ||
            (!Sym.isAbsolute() && !Sym.isUndefined()))
          continue;
        auto SymName = Sym.getName(*Strings);
        if (!SymName)
          return SymName.takeError();
        if (Sym.isAbsolute())
          AbsoluteDefinitions.push_back({*SymName, Sym.getValue()});
        else if (Undefined)
          Undefined->push_back(*SymName);
      }
    }
    const bool Alloc = Sec.sh_flags & ELF::SHF_ALLOC;
    auto [First, New] = FirstByName.try_emplace(*Name, &Sec);
    if (!New && ((Sec.sh_flags ^ First->second->sh_flags) & ELF::SHF_ALLOC))
      return make_error<JITLinkError>("inconsistent allocation flags for " +
                                      *Name);
    if (Alloc) {
      if (Sec.sh_type != ELF::SHT_PROGBITS && Sec.sh_type != ELF::SHT_NOBITS)
        return make_error<JITLinkError>("unsupported allocated ELF section: " +
                                        *Name);
      if (Sec.sh_flags & (ELF::SHF_TLS | ELF::SHF_COMPRESSED))
        return make_error<JITLinkError>(
            "unsupported allocated ELF section flags: " + *Name);
      if (Sec.sh_addralign > UINT_MAX ||
          (Sec.sh_addralign && !isPowerOf2_64(Sec.sh_addralign)))
        return make_error<JITLinkError>("invalid alignment for " + *Name);
      if (!Sec.sh_addralign)
        editHeader(Sec).sh_addralign = 1;
      // ELF sections with the same name become blocks of one JITLink section.
      // ET_REL sh_addr is normally zero: give these blocks a stable initial
      // order (input section index), not DenseSet's pointer iteration order.
      if (!New) {
        editHeader(*First->second).sh_addr = First->second - Sections->begin();
        editHeader(Sec).sh_addr = &Sec - Sections->begin();
      }
    }
    if (Sec.sh_type != ELF::SHT_RELA && Sec.sh_type != ELF::SHT_REL &&
        Sec.sh_type != ELF::SHT_CREL)
      continue;
    if (Sec.sh_info >= Sections->size())
      return make_error<JITLinkError>("invalid relocation section index");
    const auto &Fixup = (*Sections)[Sec.sh_info];
    if (!(Fixup.sh_flags & ELF::SHF_ALLOC)) {
      editHeader(Sec).sh_type = ELF::SHT_NULL;
      continue;
    }
    if (Sec.sh_type != ELF::SHT_RELA)
      return make_error<JITLinkError>("expected AArch64 RELA relocations");
    auto Relocs = File->relas(Sec);
    if (!Relocs)
      return Relocs.takeError();
    for (const auto &R : *Relocs) {
      uint32_t Kind = R.getType(false);
      // The ELF backend consumes this marker without creating a graph edge.
      if (Kind == ELF::R_AARCH64_TLSDESC_CALL)
        return make_error<JITLinkError>("unsupported TLS descriptor call");
      size_t Width =
          (Kind == ELF::R_AARCH64_ABS64 || Kind == ELF::R_AARCH64_PREL64) ? 8
                                                                          : 4;
      if (Fixup.sh_type == ELF::SHT_NOBITS || R.r_offset > UINT32_MAX ||
          R.r_offset > Fixup.sh_size || Width > Fixup.sh_size - R.r_offset)
        return make_error<JITLinkError>("relocation outside block in " + *Name);
    }
  }
  return Copy ? Copy->getMemBufferRef() : Obj;
}

// Relocations are checked by kind, not by inspecting words that happen to look
// like pointers (e.g. unslid addresses recorded for profile lookup). JITLink
// checks branch, literal, ADR and ADRP reach at the final mapped addresses.
Error checkInstrumentationEdges(LinkGraph &G, const BinaryContext &BC,
                                const DenseSet<const Symbol *> &Constants) {
  for (auto &S : G.sections()) {
    auto BS = BC.getUniqueSectionByName(S.getName());
    const bool LinkOnly = BS && BS->isLinkOnly();
    const auto WX = orc::MemProt::Write | orc::MemProt::Exec;
    if ((S.getMemProt() & WX) == WX)
      return make_error<JITLinkError>("writable executable section: " +
                                      S.getName());
    for (const auto *B : S.blocks()) {
      for (const auto &E : B->edges()) {
        if (!E.isRelocation())
          continue;
        const auto &T = E.getTarget();
        auto edgeError = [&](const Twine &Why) {
          return make_error<JITLinkError>(
              S.getName() + "+0x" + Twine::utohexstr(E.getOffset()) + ": " +
              G.getEdgeKindName(E.getKind()) + " to " +
              (T.hasName() ? *T.getName() : T.getSection().getName()) + ": " +
              Why);
        };
        if (!LinkOnly && T.isDefined()) {
          auto Dest = BC.getUniqueSectionByName(T.getSection().getName());
          if (Dest && Dest->isLinkOnly())
            return edgeError("target is a link-only section");
        }
        switch (E.getKind()) {
        case aarch64::Delta32:
        case aarch64::Delta64:
        case aarch64::NegDelta32:
        case aarch64::NegDelta64:
          break;
        case aarch64::Branch26PCRel:
        case aarch64::TestAndBranch14PCRel:
        case aarch64::CondBranch19PCRel:
          if (T.isDefined() && (T.getSection().getMemProt() &
                                orc::MemProt::Exec) == orc::MemProt::None)
            return edgeError("branch target is not executable");
          [[fallthrough]];
        case aarch64::LDRLiteral19:
        case aarch64::ADRLiteral21:
        case aarch64::Page21:
        case aarch64::PageOffset12:
          if (B->getAlignment() < 4 ||
              ((B->getAlignmentOffset() + E.getOffset()) & 3))
            return edgeError("unaligned instruction fixup");
          break;
        case aarch64::Pointer32:
        case aarch64::Pointer64:
        case aarch64::MoveWide16:
          if (!LinkOnly && !Constants.contains(&T))
            return edgeError(
                "absolute image address would require a dyld rebase");
          break;
        default:
          return edgeError("unsupported relocation in Mach-O instrumentation "
                           "(no dynamic fixups)");
        }
      }
    }
  }
  return Error::success();
}

// Bind references to absolute constants and to the original image before
// checking whether their relocation kinds are position independent.
Error prepareInstrumentationGraph(LinkGraph &G, const BinaryContext &BC,
                                  ArrayRef<AbsoluteDefinition> Definitions,
                                  ArrayRef<StringRef> NewCodeReferences) {
  DenseSet<const Symbol *> Constants;
  StringSet<> Globals;
  for (auto *S : G.defined_symbols())
    if (S->getScope() != Scope::Local)
      Globals.insert(*S->getName());
  for (auto *S : G.absolute_symbols()) {
    Constants.insert(S);
    if (S->getScope() != Scope::Local)
      Globals.insert(*S->getName());
  }
  for (const auto &Abs : Definitions) {
    if (!Globals.insert(Abs.Name).second)
      return make_error<JITLinkError>("duplicate symbol: " + Abs.Name);
    auto Name = G.intern(Abs.Name);
    auto Address = orc::ExecutorAddr(Abs.Value);
    auto *S = G.findExternalSymbolByName(Name);
    if (S) {
      G.makeAbsolute(*S, Address);
      S->setScope(Scope::Hidden);
    } else {
      S = &G.addAbsoluteSymbol(Name, Address, 0, Linkage::Strong, Scope::Hidden,
                               true);
    }
    Constants.insert(S);
  }
  // The new code refers to a symbol of the image by its name. If an object
  // of the link defines a symbol of this name, the reference would be bound
  // to that one.
  for (StringRef Name : NewCodeReferences)
    if (Globals.contains(Name) && BC.getBinaryDataByName(Name))
      return make_error<JITLinkError>("duplicate symbol: " + Name);
  for (auto *S : SmallVector<Symbol *>(G.external_symbols())) {
    StringRef Name = *S->getName();
    const bool IsZero = Name == "__BOLT_abs_zero";
    const BinaryData *BD = IsZero ? nullptr : BC.getBinaryDataByName(Name);
    if (!IsZero &&
        (!BD || BD->isMoved() || (!BD->getAddress() && !BD->isAbsolute())))
      return make_error<JITLinkError>(
          "unresolved Mach-O instrumentation symbol: " + Name);
    G.makeAbsolute(*S, orc::ExecutorAddr(BD ? BD->getAddress() : 0));
    if (IsZero || BD->isAbsolute())
      Constants.insert(S);
  }
  return checkInstrumentationEdges(G, BC, Constants);
}

} // namespace

Error llvm::bolt::linkMachOInstrumentation(
    JITLinkLinker &Linker, BinaryContext &BC, ArrayRef<MemoryBufferRef> Objects,
    JITLinkLinker::CheckedSectionsMapper MapSections, StringRef ArchivePath) {
  assert(BC.isMachO() && BC.isAArch64());
  auto reject = [](Error E) {
    return createRejection("Mach-O instrumentation: " + toString(std::move(E)));
  };
  SmallVector<std::unique_ptr<WritableMemoryBuffer>> Copies(Objects.size());
  SmallVector<MemoryBufferRef> Inputs;
  SmallVector<AbsoluteDefinition> Definitions;
  // The names that the new code, which is the first object, refers to and
  // does not define.
  SmallVector<StringRef> NewCodeReferences;
  for (auto [I, Obj] : enumerate(Objects)) {
    auto Ref =
        instrumentationObject(Obj, I ? ArchivePath : StringRef(), Copies[I],
                              Definitions, I ? nullptr : &NewCodeReferences);
    if (!Ref)
      return reject(Ref.takeError());
    Inputs.push_back(*Ref);
  }
  // The link starts when the graph is prepared.
  bool Prepared = false;
  auto Prepare = [&](LinkGraph &G) -> Error {
    if (Error E =
            prepareInstrumentationGraph(G, BC, Definitions, NewCodeReferences))
      return E;
    Prepared = true;
    return Error::success();
  };
  Error E = Linker.loadObjects(Inputs, std::move(MapSections), Prepare);
  if (!E || Prepared)
    return E;
  // A function of the input that moves is a local symbol of the new code,
  // which is the first object. The linker reports a symbol of the runtime
  // with its name as a duplicate.
  return reject(std::move(E));
}
