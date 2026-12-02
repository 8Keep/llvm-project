//===- bolt/Rewrite/MachODyldInfo.cpp - MachO pointers and imports --------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file implements MachODyldInfo, which reads the information that the
// input gives the loader about its pointers and about the functions of other
// images that it uses: the bind and rebase opcodes, the exported symbols, the
// segments that the location of a pointer is relative to, and the stubs.
//
//===----------------------------------------------------------------------===//

#include "bolt/Rewrite/MachODyldInfo.h"
#include "MachODyldInternal.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/BinaryFormat/MachO.h"
#include "llvm/Object/MachO.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/LEB128.h"
#include <algorithm>
#include <cassert>
#include <cstring>
#include <optional>

namespace llvm {
namespace bolt {

namespace {

/// The state of a walk over a stream of opcodes: the segment and the offset
/// of the next pointer, and what the opcodes said about the pointers that
/// they bind.
class FixupProgram {
  ArrayRef<uint64_t> FileSizes;
  function_ref<Error(const MachODyldInfo::Fixup &)> Callback;
  // The size of the file contents of the segment of the next pointer.
  const uint64_t *Seg = nullptr;
  uint64_t Offset = 0;

public:
  /// The fixup that the callback gets. The opcodes of binds set all but the
  /// segment and the offset.
  MachODyldInfo::Fixup Current;

  FixupProgram(ArrayRef<uint64_t> FileSizes,
               function_ref<Error(const MachODyldInfo::Fixup &)> Callback)
      : FileSizes(FileSizes), Callback(Callback) {}

  void reset() {
    Seg = nullptr;
    Current = MachODyldInfo::Fixup();
  }

  Error setSegment(unsigned Index, uint64_t NewOffset) {
    if (Index >= FileSizes.size())
      return dyldError("fixup segment index out of range");
    if (Index == FileSizes.size() - 1)
      return dyldError("fixup segment is __LINKEDIT");
    Seg = &FileSizes[Index];
    if (!fits(NewOffset, PointerSize, *Seg))
      return dyldError("fixup site outside file-backed segment: offset 0x" +
                       Twine::utohexstr(NewOffset));
    Current.Segment = Index;
    Offset = NewOffset;
    return Error::success();
  }

  Error advance(uint64_t Delta) {
    // Apple's ld encodes backward cursor moves as two's-complement ULEBs.
    // The dyld register is unsigned and wraps; validate the resulting offset,
    // rather than rejecting the unsigned carry itself.
    if (!Seg)
      return dyldError("fixup address increment without a segment");
    const uint64_t Next = Offset + Delta;
    if (Next > *Seg)
      return dyldError("fixup address increment outside segment: 0x" +
                       Twine::utohexstr(Next));
    Offset = Next;
    return Error::success();
  }

