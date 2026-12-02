//===- bolt/Rewrite/MachOWriter.cpp - Read a linked Mach-O image ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "bolt/Rewrite/MachOWriter.h"
#include "MachOWriterDyld.h"
#include "MachOWriterSign.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/BinaryFormat/MachO.h"
#include "llvm/Object/MachO.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/Errc.h"
#include "llvm/Support/LEB128.h"
#include "llvm/Support/MathExtras.h"
#include <algorithm>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

using namespace llvm;
using namespace llvm::bolt;
using namespace llvm::bolt::macho_writer;
using namespace llvm::MachO;
using namespace llvm::support::endian;
using object::MachOObjectFile;

namespace {
Error error(const Twine &Message) {
  return createStringError(errc::invalid_argument, "Mach-O writer: " + Message);
}

std::string commandName(uint32_t Cmd) {
  switch (Cmd) {
#define HANDLE_LOAD_COMMAND(Name, Num, Type)                                   \
  case Name:                                                                   \
    return #Name;
#include "llvm/BinaryFormat/MachO.def"
  case 0x37:
    return "LC_FUNCTION_VARIANTS";
  case 0x38:
    return "LC_FUNCTION_VARIANT_FIXUPS";
  case 0x3a:
    return "LC_LAZY_LOAD_DYLIB_INFO";
  default:
    return ("load command 0x" + Twine::utohexstr(Cmd)).str();
  }
}

bool fits(uint64_t Pos, uint64_t Size, uint64_t Limit) {
  return Pos <= Limit && Size <= Limit - Pos;
}

struct Range {
  uint64_t Begin, End;
  bool overlaps(Range R) const {
    return Begin < End && R.Begin < R.End && Begin < R.End && R.Begin < End;
  }
};

StringRef name(const char (&Field)[16]) {
  return StringRef(Field, 16).split('\0').first;
}

bool isZero(StringRef S) {
  return S.find_first_not_of('\0') == StringRef::npos;
}

// The object reader has checked the command and section records. Keep their
// original bytes, including command-local strings and compatibility fields.
struct Command {
  uint32_t Type;
  std::string Bytes;
  uint32_t u32(unsigned Offset) const {
    return read32le(Bytes.data() + Offset);
  }
};

template <typename T> T get(StringRef Bytes, size_t Off) {
  T Value;
  memcpy(&Value, Bytes.data() + Off, sizeof(T));
  if constexpr (llvm::endianness::native == llvm::endianness::big)
    MachO::swapStruct(Value);
  return Value;
}

// The kind of a table of __LINKEDIT.
enum class Kind {
  Rebase,
  Bind,
  WeakBind,
  LazyBind,
  Fixups,
  Exports,
  SplitInfo,
  Starts,
  DataInCode,
  Symbols,
  Indirect,
  Strings,
  DRs,
  Signature
};

// A table of __LINKEDIT and where a load command names it.
struct Piece {
  Kind K;
  // Index of the load command in Writer::Commands.
  size_t Cmd;
  // Offset in the command of the file offset of the table. The number of
  // its entries follows there.
  unsigned Field;
  // File offset of the table.
  uint32_t Offset;
  // Number of entries.
  uint32_t Count;
  // Size of an entry in bytes; 1 for a table that is measured in bytes.
  uint32_t Stride;
  uint64_t size() const { return uint64_t(Count) * Stride; }
};

struct InputSection {
  section_64 Header;
  // Index of the segment in Writer::Segments.
  size_t SegIndex;
  bool isVirtual() const {
    return isVirtualSection(Header.flags & SECTION_TYPE);
  }
};

class Writer final : public MachOWriter {
  const MachOObjectFile &Obj;
  // The bytes of the input file.
  const StringRef File;
  mach_header_64 Header{};
  // The load commands in the order of the file.
  std::vector<Command> Commands;
  // The segments in the order of their load commands: the commands
  // themselves, and their ranges of addresses and of the file. __LINKEDIT is
  // the last one.
  std::vector<segment_command_64> SegHeaders;
  std::vector<SegmentInfo> Segments;
  // The sections of all segments. The ordinal by which a symbol names its
  // section is the index here plus one.
  std::vector<InputSection> Sections;
  // The tables of __LINKEDIT. parseLinkEdit() sorts them by file offset.
  std::vector<Piece> Pieces;
  // Index of __TEXT in Segments and SegHeaders.
  size_t TextIndex = SIZE_MAX;
  // Index of __LINKEDIT in Segments and SegHeaders.
  size_t LinkIndex = SIZE_MAX;
  // __TEXT,__unwind_info; null if the image has no such section.
  const InputSection *Unwind = nullptr;
  // Mach-O has no field for the segment page size. Use the target's mapping
  // granule and verify it against every segment, not the host's page size.
  static constexpr uint64_t PageSize = 16384;
  // File offset of the first byte after the load commands.
  uint64_t HeaderEnd = 0;
  // entryoff of LC_MAIN, if the image has the command.
  std::optional<uint64_t> Entry;
  // The file range that LC_ENCRYPTION_INFO_64 names, if it is not empty. The
  // bytes are not encrypted: create() rejects an image that says they are.
  std::optional<Range> Crypt;
  // LC_SYMTAB and LC_DYSYMTAB; all zero if the image lacks the command.
  symtab_command Symtab{};
  dysymtab_command Dysymtab{};
  // Number of local symbols. They are the first ones of the symbol table.
  unsigned LocalCount = 0;