  Error emit(uint64_t Count, uint64_t Skip, bool Rebase, bool CountedSkip) {
    if (!Seg)
      return dyldError("fixup without a segment");
    // Apple's classic linker (ld64) binds a replaceable symbol twice with
    // DO_BIND_ADD_ADDR_ULEB(-8): the implicit pointer increment and the skip
    // cancel. Apple's ld sorts the binds of a symbol by their addends and steps
    // back further between them. Only the single bind has a wrapping cursor
    // update; counted strides must be positive.
    const bool WrapBind = !Rebase && !CountedSkip && int64_t(Skip) < 0;
    if (!WrapBind && !fits(PointerSize, Skip, UINT64_MAX))
      return dyldError(CountedSkip ? "invalid skip in counted fixup"
                                   : "overflowing rebase skip");
    if (!Count)
      return Error::success();
    if (!fits(Offset, PointerSize, *Seg))
      return dyldError("fixup site outside file-backed segment: offset 0x" +
                       Twine::utohexstr(Offset));
    const uint64_t Step = PointerSize + Skip;
    if (WrapBind) {
      assert(Count == 1 && "single bind opcode");
      if (Offset + Step > *Seg)
        return dyldError("bind cursor increment outside file-backed segment");
    } else {
      // Only the writes have to fit the segment. After the last skipped rebase,
      // LLD can leave the cursor past its end before DONE or a segment reset.
      if (Count - 1 > (*Seg - Offset - PointerSize) / Step ||
          Count > (UINT64_MAX - Offset) / Step)
        return dyldError("fixup repetition exceeds file-backed extent");
    }
    for (uint64_t I = 0; I < Count; ++I, Offset += Step) {
      Current.Offset = Offset;
      if (Error E = Callback(Current))
        return E;
    }
    return Error::success();
  }
};

} // namespace

static Error checkDone(uint8_t Imm, StringRef Remaining) {
  if (Imm || Remaining.find_first_not_of('\0') != StringRef::npos)
    return dyldError("unexpected dyld opcode or data after DONE");
  return Error::success();
}

static Error visitRebases(FixupProgram &State, StringRef In) {
  using namespace MachO;
  bool PointerType = false;
  while (!In.empty()) {
    uint8_t Byte = In.front();
    In = In.drop_front();
    uint8_t Imm = Byte & REBASE_IMMEDIATE_MASK;
    uint64_t Count = 1, Skip = 0, Offset;
    const uint8_t Op = Byte & REBASE_OPCODE_MASK;
    switch (Op) {
    case REBASE_OPCODE_DONE:
      return checkDone(Imm, In);
    case REBASE_OPCODE_SET_TYPE_IMM:
      if (Imm != REBASE_TYPE_POINTER)
        return dyldError(
            "unsupported rebase type (expected an 8-byte pointer)");
      PointerType = true;
      continue;
    case REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB:
      if (!readLEB(In, Offset))
        return dyldError("invalid rebase segment offset");
      if (Error E = State.setSegment(Imm, Offset))
        return E;
      continue;
    case REBASE_OPCODE_ADD_ADDR_ULEB:
      if (Imm || !readLEB(In, Offset))
        return dyldError("invalid rebase address increment");
      if (Error E = State.advance(Offset))
        return E;
      continue;
    case REBASE_OPCODE_ADD_ADDR_IMM_SCALED:
      if (Error E = State.advance(Imm * PointerSize))
        return E;
      continue;
    case REBASE_OPCODE_DO_REBASE_IMM_TIMES:
      Count = Imm;
      break;
    case REBASE_OPCODE_DO_REBASE_ULEB_TIMES:
      if (Imm || !readLEB(In, Count))
        return dyldError("invalid rebase count");
      break;
    case REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB:
      if (Imm || !readLEB(In, Skip))
        return dyldError("invalid rebase skip");
      break;
    case REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB:
      if (Imm || !readLEB(In, Count) || !readLEB(In, Skip))
        return dyldError("invalid rebase repetition");
      break;
    default:
      return dyldError("unsupported rebase opcode " + Twine(unsigned(Byte)));
    }
    if (!PointerType)
      return dyldError("rebase without an 8-byte pointer type");
    if (Error E =
            State.emit(Count, Skip, true,
                       Op == REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB))
      return E;
  }
  // Some producers use DONE only for padding to pointer alignment.
  return Error::success();
}

static Error visitBinds(FixupProgram &State, StringRef In,
                        MachODyldInfo::FixupStream Kind) {
  using namespace MachO;
  const bool Lazy = Kind == MachODyldInfo::FixupStream::LazyBind;
  const bool Weak = Kind == MachODyldInfo::FixupStream::WeakBind;
  bool HasName = false, HasOrdinal = Weak, PointerType = Lazy;
  bool LazyBound = false, InLazyRecord = false;
  while (!In.empty()) {
    uint8_t Byte = In.front();
    In = In.drop_front();
    uint8_t Imm = Byte & BIND_IMMEDIATE_MASK;
    uint8_t Op = Byte & BIND_OPCODE_MASK;
    if (Op == BIND_OPCODE_DONE) {
      if (!Lazy)
        return checkDone(Imm, In);
      if (Imm || (InLazyRecord && !LazyBound))
        return dyldError("incomplete lazy bind record");
      // Each lazy record is independently entered by offset from __stub_helper.
      // Zero bytes between records or at the end are harmless padding.
      State.reset();
      HasName = HasOrdinal = LazyBound = InLazyRecord = false;
      PointerType = true;
      continue;
    }
    InLazyRecord = Lazy;
    if (LazyBound)
      return dyldError("expected DONE after lazy bind");
    uint64_t Count = 1, Skip = 0, Value;
    StringRef Name;
    switch (Op) {
    case BIND_OPCODE_SET_DYLIB_ORDINAL_IMM:
    case BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB:
      Value = Imm;
      if (Weak || (Op == BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB &&
                   (Imm || !readLEB(In, Value))))
        return dyldError("invalid bind dylib ordinal");
      // No image loads that many libraries.
      if (Value > INT32_MAX)
        return dyldError("dylib ordinal out of range: " + Twine(Value));
      State.Current.Ordinal = Value;
      HasOrdinal = true;
      continue;
    case BIND_OPCODE_SET_DYLIB_SPECIAL_IMM:
      if (Weak || (Imm && Imm < 13)) // sign-extended -3, -2, -1, or self (0)
        return dyldError("unsupported special bind ordinal");
      State.Current.Ordinal = Imm ? int8_t(BIND_OPCODE_MASK | Imm) : 0;
      HasOrdinal = true;
      continue;
    case BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM:
      if (Imm & ~(BIND_SYMBOL_FLAGS_WEAK_IMPORT |
                  (Weak ? BIND_SYMBOL_FLAGS_NON_WEAK_DEFINITION : 0)))
        return dyldError("unsupported bind symbol flags");
      if (!readCString(In, Name) || Name.empty())
        return dyldError("invalid bind symbol name");
      // NON_WEAK_DEFINITION alone declares a symbol, not a fixup.
      State.Current.Name = Name;
      State.Current.Flags = Imm;
      HasName = true;
      continue;
    case BIND_OPCODE_SET_TYPE_IMM:
      if (Imm != BIND_TYPE_POINTER)
        return dyldError("unsupported bind type (expected an 8-byte pointer)");
      PointerType = true;
      continue;
    case BIND_OPCODE_SET_ADDEND_SLEB:
      if (Imm || !readLEB(In, Value, /*Signed=*/true))
        return dyldError("invalid bind addend");
      State.Current.Addend = Value;
      continue;
    case BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB:
      if (!readLEB(In, Value))
        return dyldError("invalid bind segment offset");
      if (Error E = State.setSegment(Imm, Value))
        return E;
      continue;
    case BIND_OPCODE_ADD_ADDR_ULEB:
      if (Lazy || Imm || !readLEB(In, Value))
        return dyldError("invalid bind address increment");
      if (Error E = State.advance(Value))
        return E;
      continue;
    case BIND_OPCODE_DO_BIND:
      if (Imm)
        return dyldError("invalid DO_BIND immediate");
      break;
    case BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED:
      if (Lazy)
        return dyldError("unsupported scaled lazy bind");
      Skip = Imm * PointerSize;
      break;
    case BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB:
      if (Lazy || Imm || !readLEB(In, Skip))
        return dyldError("invalid bind skip");
      break;
    case BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB:
      if (Lazy || Imm || !readLEB(In, Count) || !readLEB(In, Skip))
        return dyldError("invalid bind repetition");
      break;
    default: // Includes threaded binding opcodes.
      return dyldError("unsupported bind opcode " + Twine(unsigned(Byte)));
    }
    if (!HasName || !HasOrdinal || !PointerType)
      return dyldError("bind without symbol, ordinal, or 8-byte pointer type");
    if (Error E =
            State.emit(Count, Skip, false,
                       Op == BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB))
      return E;
    LazyBound = Lazy;
  }
  if (InLazyRecord)
    return dyldError("unterminated lazy bind record");
  return Error::success();
}

Error MachODyldInfo::forEachFixup(FixupStream Kind, ArrayRef<uint8_t> Opcodes,
                                  ArrayRef<uint64_t> SegmentFileSizes,
                                  function_ref<Error(const Fixup &)> Callback) {
  FixupProgram State(SegmentFileSizes, Callback);
  if (Kind == FixupStream::Rebase)
    return visitRebases(State, toStringRef(Opcodes));
  return visitBinds(State, toStringRef(Opcodes), Kind);
}

std::optional<MachODyldInfo::ExportedSymbol>
MachODyldInfo::lookupExport(ArrayRef<uint8_t> Trie, StringRef Name) {
  const uint8_t *const Start = Trie.begin();
  const uint8_t *const End = Trie.end();
  const uint8_t *P = Start;
  auto readULEB = [&](uint64_t &Value) {
    unsigned Size = 0;
    const char *Error = nullptr;
    Value = decodeULEB128(P, &Size, End, &Error);
    P += Size;
    return !Error;
  };
  // A walk without a cycle visits a node once.
  for (size_t Steps = 0; P < End && Steps <= Trie.size(); ++Steps) {
    uint64_t TerminalSize;
    if (!readULEB(TerminalSize) || TerminalSize > uint64_t(End - P))
      return std::nullopt;
    // A node without a symbol can have the rest of the name after an edge
    // without a label.
    if (Name.empty() && TerminalSize) {
      ExportedSymbol Symbol;
      if (!readULEB(Symbol.Flags) ||
          (Symbol.Flags & MachO::EXPORT_SYMBOL_FLAGS_REEXPORT) ||
          !readULEB(Symbol.Offset))
        return std::nullopt;
      return Symbol;
    }
    P += TerminalSize;
    if (P == End)
      return std::nullopt;
    // The first edge that matches is taken.
    const uint8_t *Next = nullptr;
    for (unsigned NumChildren = *P++; NumChildren && !Next; --NumChildren) {
      const uint8_t *LabelEnd = std::find(P, End, 0);
      if (LabelEnd == End)
        return std::nullopt;
      const StringRef Label(reinterpret_cast<const char *>(P), LabelEnd - P);
      P = LabelEnd + 1;
      if (!Name.starts_with(Label)) {
        // Skip the offset of a node that is not on the path without decoding
        // it.
        while (P < End && (*P & 0x80))
          ++P;
        if (P == End)
          return std::nullopt;
        ++P;
        continue;
      }
      uint64_t Child;
      if (!readULEB(Child) || !Child || Child >= Trie.size())
        return std::nullopt;
      Name = Name.drop_front(Label.size());
      Next = Start + Child;
    }
    if (!Next)
      return std::nullopt;
    P = Next;
  }
  return std::nullopt;
}

MachODyldInfo::MachODyldInfo(object::MachOObjectFile &Obj) : Obj(Obj) {
  for (const auto &LC : Obj.load_commands()) {
    if (LC.C.cmd != MachO::LC_SEGMENT_64)
      continue;
    const MachO::segment_command_64 Segment = Obj.getSegment64LoadCommand(LC);
    SegmentAddresses.push_back(Segment.vmaddr);
    SegmentFileRanges.emplace_back(Segment.fileoff, Segment.filesize);
  }
}

Error MachODyldInfo::forEachFixup(
    FixupStream Kind, function_ref<Error(const Fixup &)> Callback) const {
  ArrayRef<uint8_t> Opcodes;
  switch (Kind) {
  case FixupStream::Rebase:
    Opcodes = Obj.getDyldInfoRebaseOpcodes();
    break;
  case FixupStream::Bind:
    Opcodes = Obj.getDyldInfoBindOpcodes();
    break;
  case FixupStream::WeakBind:
    Opcodes = Obj.getDyldInfoWeakBindOpcodes();
    break;
  case FixupStream::LazyBind:
    Opcodes = Obj.getDyldInfoLazyBindOpcodes();
    break;
  }
  SmallVector<uint64_t> FileSizes;
  for (const std::pair<uint64_t, uint64_t> &Range : SegmentFileRanges)
    FileSizes.push_back(Range.second);
  return forEachFixup(Kind, Opcodes, FileSizes, Callback);
}

uint64_t MachODyldInfo::getFixupAddress(int32_t SegmentIndex,
                                        uint64_t SegmentOffset) const {
  // The location of a pointer is given relative to the start of its segment,
  // which is not always where the first section of the segment starts.
  if (SegmentIndex < 0 || uint64_t(SegmentIndex) >= SegmentAddresses.size())
    return 0;
  return SegmentAddresses[SegmentIndex] + SegmentOffset;
}

Expected<DenseMap<uint64_t, StringRef>>
MachODyldInfo::getBoundNames(const DenseSet<uint64_t> &Addresses) const {
  DenseMap<uint64_t, StringRef> Names;
  auto setName = [&](uint64_t Address, StringRef Name) {
    if (Addresses.count(Address))
      Names[Address] = Name;
  };
  Error Err = Error::success();
  for (const object::MachOChainedFixupEntry &Fixup : Obj.fixupTable(Err))
    if (Fixup.isBind())
      setName(getFixupAddress(Fixup.segmentIndex(), Fixup.segmentOffset()),
              Fixup.symbolName());
  if (Err)
    return std::move(Err);
  if (Error E = forEachFixup(FixupStream::Bind, [&](const Fixup &Bind) {
        setName(getFixupAddress(Bind.Segment, Bind.Offset), Bind.Name);
        return Error::success();
      }))
    return std::move(E);
  return Names;
}

void MachODyldInfo::forEachImportStub(
    function_ref<void(const ImportStub &)> Callback) const {
  // For each library ordinal, whether the library is a system library.
  std::vector<bool> IsSystemLibrary;
  const bool HasLibraryOrdinals = Obj.getHeader().flags & MachO::MH_TWOLEVEL;
  if (HasLibraryOrdinals) {
    for (const auto &LC : Obj.load_commands()) {
      switch (LC.C.cmd) {
      case MachO::LC_LOAD_DYLIB:
      case MachO::LC_LOAD_WEAK_DYLIB:
      case MachO::LC_REEXPORT_DYLIB:
      case MachO::LC_LOAD_UPWARD_DYLIB:
      case MachO::LC_LAZY_LOAD_DYLIB: {
        const MachO::dylib_command Dylib = Obj.getDylibIDLoadCommand(LC);
        StringRef Name;
        if (Dylib.dylib.name < LC.C.cmdsize)
          Name = StringRef(LC.Ptr + Dylib.dylib.name,
                           strnlen(LC.Ptr + Dylib.dylib.name,
                                   LC.C.cmdsize - Dylib.dylib.name));
        IsSystemLibrary.push_back(Name.starts_with("/usr/lib/") ||
                                  Name.starts_with("/System/Library/"));
        break;
      }
      default:
        break;
      }
    }
  }

  const MachO::dysymtab_command Dysymtab = Obj.getDysymtabLoadCommand();
  for (const object::SectionRef &Section : Obj.sections()) {
    const MachO::section_64 Header =
        Obj.getSection64(Section.getRawDataRefImpl());
    if ((Header.flags & MachO::SECTION_TYPE) != MachO::S_SYMBOL_STUBS ||
        !Header.reserved2)
      continue;
    for (uint64_t Index = 0; Index < Header.size / Header.reserved2; ++Index) {
      if (Header.reserved1 + Index >= Dysymtab.nindirectsyms)
        break;
      const uint32_t SymbolIndex =
          Obj.getIndirectSymbolTableEntry(Dysymtab, Header.reserved1 + Index);
      if (SymbolIndex &
          (MachO::INDIRECT_SYMBOL_LOCAL | MachO::INDIRECT_SYMBOL_ABS))
        continue;
      const object::SymbolRef Symbol = *Obj.getSymbolByIndex(SymbolIndex);
      const MachO::nlist_64 Entry =
          Obj.getSymbol64TableEntry(Symbol.getRawDataRefImpl());
      const unsigned Ordinal = MachO::GET_LIBRARY_ORDINAL(Entry.n_desc);
      ImportStub Stub;
      Stub.Address = Header.addr + Index * Header.reserved2;
      Stub.Size = Header.reserved2;
      Stub.IsSystemImport =
          HasLibraryOrdinals &&
          (Entry.n_type & MachO::N_TYPE) == MachO::N_UNDF && Ordinal >= 1 &&
          Ordinal <= MachO::MAX_LIBRARY_ORDINAL &&
          Ordinal <= IsSystemLibrary.size() && IsSystemLibrary[Ordinal - 1];
      Expected<StringRef> Name = Symbol.getName();
      if (Name)
        Stub.Name = *Name;
      else
        consumeError(Name.takeError());
      Callback(Stub);
    }
  }
}

bool MachODyldInfo::isImportStubCode(StringRef Contents, uint64_t Offset) {
  // The stubs that linkers create load the address of the function into x16
  // and branch there: adrp x16 or ldr x16 with a literal comes first, after
  // a nop in the stubs of older linkers.
  constexpr uint32_t Nop = 0xd503201f;
  constexpr uint32_t AdrpX16Mask = 0x9f00001f, AdrpX16 = 0x90000010;
  constexpr uint32_t LdrX16LiteralMask = 0xff00001f, LdrX16Literal = 0x58000010;
  if (Offset % 4)
    return false;
  for (unsigned I = 0; I < 2 && Offset + 4 <= Contents.size();
       ++I, Offset += 4) {
    const uint32_t Word = support::endian::read32le(Contents.data() + Offset);
    if (I == 0 && Word == Nop)
      continue;
    return (Word & AdrpX16Mask) == AdrpX16 ||
           (Word & LdrX16LiteralMask) == LdrX16Literal;
  }
  return false;
}

} // namespace bolt
} // namespace llvm