  const SegmentInfo &text() const { return Segments[TextIndex]; }
  const SegmentInfo &linkedit() const { return Segments[LinkIndex]; }
  StringRef contents(const Piece &P) const {
    return File.substr(P.Offset, P.size());
  }
  std::optional<uint64_t> fileOffset(uint64_t VA, uint64_t Size) const;
  Error parseCommand(const MachOObjectFile::LoadCommandInfo &L);
  Error parseSegments();
  Error parseLinkEdit();
  Error readSymbols();
  Error readStarts(StringRef Data);
  Error readDataInCode(StringRef Data);

public:
  explicit Writer(const MachOObjectFile &Obj) : Obj(Obj), File(Obj.getData()) {}
  Error parse();
  uint64_t getImageBase() const override { return text().VMAddr; }
  uint64_t getPageSize() const override { return PageSize; }
  uint64_t getNewSegmentAddress() const override { return linkedit().VMAddr; }
};

Error Writer::parseCommand(const MachOObjectFile::LoadCommandInfo &L) {
  size_t I = Commands.size() - 1;
  const Command &C = Commands.back();
  auto add = [&](Kind K, unsigned Field, unsigned Stride = 1) {
    Pieces.push_back({K, I, Field, C.u32(Field), C.u32(Field + 4), Stride});
  };
  switch (C.Type) {
  case LC_SEGMENT_64: {
    auto S = Obj.getSegment64LoadCommand(L);
    if (S.cmdsize != MachOWriter::getSegmentCommandSize(S.nsects))
      return error("unexpected LC_SEGMENT_64 command size");
    if (name(S.segname) == "__BOLT")
      return error("already processed: input contains __BOLT");
    if (name(S.segname) == "__LINKEDIT") {
      if (LinkIndex != SIZE_MAX || S.nsects)
        return error("duplicate __LINKEDIT or __LINKEDIT has sections");
      LinkIndex = Segments.size();
    } else if (name(S.segname) == "__TEXT") {
      if (TextIndex != SIZE_MAX)
        return error("multiple __TEXT segments");
      TextIndex = Segments.size();
    }
    if (!fits(S.vmaddr, S.vmsize, UINT64_MAX) ||
        !fits(S.fileoff, S.filesize, File.size()) || S.filesize > S.vmsize)
      return error("invalid LC_SEGMENT_64 range: " + name(S.segname));
    if (S.flags & (SG_HIGHVM | SG_FVMLIB | SG_PROTECTED_VERSION_1))
      return error("unsupported LC_SEGMENT_64 flags on " + name(S.segname));
    if (S.nsects > UINT8_MAX - Sections.size())
      return error("more than 255 Mach-O sections");
    for (unsigned N = 0; N != S.nsects; ++N) {
      section_64 H = Obj.getSection64(L, N);
      if (H.nreloc || H.reloff)
        return error("unsupported LC_SEGMENT_64 section relocations in " +
                     name(H.sectname));
      if (name(H.segname) != name(S.segname) || H.addr < S.vmaddr ||
          !fits(H.addr - S.vmaddr, H.size, S.vmsize) || H.align >= 63 ||
          (H.size && (H.addr & ((uint64_t(1) << H.align) - 1))))
        return error("invalid section address, alignment or segment name: " +
                     name(H.sectname));
      // dyld ignores the file offset of a section without bytes
      // in the file, and some linkers write one.
      if (!isVirtualSection(H.flags & SECTION_TYPE) &&
          (H.offset < S.fileoff || H.offset - S.fileoff != H.addr - S.vmaddr ||
           !fits(H.offset - S.fileoff, H.size, S.filesize)))
        return error("invalid file range for section " + name(H.sectname));
      Sections.push_back({H, Segments.size()});
    }
    Segments.push_back({S.vmaddr, S.vmsize, S.fileoff, S.filesize});
    SegHeaders.push_back(S);
    break;
  }
  case LC_SYMTAB:
    Symtab = Obj.getSymtabLoadCommand();
    add(Kind::Symbols, offsetof(symtab_command, symoff), sizeof(nlist_64));
    add(Kind::Strings, offsetof(symtab_command, stroff));
    break;
  case LC_DYSYMTAB:
    Dysymtab = Obj.getDysymtabLoadCommand();
    if (Dysymtab.ntoc || Dysymtab.nmodtab || Dysymtab.nextrefsyms ||
        Dysymtab.nextrel || Dysymtab.nlocrel)
      return error("unsupported LC_DYSYMTAB TOC, module, external-reference or "
                   "relocation table");
    add(Kind::Indirect, offsetof(dysymtab_command, indirectsymoff),
        sizeof(uint32_t));
    break;
  case LC_DYLD_INFO:
  case LC_DYLD_INFO_ONLY:
    add(Kind::Rebase, offsetof(dyld_info_command, rebase_off));
    add(Kind::Bind, offsetof(dyld_info_command, bind_off));
    add(Kind::WeakBind, offsetof(dyld_info_command, weak_bind_off));
    add(Kind::LazyBind, offsetof(dyld_info_command, lazy_bind_off));
    add(Kind::Exports, offsetof(dyld_info_command, export_off));
    break;
  case LC_DYLD_CHAINED_FIXUPS:
    add(Kind::Fixups, offsetof(linkedit_data_command, dataoff));
    break;
  case LC_DYLD_EXPORTS_TRIE:
    add(Kind::Exports, offsetof(linkedit_data_command, dataoff));
    break;
  case LC_FUNCTION_STARTS:
    add(Kind::Starts, offsetof(linkedit_data_command, dataoff));
    break;
  case LC_DATA_IN_CODE:
    add(Kind::DataInCode, offsetof(linkedit_data_command, dataoff));
    break;
  case LC_SEGMENT_SPLIT_INFO:
    add(Kind::SplitInfo, offsetof(linkedit_data_command, dataoff));
    break;
  case LC_DYLIB_CODE_SIGN_DRS:
    add(Kind::DRs, offsetof(linkedit_data_command, dataoff));
    break;
  case LC_CODE_SIGNATURE:
    add(Kind::Signature, offsetof(linkedit_data_command, dataoff));
    break;
  case LC_MAIN:
    Entry = Obj.getEntryPointCommand(L).entryoff;
    break;
  case LC_ENCRYPTION_INFO_64: {
    auto E = Obj.getEncryptionInfoCommand64(L);
    if (E.cryptid)
      return error(
          "unsupported encryption (LC_ENCRYPTION_INFO_64 cryptid != 0)");
    if (E.cryptsize)
      Crypt = Range{E.cryptoff, uint64_t(E.cryptoff) + E.cryptsize};
    break;
  }
  case LC_LINKER_OPTION: {
    if (C.Bytes.size() < sizeof(linker_option_command))
      return error("truncated LC_LINKER_OPTION");
    uint32_t Count = C.u32(offsetof(linker_option_command, count));
    StringRef Payload =
        StringRef(C.Bytes).drop_front(sizeof(linker_option_command));
    for (uint32_t N = 0; N != Count; ++N) {
      size_t End = Payload.find('\0');
      if (End == StringRef::npos)
        return error("truncated LC_LINKER_OPTION string");
      Payload = Payload.drop_front(End + 1);
    }
    if (!isZero(Payload))
      return error("unexpected LC_LINKER_OPTION payload");
    break;
  }
  case LC_UUID:
  case LC_ID_DYLIB:
  case LC_BUILD_VERSION:
  case LC_VERSION_MIN_MACOSX:
  case LC_VERSION_MIN_IPHONEOS:
  case LC_VERSION_MIN_TVOS:
  case LC_VERSION_MIN_WATCHOS:
  case LC_SOURCE_VERSION:
  case LC_LOAD_DYLINKER:
  case LC_LOAD_DYLIB:
  case LC_LOAD_WEAK_DYLIB:
  case LC_REEXPORT_DYLIB:
  case LC_LAZY_LOAD_DYLIB:
  case LC_LOAD_UPWARD_DYLIB:
  case LC_RPATH:
  case LC_SUB_FRAMEWORK:
  case LC_SUB_UMBRELLA:
  case LC_SUB_CLIENT:
  case LC_SUB_LIBRARY:
  case LC_DYLD_ENVIRONMENT:
    break;
  default:
    return error("unsupported " + commandName(C.Type));
  }
  return Error::success();
}

Error Writer::parseSegments() {
  if (LinkIndex == SIZE_MAX || TextIndex == SIZE_MAX)
    return error("missing __LINKEDIT or __TEXT segment");
  if (LinkIndex + 1 != Segments.size() ||
      linkedit().FileOff + linkedit().FileSize != File.size())
    return error("__LINKEDIT must be the final segment and end at EOF");
  if (text().FileOff != 0 || text().FileSize < HeaderEnd)
    return error("Mach header and load commands are not backed by __TEXT");
  if (!(SegHeaders[TextIndex].initprot & VM_PROT_READ) ||
      SegHeaders[LinkIndex].initprot != VM_PROT_READ)
    return error("unsupported __TEXT or __LINKEDIT protections");
  std::vector<Range> VM, Disk;
  for (auto [I, S] : enumerate(Segments)) {
    if ((S.VMAddr & (PageSize - 1)) || (S.FileOff & (PageSize - 1)))
      return error("unsupported segment page alignment: " +
                   name(SegHeaders[I].segname));
    if (I != LinkIndex && (S.VMAddr + S.VMSize > linkedit().VMAddr ||
                           S.FileOff + S.FileSize > linkedit().FileOff))
      return error("__LINKEDIT is not last in VM and file order");
    if (S.VMSize)
      VM.push_back({S.VMAddr, S.VMAddr + S.VMSize});
    if (S.FileSize)
      Disk.push_back({S.FileOff, S.FileOff + S.FileSize});
  }
  auto overlaps = [](std::vector<Range> &R) {
    llvm::sort(R, [](Range A, Range B) { return A.Begin < B.Begin; });
    return std::adjacent_find(R.begin(), R.end(), [](Range A, Range B) {
             return A.overlaps(B);
           }) != R.end();
  };
  if (overlaps(VM) || overlaps(Disk))
    return error("overlapping LC_SEGMENT_64 ranges");
  VM.clear();
  for (const InputSection &S : Sections) {
    if ((S.Header.flags & SECTION_TYPE) > LAST_KNOWN_SECTION_TYPE)
      return error("unsupported section type in " + name(S.Header.sectname));
    if (S.Header.size)
      VM.push_back({S.Header.addr, S.Header.addr + S.Header.size});
    if (S.SegIndex != TextIndex)
      continue;
    if (name(S.Header.sectname) == "__unwind_info") {
      if (Unwind || S.isVirtual())
        return error("duplicate or non-file-backed __TEXT,__unwind_info");
      Unwind = &S;
    }
    if (S.Header.size && S.Header.addr - text().VMAddr < HeaderEnd)
      return error("__TEXT section overlaps Mach header/load commands");
  }
  if (overlaps(VM))
    return error("overlapping section address ranges");
  if (Entry && (*Entry < HeaderEnd || *Entry >= text().FileSize ||
                !(SegHeaders[TextIndex].initprot & VM_PROT_EXECUTE)))
    return error("LC_MAIN entryoff is not in __TEXT contents");
  if (Crypt && (Crypt->Begin < HeaderEnd || Crypt->End > text().FileSize))
    return error(
        "unsupported LC_ENCRYPTION_INFO_64 range outside __TEXT contents");
  return Error::success();
}

std::optional<uint64_t> Writer::fileOffset(uint64_t VA, uint64_t Size) const {
  for (const SegmentInfo &S : ArrayRef(Segments).drop_back())
    if (VA >= S.VMAddr && fits(VA - S.VMAddr, Size, S.FileSize))
      return S.FileOff + (VA - S.VMAddr);
  return std::nullopt;
}

Error Writer::readSymbols() {
  if (!Symtab.cmd)
    return Error::success();
  StringRef Strings = File.substr(Symtab.stroff, Symtab.strsize);
  // Every offset through the last NUL has a terminator; avoid searching a
  // potentially shared suffix of the string table once for every symbol.
  size_t LastNul = Strings.rfind('\0');
  auto validString = [&](uint64_t Off) {
    return LastNul != StringRef::npos && Off <= LastNul;
  };
  if (Dysymtab.cmd) {
    uint64_t NExt = uint64_t(Dysymtab.nlocalsym) + Dysymtab.nextdefsym;
    if (Dysymtab.ilocalsym ||
        (Dysymtab.nextdefsym && Dysymtab.iextdefsym != Dysymtab.nlocalsym) ||
        (Dysymtab.nundefsym && Dysymtab.iundefsym != NExt) ||
        NExt + Dysymtab.nundefsym != Symtab.nsyms)
      return error("unsupported non-contiguous LC_DYSYMTAB symbol partitions");
    LocalCount = Dysymtab.nlocalsym;
  }
  for (uint32_t I = 0; I < Symtab.nsyms; ++I) {
    auto S =
        get<nlist_64>(File, Symtab.symoff + uint64_t(I) * sizeof(nlist_64));
    if (!validString(S.n_strx) ||
        (!(S.n_type & N_STAB) && (S.n_type & N_TYPE) == N_INDR &&
         !validString(S.n_value)))
      return error("unterminated LC_SYMTAB string");
    bool Local = (S.n_type & N_STAB) || !(S.n_type & N_EXT);
    if (Dysymtab.cmd) {
      bool Undef =
          (S.n_type & N_TYPE) == N_UNDF || (S.n_type & N_TYPE) == N_PBUD;
      if ((I < LocalCount) != Local ||
          (!Local &&
           (I >= uint64_t(LocalCount) + Dysymtab.nextdefsym) != Undef))
        return error(
            "LC_DYSYMTAB partitions disagree with LC_SYMTAB symbol types");
    } else if (Local) {
      if (I != LocalCount)
        return error("unsupported interleaved local symbols in LC_SYMTAB");
      ++LocalCount;
    }
    const bool SectionSymbol =
        !(S.n_type & N_STAB) && (S.n_type & N_TYPE) == N_SECT;
    if (SectionSymbol ||
        ((S.n_type & N_STAB) && S.n_sect && S.n_type != N_OSO)) {
      auto symbolError = [&](const Twine &Why) {
        StringRef Name = Strings.drop_front(S.n_strx).split('\0').first;
        return error("LC_SYMTAB symbol '" + Name + "' (index " + Twine(I) +
                     ", VA 0x" + Twine::utohexstr(S.n_value) + "): " + Why);
      };
      if (!S.n_sect || S.n_sect > Sections.size())
        return symbolError("invalid n_sect " + Twine(unsigned(S.n_sect)));
      // N_ENSYM ends the stabs of a function. Apple's classic linker (ld64)
      // up to version 760 gives it the size of the function, which is no
      // address; its versions from 857 on and the linker that replaced it
      // give it the address, which N_BNSYM has too.
      if (S.n_type == N_ENSYM)
        continue;
      if (S.n_value >= linkedit().VMAddr &&
          S.n_value - linkedit().VMAddr <= linkedit().VMSize) {
        const section_64 &Sec = Sections[S.n_sect - 1].Header;
        if (!SectionSymbol || !linkedit().VMSize ||
            S.n_value != linkedit().VMAddr || S.n_value < Sec.addr ||
            S.n_value - Sec.addr != Sec.size)
          return symbolError("references __LINKEDIT, not the end of section " +
                             Twine(unsigned(S.n_sect)) + " (" +
                             name(Sec.sectname) + ")");
      }
    }
  }
  if (Error E = Obj.checkSymbolTable())
    return E;
  for (uint32_t I = 0; I < Dysymtab.nindirectsyms; ++I) {
    uint32_t Index =
        read32le(File.data() + Dysymtab.indirectsymoff + uint64_t(I) * 4);
    if (!(Index & (INDIRECT_SYMBOL_LOCAL | INDIRECT_SYMBOL_ABS)) &&
        Index >= Symtab.nsyms)
      return error("LC_DYSYMTAB indirect symbol index outside LC_SYMTAB");
  }
  for (const auto &S : Sections) {
    uint32_t Stride = 0;
    switch (S.Header.flags & SECTION_TYPE) {
    case S_SYMBOL_STUBS:
      Stride = S.Header.reserved2;
      if (!Stride)
        return error("zero indirect symbol stub stride");
      break;
    case S_NON_LAZY_SYMBOL_POINTERS:
    case S_LAZY_SYMBOL_POINTERS:
    case S_LAZY_DYLIB_SYMBOL_POINTERS:
    case S_THREAD_LOCAL_VARIABLE_POINTERS:
      Stride = 8;
      break;
    default:
      continue;
    }
    if (S.Header.size % Stride ||
        !fits(S.Header.reserved1, S.Header.size / Stride,
              Dysymtab.nindirectsyms))
      return error("section indirect symbol range outside LC_DYSYMTAB: " +
                   name(S.Header.sectname));
  }
  return Error::success();
}

Error Writer::readStarts(StringRef Data) {
  if (Data.empty())
    return Error::success();
  uint64_t VA = getImageBase();
  while (!Data.empty()) {
    unsigned N = 0;
    const char *Err = nullptr;
    auto B = arrayRefFromStringRef(Data.take_front(10));
    uint64_t Delta = decodeULEB128(B.begin(), &N, B.end(), &Err);
    if (Err || !fits(VA, Delta, UINT64_MAX))
      return error("invalid LC_FUNCTION_STARTS delta");
    Data = Data.drop_front(N);
    if (!Delta) {
      if (!isZero(Data))
        return error("unexpected bytes after LC_FUNCTION_STARTS terminator");
      return Error::success();
    }
    VA += Delta;
    if (!fileOffset(VA, 1))
      return error("LC_FUNCTION_STARTS address outside image contents");
  }
  return error("missing LC_FUNCTION_STARTS terminator");
}

Error Writer::readDataInCode(StringRef Data) {
  if (Data.size() % sizeof(data_in_code_entry))
    return error("truncated LC_DATA_IN_CODE entry");
  for (size_t I = 0; I != Data.size(); I += sizeof(data_in_code_entry)) {
    auto D = get<data_in_code_entry>(Data, I);
    if (!D.length || D.kind < DICE_KIND_DATA ||
        D.kind > DICE_KIND_ABS_JUMP_TABLE32)
      return error("unsupported LC_DATA_IN_CODE kind or empty range");
    if (!fits(getImageBase(), D.offset, UINT64_MAX))
      return error("LC_DATA_IN_CODE address overflow");
    auto Off = fileOffset(getImageBase() + D.offset, D.length);
    if (!Off || *Off < HeaderEnd)
      return error("LC_DATA_IN_CODE points outside image contents");
  }
  return Error::success();
}

Error Writer::parseLinkEdit() {
  llvm::stable_sort(Pieces, [](const Piece &A, const Piece &B) {
    return A.Offset < B.Offset;
  });
  uint64_t Pos = linkedit().FileOff;
  auto padding = [&](uint64_t End) {
    if (Pos == End)
      return true;
    // A run of zeros is not itself a format description. Require the gap
    // to lead to an actual alignment boundary (including page alignment).
    for (uint64_t Align = 2; Align <= PageSize; Align *= 2)
      if (alignToPowerOf2(Pos, Align) == End)
        return isZero(File.slice(Pos, End));
    return false;
  };
  DyldReferences Refs;
  for (Piece &P : Pieces) {
    if (P.size() && (Pos > P.Offset || !fits(P.Offset, P.size(), File.size())))
      return error("overlapping or out-of-range __LINKEDIT piece: " +
                   commandName(Commands[P.Cmd].Type));
    if (P.size()) {
      if (!padding(P.Offset))
        return error(
            "unclaimed bytes in __LINKEDIT (not zero alignment padding)");
      Pos = P.Offset + P.size();
    } else if (P.Offset &&
               (P.Offset < linkedit().FileOff || P.Offset > File.size()))
      return error("empty __LINKEDIT piece has invalid offset: " +
                   commandName(Commands[P.Cmd].Type));
    StringRef B = contents(P);
    switch (P.K) {
    case Kind::Starts:
      if (Error E = readStarts(B))
        return E;
      break;
    case Kind::DataInCode:
      if (Error E = readDataInCode(B))
        return E;
      break;
    case Kind::Fixups: {
      auto Fixups =
          rewriteChainedFixups(B, File, Segments, getImageBase(), 0, Refs);
      if (!Fixups)
        return Fixups.takeError();
      break;
    }
    case Kind::Rebase:
    case Kind::Bind:
    case Kind::WeakBind:
    case Kind::LazyBind:
      if (!B.empty())
        if (Error E = collectDyldInfo(P.Field, B, File, Segments,
                                      getImageBase(), Refs))
          return E;
      break;
    case Kind::Exports: {
      DyldReferences Exports;
      auto Used = collectExportTrie(B, File, Segments, getImageBase(), Exports);
      if (!Used)
        return Used.takeError();
      break;
    }
    case Kind::Signature: {
      auto Info = readSigningInfo(B);
      if (!Info)
        return Info.takeError();
      break;
    }
    default:
      break;
    }
  }
  if (!padding(File.size()))
    return error("unclaimed trailing bytes in __LINKEDIT");
  for (uint64_t Off : Refs.Sites)
    if (Off < HeaderEnd || !fits(Off, 8, linkedit().FileOff))
      return error("fixup inside headers or __LINKEDIT");
  return readSymbols();
}

Error Writer::parse() {
  if (Obj.getMachOFilesetEntryOffset())
    return error("unsupported fileset entry");
  if (!Obj.is64Bit() || !Obj.isLittleEndian())
    return error("unsupported input: expected 64-bit little-endian Mach-O");
  Header = Obj.getHeader64();
  if (Header.magic != MH_MAGIC_64 || File.size() > UINT32_MAX)
    return error("unsupported Mach-O magic or file larger than 4 GiB");
  if (Header.filetype != MH_EXECUTE && Header.filetype != MH_DYLIB &&
      Header.filetype != MH_BUNDLE)
    return error("unsupported Mach-O file type " + Twine(Header.filetype));
  if (Header.cputype != CPU_TYPE_ARM64)
    return error("unsupported Mach-O CPU type");
  uint32_t Subtype = Header.cpusubtype & ~CPU_SUBTYPE_MASK;
  if (Subtype != CPU_SUBTYPE_ARM64_ALL && Subtype != CPU_SUBTYPE_ARM64_V8)
    return error("unsupported arm64e or unknown arm64 subtype");
  if (Header.flags & (MH_DYLIB_IN_CACHE | MH_PREBOUND | MH_SPLIT_SEGS))
    return error("unsupported shared-cache, prebound or split-segment image");
  HeaderEnd = sizeof(Header) + uint64_t(Header.sizeofcmds);
  uint64_t Pos = sizeof(Header);
  for (const auto &L : Obj.load_commands()) {
    if (L.C.cmdsize < sizeof(load_command) ||
        !fits(Pos, L.C.cmdsize, HeaderEnd) ||
        !fits(Pos, L.C.cmdsize, File.size()) || L.Ptr != File.data() + Pos)
      return error("invalid load command bounds");
    Commands.push_back({L.C.cmd, File.substr(Pos, L.C.cmdsize).str()});
    if (Error E = parseCommand(L))
      return E;
    Pos += L.C.cmdsize;
  }
  if (Pos != HeaderEnd)
    return error("load command sizes do not match sizeofcmds");
  if (Error E = parseSegments())
    return E;
  return parseLinkEdit();
}

} // namespace

MachOWriter::~MachOWriter() = default;

Expected<std::unique_ptr<MachOWriter>>
MachOWriter::create(const MachOObjectFile &Obj) {
  auto W = std::make_unique<Writer>(Obj);
  if (Error E = W->parse())
    return std::move(E);
  return std::move(W);
}

uint64_t MachOWriter::getSegmentCommandSize(unsigned NumSections) {
  return sizeof(segment_command_64) +
         uint64_t(NumSections) * sizeof(section_64);
}
