//===- MachOInstrumentationHooks.cpp - Mach-O startup hook ----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "MachOInstrumentationHooks.h"
#include "MachOWriterDyld.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/Twine.h"
#include "llvm/BinaryFormat/MachO.h"
#include "llvm/Object/MachO.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/Errc.h"
#include "llvm/Support/LEB128.h"
#include "llvm/Support/MathExtras.h"
#include <algorithm>
#include <cassert>
#include <cstring>
#include <optional>

using namespace llvm;
using namespace llvm::bolt;
using namespace llvm::bolt::macho_hooks;

//===----------------------------------------------------------------------===//
// The imports that make the exit routine run
//===----------------------------------------------------------------------===//

namespace {

/// Libraries whose atexit, __cxa_atexit and exit are the functions of the C
/// library. libSystem re-exports them from libsystem_c.
bool isSystemLibrary(StringRef InstallName) {
  return InstallName == "/usr/lib/libSystem.B.dylib" ||
         InstallName == "/usr/lib/system/libsystem_c.dylib";
}

/// The functions through which the exit routine is registered or before which
/// it is called, and the function of dyld that binds a lazy pointer.
enum class SymbolKind : uint8_t {
  None,
  AtExit,
  CxaAtExit,
  Exit,
  PosixExit,
  Binder
};

SymbolKind getSymbolKind(StringRef SymbolName, bool IncludePosixExit) {
  if (SymbolName == "_atexit")
    return SymbolKind::AtExit;
  if (SymbolName == "___cxa_atexit")
    return SymbolKind::CxaAtExit;
  // The C function exit(). The symbol __exit is the function _exit(), which
  // ends the process without running anything.
  if (SymbolName == "_exit")
    return SymbolKind::Exit;
  if (SymbolName == "__exit" && IncludePosixExit)
    return SymbolKind::PosixExit;
  if (SymbolName == "dyld_stub_binder")
    return SymbolKind::Binder;
  return SymbolKind::None;
}

class ImportFinder {
  struct Segment {
    uint64_t Address;
    uint64_t Size;
    uint64_t FileOffset;
    uint64_t FileSize;
    bool Executable;
  };

  /// A section whose entries the indirect symbol table assigns to symbols.
  struct Section {
    std::string Name;
    uint64_t Address;
    uint64_t Size;
    uint64_t FileOffset;
    uint32_t Type;
    /// Index of the indirect symbol of the first entry.
    uint32_t FirstIndirect;
    uint32_t EntrySize;
    bool Executable;
  };

  struct Symbol {
    StringRef Name;
    uint8_t Type;
    uint16_t Desc;
    uint64_t Value;
  };

  /// An import of one of the functions that passed the checks of the symbol
  /// and of the section.
  struct Candidate {
    SymbolKind Kind;
    ImportAccess Access;
    /// The stub or the pointer.
    uint64_t Address;
    /// The pointer that holds the address of the function.
    uint64_t Pointer = 0;
    bool IsLazyPointer = false;
    bool IsWeak = false;
    int Ordinal = 0;
    StringRef Symbol;
    const Section *Sec;
    const Section *PointerSec;
    /// The findings of the bind information about Pointer.
    unsigned NumBinds = 0;
    unsigned NumOtherWrites = 0;
    /// True if dyld binds Pointer when its stub is used for the first time.
    bool IsBoundLazily = false;
    /// One exact classic rebase may initialize a lazily bound pointer.
    bool HasInitialRebase = false;
    /// A competing rebase was counted in NumOtherWrites.
    bool HasOtherRebase = false;
  };

  /// The action of dyld at an address: it binds a pointer when it loads the
  /// image, or when its stub is used for the first time, it adds the slide of
  /// the image to a pointer, or something else.
  enum class FixupKind { Bind, LazyBind, Rebase, Other };

  object::MachOObjectFile &Obj;
  ExitHookPlan &Plan;
  /// Look for the stubs of _exit() as well.
  const bool IncludePosixExit;
  StringRef Data;
  MachO::symtab_command Symtab;
  MachO::dysymtab_command Dysymtab;
  SmallVector<Segment, 8> Segments;
  /// Address of the Mach-O header: where the segment __TEXT starts.
  std::optional<uint64_t> ImageBase;
  std::vector<Section> Sections;
  /// Install names by library ordinal - 1.
  std::vector<StringRef> Libraries;
  std::vector<Candidate> Candidates;
  /// Addresses that dyld binds to exit() and to _exit() of the system
  /// library.
  std::vector<uint64_t> ExitBinds;
  std::vector<uint64_t> PosixExitBinds;
  bool FoundRegistration = false;
  bool FoundExitStub = false;
  bool FoundPosixExitStub = false;
  /// The notes of the plan about exit() and about _exit().
  std::vector<std::string> ExitNotes;
  std::vector<std::string> PosixExitNotes;

  /// Notes about exit() and _exit() become those of the plan, all others are
  /// those of the import. A problem with the binder is reported for the stub
  /// that needs it.
  void note(const Twine &Message, SymbolKind Kind = SymbolKind::None) {
    if (Kind == SymbolKind::Binder)
      return;
    (Kind == SymbolKind::Exit        ? ExitNotes
     : Kind == SymbolKind::PosixExit ? PosixExitNotes
                                     : Plan.Import.Notes)
        .push_back(Message.str());
  }

  static std::string hex(uint64_t Value) {
    return "0x" + Twine::utohexstr(Value).str();
  }

  static std::string describe(const Candidate &C) {
    return (C.Symbol + ": the " +
            (C.Access == ImportAccess::Stub ? "stub" : "pointer") + " at " +
            hex(C.Address) + " in " + C.Sec->Name + " ")
        .str();
  }

  bool isSystemOrdinal(int Ordinal) const {
    return Ordinal >= 1 && size_t(Ordinal) <= Libraries.size() &&
           isSystemLibrary(Libraries[Ordinal - 1]);
  }

  /// Return the address of the pointer at \p Offset in the segment with the
  /// index \p Index, as bind information gives it, if the segment has it.
  std::optional<uint64_t> getAddress(uint64_t Index, uint64_t Offset) const {
    if (Index >= Segments.size())
      return std::nullopt;
    const Segment &Seg = Segments[Index];
    if (Offset >= Seg.Size || Seg.Size - Offset < 8 ||
        Seg.Address + Offset < Seg.Address)
      return std::nullopt;
    return Seg.Address + Offset;
  }

  bool readLoadCommands();
  std::optional<uint32_t> readIndirectSymbol(uint64_t Index) const;
  std::optional<Symbol> readSymbol(uint32_t Index) const;
  const char *getContents(uint64_t Address, uint64_t Size, bool IsCode) const;
  const Section *findPointerSection(uint64_t Address) const;
  std::optional<uint64_t> readStubPointer(const Section &Sec,
                                          uint64_t Address) const;
  bool isLazyBindOf(const Candidate &C, uint64_t Offset) const;
  const char *checkStubHelper(const Candidate &C) const;
  bool hasValidStubHelper(const Candidate &C);
  void addCandidates(const Section &Sec);
  void recordFixup(uint64_t Address, FixupKind Kind, StringRef SymbolName,
                   int Ordinal, int64_t Addend, uint32_t Flags);
  void readOpcodes(bool IsLazy);
  void readSites(bool IsRebase);
  void readBindInformation();
  bool isBound(const Candidate &C);
  void selectImport();
  void selectExitStubs(SymbolKind Kind);

public:
  ImportFinder(object::MachOObjectFile &Obj, ExitHookPlan &Plan,
               bool IncludePosixExit)
      : Obj(Obj), Plan(Plan), IncludePosixExit(IncludePosixExit),
        Data(Obj.getData()), Symtab(Obj.getSymtabLoadCommand()),
        Dysymtab(Obj.getDysymtabLoadCommand()) {}

  void run();
};

bool ImportFinder::readLoadCommands() {
  const MachO::mach_header &Header = Obj.getHeader();
  if (!Obj.is64Bit() || !Obj.isLittleEndian() ||
      Header.cputype != MachO::CPU_TYPE_ARM64 ||
      (Header.cpusubtype & ~MachO::CPU_SUBTYPE_MASK) ==
          MachO::CPU_SUBTYPE_ARM64E) {
    note("not an arm64 image");
    return false;
  }
  if (!(Header.flags & MachO::MH_TWOLEVEL) ||
      Header.flags & MachO::MH_FORCE_FLAT) {
    note("the image does not use two-level namespaces: the library of an "
         "import is not known");
    return false;
  }

  for (const object::MachOObjectFile::LoadCommandInfo &LC :
       Obj.load_commands()) {
    switch (LC.C.cmd) {
    case MachO::LC_SEGMENT_64: {
      MachO::segment_command_64 Seg = Obj.getSegment64LoadCommand(LC);
      const bool Executable = Seg.initprot & MachO::VM_PROT_EXECUTE;
      Segments.push_back(
          {Seg.vmaddr, Seg.vmsize, Seg.fileoff, Seg.filesize, Executable});
      StringRef SegName(Seg.segname, strnlen(Seg.segname, sizeof(Seg.segname)));
      if (SegName == "__TEXT" && !ImageBase)
        ImageBase = Seg.vmaddr;
      for (uint32_t I = 0; I < Seg.nsects; ++I) {
        MachO::section_64 Sec = Obj.getSection64(LC, I);
        const uint32_t Type = Sec.flags & MachO::SECTION_TYPE;
        if (Type != MachO::S_SYMBOL_STUBS &&
            Type != MachO::S_NON_LAZY_SYMBOL_POINTERS &&
            Type != MachO::S_LAZY_SYMBOL_POINTERS)
          continue;
        StringRef SecName(Sec.sectname,
                          strnlen(Sec.sectname, sizeof(Sec.sectname)));
        Section S;
        S.Name = (SegName + "," + SecName).str();
        S.Address = Sec.addr;
        S.Size = Sec.size;
        S.FileOffset = Sec.offset;
        S.Type = Type;
        S.FirstIndirect = Sec.reserved1;
        S.EntrySize = Type == MachO::S_SYMBOL_STUBS ? Sec.reserved2 : 8;
        S.Executable = Executable;
        if (S.EntrySize == 0 || S.Address + S.Size < S.Address)
          continue;
        Sections.push_back(std::move(S));
      }
      break;
    }
    case MachO::LC_LAZY_LOAD_DYLIB:
      note("cannot establish library ordinals for an image with "
           "LC_LAZY_LOAD_DYLIB");
      return false;
    case MachO::LC_LOAD_DYLIB:
    case MachO::LC_LOAD_WEAK_DYLIB:
    case MachO::LC_REEXPORT_DYLIB:
    case MachO::LC_LOAD_UPWARD_DYLIB: {
      // These are the commands that have a library ordinal, in this order.
      StringRef Name;
      if (LC.C.cmdsize >= sizeof(MachO::dylib_command)) {
        const uint32_t NameOffset = support::endian::read32le(
            LC.Ptr + offsetof(MachO::dylib_command, dylib.name));
        if (NameOffset < LC.C.cmdsize)
          Name = StringRef(
              LC.Ptr + NameOffset,
              strnlen(LC.Ptr + NameOffset, LC.C.cmdsize - NameOffset));
      }
      Libraries.push_back(Name);
      break;
    }
    default:
      break;
    }
  }
  return true;
}

std::optional<uint32_t> ImportFinder::readIndirectSymbol(uint64_t Index) const {
  if (Index >= Dysymtab.nindirectsyms)
    return std::nullopt;
  const uint64_t Offset = Dysymtab.indirectsymoff + Index * sizeof(uint32_t);
  if (Offset > Data.size() || Data.size() - Offset < sizeof(uint32_t))
    return std::nullopt;
  return support::endian::read32le(Data.data() + Offset);
}

std::optional<ImportFinder::Symbol>
ImportFinder::readSymbol(uint32_t Index) const {
  if (Index >= Symtab.nsyms)
    return std::nullopt;
  const uint64_t Offset =
      Symtab.symoff + uint64_t(Index) * sizeof(MachO::nlist_64);
  if (Offset > Data.size() || Data.size() - Offset < sizeof(MachO::nlist_64))
    return std::nullopt;
  if (Symtab.stroff > Data.size() ||
      Data.size() - Symtab.stroff < Symtab.strsize)
    return std::nullopt;
  const char *Entry = Data.data() + Offset;
  const uint32_t NameOffset = support::endian::read32le(Entry);
  if (NameOffset >= Symtab.strsize)
    return std::nullopt;
  StringRef Name =
      Data.substr(Symtab.stroff, Symtab.strsize).substr(NameOffset);
  Symbol S;
  S.Name = Name.substr(0, Name.find('\0'));
  S.Type = Entry[offsetof(MachO::nlist_64, n_type)];
  S.Desc = support::endian::read16le(Entry + offsetof(MachO::nlist_64, n_desc));
  S.Value =
      support::endian::read64le(Entry + offsetof(MachO::nlist_64, n_value));
  return S;
}

/// Return the \p Size bytes that the file has for \p Address, or nullptr.
/// With \p IsCode they have to be instructions of an executable segment.
const char *ImportFinder::getContents(uint64_t Address, uint64_t Size,
                                      bool IsCode) const {
  for (const Segment &Seg : Segments) {
    if (Address < Seg.Address || Address - Seg.Address >= Seg.FileSize ||
        Seg.FileSize - (Address - Seg.Address) < Size)
      continue;
    const uint64_t Offset = Seg.FileOffset + (Address - Seg.Address);
    if (Offset < Seg.FileOffset || Offset > Data.size() ||
        Data.size() - Offset < Size)
      return nullptr;
    if (IsCode && (!Seg.Executable || Address % 4))
      return nullptr;
    return Data.data() + Offset;
  }
  return nullptr;
}

/// Return the section with symbol pointers that has a pointer at \p Address.
const ImportFinder::Section *
ImportFinder::findPointerSection(uint64_t Address) const {
  for (const Section &Sec : Sections)
    if (Sec.Type != MachO::S_SYMBOL_STUBS && Address >= Sec.Address &&
        Address - Sec.Address < Sec.Size &&
        Sec.Size - (Address - Sec.Address) >= 8 &&
        (Address - Sec.Address) % 8 == 0)
      return &Sec;
  return nullptr;
}

/// Return the address of the pointer that the two instructions \p Code at
/// \p Address load into x16, if they are what linkers emit for arm64:
///   adrp x16, pointer@PAGE
///   ldr  x16, [x16, pointer@PAGEOFF]
/// or the shorter form that Apple's classic linker (ld64) emits if the pointer
/// is within 1 MiB of the code:
///   nop
///   ldr  x16, pointer
static std::optional<uint64_t> readPointerLoad(const char *Code,
                                               uint64_t Address) {
  const uint32_t First = support::endian::read32le(Code);
  const uint32_t Ldr = support::endian::read32le(Code + 4);
  // A PC-relative load of 64 bits.
  if (First == 0xd503201f && (Ldr & 0xff00001f) == 0x58000010)
    return Address + 4 + uint64_t(SignExtend64<21>((Ldr >> 5 & 0x7ffff) << 2));
  if ((First & 0x9f00001f) != 0x90000010 || (Ldr & 0xffc003ff) != 0xf9400210)
    return std::nullopt;
  const int64_t Pages =
      SignExtend64<21>(((First >> 5) & 0x7ffff) << 2 | ((First >> 29) & 3));
  return (Address & ~0xfffULL) + (uint64_t(Pages) << 12) +
         ((Ldr >> 10) & 0xfff) * 8;
}

/// Return the address of the pointer that the stub at \p Address loads and
/// jumps to, if the stub has the code that linkers emit for arm64: one of the
/// loads of readPointerLoad(), then
///   br   x16
std::optional<uint64_t> ImportFinder::readStubPointer(const Section &Sec,
                                                      uint64_t Address) const {
  const uint64_t Offset = Sec.FileOffset + (Address - Sec.Address);
  if (Sec.EntrySize < 12 || Offset > Data.size() || Data.size() - Offset < 12)
    return std::nullopt;
  const char *Code = Data.data() + Offset;
  if (support::endian::read32le(Code + 8) != 0xd61f0200)
    return std::nullopt;
  return readPointerLoad(Code, Address);
}

/// Return true if the lazy bind information has at \p Offset what linkers
/// emit to bind the pointer of \p C to its symbol and nothing else: the
/// address, the library and the name without flags, each once, then
/// BIND_OPCODE_DO_BIND and the end of the record. dyld reads a record from
/// its offset up to the first BIND_OPCODE_DO_BIND; linkers end a record with
/// BIND_OPCODE_DONE.
bool ImportFinder::isLazyBindOf(const Candidate &C, uint64_t Offset) const {
  ArrayRef<uint8_t> Opcodes = Obj.getDyldInfoLazyBindOpcodes();
  std::optional<uint64_t> Address;
  std::optional<StringRef> Name;
  std::optional<uint64_t> Ordinal;
  while (Offset < Opcodes.size()) {
    const uint8_t Opcode = Opcodes[Offset] & MachO::BIND_OPCODE_MASK;
    const uint8_t Immediate = Opcodes[Offset] & MachO::BIND_IMMEDIATE_MASK;
    ++Offset;
    auto readULEB = [&]() -> std::optional<uint64_t> {
      unsigned Size = 0;
      const char *Error = nullptr;
      const uint64_t Value =
          decodeULEB128(Opcodes.data() + Offset, &Size, Opcodes.end(), &Error);
      if (Error)
        return std::nullopt;
      Offset += Size;
      return Value;
    };
    switch (Opcode) {
    case MachO::BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB: {
      std::optional<uint64_t> SegmentOffset = readULEB();
      if (Address || !SegmentOffset)
        return false;
      Address = getAddress(Immediate, *SegmentOffset);
      if (!Address)
        return false;
      break;
    }
    case MachO::BIND_OPCODE_SET_DYLIB_ORDINAL_IMM:
      if (Ordinal)
        return false;
      Ordinal = Immediate;
      break;
    case MachO::BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB:
      if (Ordinal)
        return false;
      Ordinal = readULEB();
      if (!Ordinal)
        return false;
      break;
    case MachO::BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM: {
      StringRef Rest(reinterpret_cast<const char *>(Opcodes.data()) + Offset,
                     Opcodes.size() - Offset);
      const size_t Length = Rest.find('\0');
      // The immediate value has the flags of the symbol.
      if (Name || Immediate || Length == StringRef::npos)
        return false;
      Name = Rest.substr(0, Length);
      Offset += Length + 1;
      break;
    }
    case MachO::BIND_OPCODE_DO_BIND:
      if (Offset != Opcodes.size() &&
          Opcodes[Offset] != MachO::BIND_OPCODE_DONE)
        return false;
      return Address && Name && Ordinal && *Address == C.Pointer &&
             *Name == C.Symbol && C.Ordinal >= 0 &&
             *Ordinal == uint64_t(C.Ordinal);
    default:
      // An addend, a type, a special library or anything else.
      return false;
    }
  }
  return false;
}

/// Check that the lazy pointer of \p C points to a stub helper that makes
/// dyld bind it, as it does until dyld has bound it, with the code that
/// linkers emit for arm64:
///   ldr  w16, #8                    ; the entry of the symbol
///   b    header
///   .long offset of the lazy bind information of the pointer
/// header:
///   adrp x17, cache@PAGE
///   add  x17, x17, cache@PAGEOFF
///   stp  x16, x17, [sp, #-16]!
///   adrp x16, binder@PAGE
///   ldr  x16, [x16, binder@PAGEOFF]  ; the pointer to dyld_stub_binder
///   br   x16
/// Apple's classic linker (ld64) loads the pointer with "nop; ldr x16, binder"
/// if it is within 1 MiB, and then sets x17 with "adr x17, cache; nop" if the
/// cache is too. No linker is known to shorten the code for the cache only.
/// This code sets x16 and x17 before it uses them and otherwise only uses sp,
/// and dyld_stub_binder is a function that binds the pointer and passes its
/// arguments on to the function of the symbol. Return a description of the
/// problem, or nullptr.
const char *ImportFinder::checkStubHelper(const Candidate &C) const {
  const char *NoEntry = "does not point to the entry of a stub helper";
  const char *Pointer = getContents(C.Pointer, 8, /*IsCode=*/false);
  if (!Pointer)
    return NoEntry;
  const uint64_t Entry = support::endian::read64le(Pointer);
  const char *Code = getContents(Entry, 12, /*IsCode=*/true);
  if (!Code)
    return NoEntry;
  const uint32_t Branch = support::endian::read32le(Code + 4);
  if (support::endian::read32le(Code) != 0x18000050 ||
      (Branch & 0xfc000000) != 0x14000000)
    return NoEntry;
  if (!isLazyBindOf(C, support::endian::read32le(Code + 8)))
    return "points to a stub helper that binds something else";

  const char *NoHeader = "points to a stub helper without the code that "
                         "calls dyld_stub_binder";
  const uint64_t Header =
      Entry + 4 +
      uint64_t(SignExtend64<28>(uint64_t(Branch & 0x03ffffff) << 2));
  Code = getContents(Header, 24, /*IsCode=*/true);
  if (!Code)
    return NoHeader;
  uint32_t Words[6];
  for (unsigned I = 0; I < 6; ++I)
    Words[I] = support::endian::read32le(Code + 4 * I);
  const bool IsNear = Words[3] == 0xd503201f;
  const bool SetsCache = ((Words[0] & 0x9f00001f) == 0x90000011 &&
                          (Words[1] & 0xffc003ff) == 0x91000231) ||
                         (IsNear && (Words[0] & 0x9f00001f) == 0x10000011 &&
                          Words[1] == 0xd503201f);
  // The pointer that the header loads has to be the pointer to the system
  // library's dyld_stub_binder, bound when the image is loaded.
  std::optional<uint64_t> BinderPointer =
      readPointerLoad(Code + 12, Header + 12);
  if (!SetsCache || Words[2] != 0xa9bf47f0 || !BinderPointer ||
      Words[5] != 0xd61f0200)
    return NoHeader;
  for (const Candidate &Binder : Candidates) {
    if (Binder.Kind != SymbolKind::Binder || Binder.Pointer != *BinderPointer)
      continue;
    if (Binder.HasOtherRebase)
      return "points to a stub helper that loads a pointer to "
             "dyld_stub_binder that dyld rebases";
    if (Binder.NumBinds == 1 && Binder.NumOtherWrites == 0 && !Binder.IsWeak)
      return nullptr;
  }
  return "points to a stub helper that does not call the system library's "
         "dyld_stub_binder";
}

bool ImportFinder::hasValidStubHelper(const Candidate &C) {
  if (const char *Problem = checkStubHelper(C)) {
    note(describe(C) + "is not used: its lazy pointer at " + hex(C.Pointer) +
             " " + Problem,
         C.Kind);
    return false;
  }
  return true;
}

void ImportFinder::addCandidates(const Section &Sec) {
  if (Sec.Type == MachO::S_LAZY_SYMBOL_POINTERS ||
      Sec.FirstIndirect >= Dysymtab.nindirectsyms)
    return;
  const uint64_t NumEntries = std::min<uint64_t>(
      Sec.Size / Sec.EntrySize, Dysymtab.nindirectsyms - Sec.FirstIndirect);
  for (uint64_t I = 0; I < NumEntries; ++I) {
    std::optional<uint32_t> SymbolIndex =
        readIndirectSymbol(Sec.FirstIndirect + I);
    if (!SymbolIndex)
      return;
    // The entry of a symbol that is not in the symbol table.
    if (*SymbolIndex &
        (MachO::INDIRECT_SYMBOL_LOCAL | MachO::INDIRECT_SYMBOL_ABS))
      continue;
    std::optional<Symbol> Sym = readSymbol(*SymbolIndex);
    if (!Sym)
      continue;
    Candidate C;
    C.Kind = getSymbolKind(Sym->Name, IncludePosixExit);
    if (C.Kind == SymbolKind::None)
      continue;
    const bool IsStub = Sec.Type == MachO::S_SYMBOL_STUBS;
    if (C.Kind == SymbolKind::Binder) {
      // Only its pointer is used.
      if (IsStub)
        continue;
    } else if (C.Kind == SymbolKind::Exit) {
      FoundExitStub |= IsStub;
    } else if (C.Kind == SymbolKind::PosixExit) {
      FoundPosixExitStub |= IsStub;
    } else {
      FoundRegistration = true;
    }
    C.Access = IsStub ? ImportAccess::Stub : ImportAccess::NonLazyPointer;
    C.Address = Sec.Address + I * Sec.EntrySize;
    C.Symbol = Sym->Name;
    C.Sec = &Sec;
    C.PointerSec = &Sec;
    const std::string Where = describe(C);

    // The symbol has to be an import from the system library. A function that
    // the image defines can have a stub too.
    if ((Sym->Type & MachO::N_STAB) ||
        (Sym->Type & MachO::N_TYPE) != MachO::N_UNDF ||
        !(Sym->Type & MachO::N_EXT) || Sym->Value != 0) {
      note(Where + "is for a symbol that the image defines", C.Kind);
      continue;
    }
    C.Ordinal = MachO::GET_LIBRARY_ORDINAL(Sym->Desc);
    if (C.Ordinal == MachO::SELF_LIBRARY_ORDINAL ||
        C.Ordinal == MachO::DYNAMIC_LOOKUP_ORDINAL ||
        C.Ordinal == MachO::EXECUTABLE_ORDINAL ||
        size_t(C.Ordinal) > Libraries.size()) {
      note(Where + "is for a symbol that is not bound to a library", C.Kind);
      continue;
    }
    if (!isSystemLibrary(Libraries[C.Ordinal - 1])) {
      note(Where + "is for a symbol of " + Libraries[C.Ordinal - 1] +
               ", which is not the system library",
           C.Kind);
      continue;
    }
    C.IsWeak = Sym->Desc & MachO::N_WEAK_REF;

    if (IsStub) {
      if (!Sec.Executable || C.Address % 4) {
        note(Where + "is not code", C.Kind);
        continue;
      }
      std::optional<uint64_t> Pointer = readStubPointer(Sec, C.Address);
      const Section *PointerSec =
          Pointer ? findPointerSection(*Pointer) : nullptr;
      if (!PointerSec) {
        note(Where + "does not have the code of a stub that loads a symbol "
                     "pointer",
             C.Kind);
        continue;
      }
      // The pointer has to belong to the symbol of the stub.
      std::optional<uint32_t> PointerSymbol = readIndirectSymbol(
          PointerSec->FirstIndirect + (*Pointer - PointerSec->Address) / 8);
      if (!PointerSymbol || *PointerSymbol != *SymbolIndex) {
        note(Where + "loads the pointer of another symbol", C.Kind);
        continue;
      }
      C.Pointer = *Pointer;
      C.PointerSec = PointerSec;
      C.IsLazyPointer = PointerSec->Type == MachO::S_LAZY_SYMBOL_POINTERS;
    } else {
      if (C.Address % 8) {
        note(Where + "is not aligned", C.Kind);
        continue;
      }
      C.Pointer = C.Address;
      C.IsLazyPointer = false;
    }
    Candidates.push_back(C);
  }
}

void ImportFinder::recordFixup(uint64_t Address, FixupKind Kind,
                               StringRef SymbolName, int Ordinal,
                               int64_t Addend, uint32_t Flags) {
  if ((Kind == FixupKind::Bind || Kind == FixupKind::LazyBind) &&
      isSystemOrdinal(Ordinal)) {
    if (SymbolName == "_exit")
      ExitBinds.push_back(Address);
    else if (SymbolName == "__exit" && IncludePosixExit)
      PosixExitBinds.push_back(Address);
  }
  for (Candidate &C : Candidates) {
    // Fixups are at least 4 bytes apart.
    if (Address + 8 <= C.Pointer || Address >= C.Pointer + 8)
      continue;
    // Only the stub of a lazy pointer makes dyld bind it.
    const bool IsBind = Kind == FixupKind::Bind ||
                        (Kind == FixupKind::LazyBind && C.IsLazyPointer);
    // The only flag of an import is that it is weak.
    if (IsBind && Address == C.Pointer && SymbolName == C.Symbol &&
        Ordinal == C.Ordinal && Addend == 0 &&
        !(Flags & ~MachO::BIND_SYMBOL_FLAGS_WEAK_IMPORT)) {
      ++C.NumBinds;
      C.IsWeak |= Flags & MachO::BIND_SYMBOL_FLAGS_WEAK_IMPORT;
      C.IsBoundLazily |= Kind == FixupKind::LazyBind;
    } else if (Kind == FixupKind::Rebase && Address == C.Pointer &&
               C.IsBoundLazily && !C.HasInitialRebase) {
      // Linkers rebase a pointer that dyld binds lazily once: it has the
      // address of its entry of the stub helper until then. The rebases are
      // read after the binds.
      C.HasInitialRebase = true;
    } else {
      ++C.NumOtherWrites;
      C.HasOtherRebase |= Kind == FixupKind::Rebase;
    }
  }
}

/// Record the binds of the bind information, or of the lazy bind information.
void ImportFinder::readOpcodes(bool IsLazy) {
  Error Err = Error::success();
  iterator_range<object::bind_iterator> Entries =
      IsLazy ? Obj.lazyBindTable(Err) : Obj.bindTable(Err);
  for (const object::MachOBindEntry &Entry : Entries) {
    std::optional<uint64_t> Address;
    if (Entry.segmentIndex() >= 0)
      Address = getAddress(Entry.segmentIndex(), Entry.segmentOffset());
    if (!Address)
      continue;
    // Only the bind of a pointer stores the address of the symbol itself; a
    // lazy bind has no type and is always one.
    FixupKind Kind = FixupKind::Other;
    if (IsLazy)
      Kind = FixupKind::LazyBind;
    else if (Entry.typeName() == "pointer")
      Kind = FixupKind::Bind;
    recordFixup(*Address, Kind, Entry.symbolName(), Entry.ordinal(),
                Entry.addend(), Entry.flags());
  }
  if (Err) {
    note("cannot read the bind information: " + toString(std::move(Err)));
    Candidates.clear();
  }
}

/// Record what the weak bind information makes dyld write to. A weak bind
/// replaces a pointer with a definition of any image.
///
/// The entries of this information are sorted by the name of the symbol. One
/// with BIND_SYMBOL_FLAGS_NON_WEAK_DEFINITION only says that the image has a
/// definition of the symbol that is not weak: it binds nothing and has no
/// address. llvm::object::MachOBindEntry returns such an entry with the
/// address after the previous bind and then applies the increment of that
/// bind once more. Apple's ld encodes the address of a bind relative to
/// the previous one, so every bind after such an entry is read at a wrong
/// address, or not at all if no section has that address. The reader of the
/// Mach-O writer follows dyld, and the writer only accepts an image whose
/// weak bind information this reader accepts.
///
/// With \p IsRebase, record what the rebase information makes dyld write to
/// instead: it adds the slide of the image to these pointers.
void ImportFinder::readSites(bool IsRebase) {
  const ArrayRef<uint8_t> Opcodes = IsRebase ? Obj.getDyldInfoRebaseOpcodes()
                                             : Obj.getDyldInfoWeakBindOpcodes();
  if (Opcodes.empty())
    return;
  std::vector<macho_writer::SegmentInfo> Extents;
  for (const Segment &Seg : Segments)
    Extents.push_back({Seg.Address, Seg.Size, Seg.FileOffset, Seg.FileSize});
  macho_writer::DyldReferences Refs;
  const uint32_t Kind = IsRebase
                            ? offsetof(MachO::dyld_info_command, rebase_off)
                            : offsetof(MachO::dyld_info_command, weak_bind_off);
  Error Err =
      ImageBase ? macho_writer::collectDyldInfo(Kind, toStringRef(Opcodes),
                                                Data, Extents, *ImageBase, Refs)
                : createStringError(errc::invalid_argument,
                                    "the image has no segment __TEXT");
  // The reader gives the file offsets of the pointers.
  if (!Err)
    for (uint64_t Site : Refs.Sites) {
      const Segment *Seg = llvm::find_if(Segments, [&](const Segment &S) {
        return Site >= S.FileOffset && Site - S.FileOffset < S.FileSize;
      });
      if (Seg == Segments.end()) {
        Err = createStringError(errc::invalid_argument,
                                "a pointer outside of the segments");
        break;
      }
      recordFixup(Seg->Address + (Site - Seg->FileOffset),
                  IsRebase ? FixupKind::Rebase : FixupKind::Other, StringRef(),
                  0, 0, 0);
    }
  if (Err) {
    note(Twine("cannot read the ") + (IsRebase ? "rebase" : "weak bind") +
         " information: " + toString(std::move(Err)));
    Candidates.clear();
  }
}

/// Collect what dyld does with the pointers of the candidates.
void ImportFinder::readBindInformation() {
  Error Err = Error::success();
  for (const object::MachOChainedFixupEntry &Fixup : Obj.fixupTable(Err)) {
    std::optional<uint64_t> Address;
    if (Fixup.segmentIndex() >= 0)
      Address = getAddress(Fixup.segmentIndex(), Fixup.segmentOffset());
    if (!Address)
      continue;
    recordFixup(*Address, Fixup.isBind() ? FixupKind::Bind : FixupKind::Other,
                Fixup.symbolName(), Fixup.ordinal(), Fixup.addend(),
                Fixup.flags());
  }
  if (Err) {
    note("cannot read the chained fixups: " + toString(std::move(Err)));
    Candidates.clear();
    return;
  }
  readOpcodes(/*IsLazy=*/false);
  readOpcodes(/*IsLazy=*/true);
  readSites(/*IsRebase=*/false);
  readSites(/*IsRebase=*/true);
}

/// Return true if dyld binds the pointer of \p C to its symbol of the system
/// library and does nothing else with it.
bool ImportFinder::isBound(const Candidate &C) {
  if (C.NumBinds == 1 && C.NumOtherWrites == 0)
    return true;
  note(describe(C) + "is not used: dyld does not bind the pointer at " +
           hex(C.Pointer) + " to that symbol of " + Libraries[C.Ordinal - 1] +
           " only" + (C.HasOtherRebase ? ", it also rebases it" : ""),
       C.Kind);
  return false;
}

/// Find the import that the startup stub registers the exit routine with.
void ImportFinder::selectImport() {
  // A stub is preferred to a pointer, and atexit to __cxa_atexit.
  auto Rank = [](const Candidate &C) {
    return (C.Access == ImportAccess::Stub ? 0 : 2) +
           (C.Kind == SymbolKind::AtExit ? 0 : 1);
  };
  const bool RebasedBinder = llvm::any_of(Candidates, [](const Candidate &C) {
    return C.Kind == SymbolKind::Binder && C.HasOtherRebase;
  });
  const Candidate *Best = nullptr;
  for (const Candidate &C : Candidates) {
    if ((C.Kind != SymbolKind::AtExit && C.Kind != SymbolKind::CxaAtExit) ||
        !isBound(C))
      continue;
    // Nothing can check the pointer that a stub uses before the stub is
    // called.
    if (C.IsWeak && C.Access == ImportAccess::Stub) {
      note(describe(C) + "is not used: the symbol is a weak import");
      continue;
    }
    // Check the helper that consumes the rebased initializer, or that may
    // load a binder slot with a competing rebase.
    if (C.IsBoundLazily && (C.HasInitialRebase || RebasedBinder) &&
        !hasValidStubHelper(C))
      continue;
    if (!Best || Rank(C) < Rank(*Best))
      Best = &C;
  }

  if (!Best) {
    if (!FoundRegistration)
      note("the image has neither a stub nor a non-lazy pointer for _atexit "
           "or ___cxa_atexit");
    return;
  }
  ExitImport &Import = Plan.Import;
  Import.Function = Best->Kind == SymbolKind::AtExit ? ExitFunction::AtExit
                                                     : ExitFunction::CxaAtExit;
  Import.Access = Best->Access;
  Import.Address = Best->Address;
  Import.Symbol = Best->Symbol.str();
  Import.Library = Libraries[Best->Ordinal - 1].str();
  Import.Section = Best->Sec->Name;
}

/// Find the stubs of exit(), or of _exit(), that can be redirected to
/// wrappers.
void ImportFinder::selectExitStubs(SymbolKind Kind) {
  const bool IsPosix = Kind == SymbolKind::PosixExit;
  const StringRef Name = IsPosix ? "__exit" : "_exit";
  size_t NumStubs = 0;
  for (const Candidate &C : Candidates) {
    if (C.Kind != Kind || C.Access != ImportAccess::Stub || !isBound(C))
      continue;
    // The stub of a missing weak import jumps to a null pointer, and the
    // wrapper would do it after the exit routine wrote a profile.
    if (C.IsWeak) {
      note(describe(C) + "is not used: the symbol is a weak import", Kind);
      continue;
    }
    if (C.Pointer % 8) {
      note(describe(C) + "is not used: its pointer is not aligned", Kind);
      continue;
    }
    if (C.IsBoundLazily && !hasValidStubHelper(C))
      continue;
    ExitStub Stub;
    Stub.Address = C.Address;
    Stub.Pointer = C.Pointer;
    Stub.IsLazy = C.IsBoundLazily;
    Stub.Section = C.Sec->Name;
    Stub.PointerSection = C.PointerSec->Name;
    Stub.Kind = IsPosix ? ExitStubKind::PosixExit : ExitStubKind::Exit;
    Stub.Symbol = C.Symbol.str();
    Plan.ExitStubs.push_back(std::move(Stub));
    ++NumStubs;
  }

  // The pointers to the function that are not those of the stubs: the image
  // can call the function through them without a stub.
  std::vector<uint64_t> Pointers = IsPosix ? PosixExitBinds : ExitBinds;
  for (const Candidate &C : Candidates)
    if (C.Kind == Kind && C.Access == ImportAccess::NonLazyPointer)
      Pointers.push_back(C.Address);
  llvm::sort(Pointers);
  Pointers.erase(std::unique(Pointers.begin(), Pointers.end()), Pointers.end());
  llvm::erase_if(Pointers, [&](uint64_t Address) {
    return llvm::any_of(Plan.ExitStubs, [&](const ExitStub &Stub) {
      return Stub.Pointer == Address;
    });
  });

  if (NumStubs == 0) {
    if (!(IsPosix ? FoundPosixExitStub : FoundExitStub))
      note("the image has no stub for " + Name +
               (Pointers.empty() ? ""
                                 : ", only pointers to it: nothing can be "
                                   "redirected"),
           Kind);
    return;
  }
  if (!Pointers.empty())
    note(Name + ": " + Twine(Pointers.size()) +
             (Pointers.size() == 1 ? " pointer" : " pointers") +
             " to it that no stub loads, the first at " + hex(Pointers[0]) +
             ": a call through one of them does not run the exit routine",
         Kind);
}

void ImportFinder::run() {
  if (!readLoadCommands())
    return;
  for (const Section &Sec : Sections)
    addCandidates(Sec);
  // Pointers to _exit() that are not symbol pointers are only known from the
  // bind information.
  if (!Candidates.empty() || IncludePosixExit)
    readBindInformation();

  // A registered exit routine also runs when the image calls exit() through a
  // stub, so the stubs of exit() are only used without a registration.
  // _exit() does not run a registered exit routine.
  selectImport();
  if (Plan.Import.isUsable())
    Plan.Mode = ExitHookMode::Registration;
  else
    selectExitStubs(SymbolKind::Exit);
  if (IncludePosixExit)
    selectExitStubs(SymbolKind::PosixExit);
  if (!Plan.Import.isUsable()) {
    if (!Plan.ExitStubs.empty())
      Plan.Mode = ExitHookMode::ExitWrappers;
    Plan.Notes = std::move(ExitNotes);
  }
  llvm::append_range(Plan.Notes, PosixExitNotes);
}

} // namespace

ExitHookPlan macho_hooks::planExitHook(object::MachOObjectFile &Obj,
                                       bool IncludePosixExit) {
  ExitHookPlan Plan;
  ImportFinder(Obj, Plan, IncludePosixExit).run();
  return Plan;
}

ExitImport macho_hooks::findExitImport(object::MachOObjectFile &Obj) {
  return planExitHook(Obj).Import;
}

std::string ExitImport::describe() const {
  if (!isUsable()) {
    std::string Message = "the exit routine of the runtime only runs when "
                          "main returns, not when the program calls exit()";
    for (const std::string &Note : Notes)
      Message += "; " + Note;
    return Message;
  }
  return ("the exit routine of the runtime is registered with " + Symbol +
          " of " + Library + " through the " +
          (Access == ImportAccess::Stub ? "stub" : "pointer") + " at 0x" +
          Twine::utohexstr(Address) + " in " + Section)
      .str();
}

std::string ExitHookPlan::describe() const {
  // "the stub at 0x1 in section" for the stubs of a function.
  auto List = [&](ExitStubKind Kind) {
    std::string Addresses;
    const ExitStub *First = nullptr;
    unsigned Count = 0;
    for (const ExitStub &Stub : ExitStubs) {
      if (Stub.Kind != Kind)
        continue;
      Addresses +=
          ((Count++ ? ", 0x" : " 0x") + Twine::utohexstr(Stub.Address)).str();
      if (!First)
        First = &Stub;
    }
    if (!First)
      return std::string();
    return (Count == 1 ? "the stub at" : "the stubs at") + Addresses + " in " +
           First->Section;
  };
  const std::string Exit = List(ExitStubKind::Exit);
  const std::string PosixExit = List(ExitStubKind::PosixExit);

  std::string Message = Import.describe();
  if (Mode == ExitHookMode::ExitWrappers) {
    Message = "the exit routine of the runtime runs when main returns, and "
              "when the image calls ";
    if (PosixExit.empty())
      Message += "exit() through " + Exit +
                 ", not when another image or the system calls exit() or the "
                 "image calls it through a pointer";
    else if (Exit.empty())
      Message += "_exit() through " + PosixExit +
                 ", not when the program calls exit(), another image calls "
                 "_exit() or the image calls it through a pointer";
    else
      Message += "exit() through " + Exit + " and _exit() through " +
                 PosixExit +
                 ", not when another image or the system calls them or the "
                 "image calls them through a pointer";
    for (const std::string &Note : Import.Notes)
      Message += "; " + Note;
  } else if (Mode == ExitHookMode::Registration && !PosixExit.empty()) {
    Message += ", and it runs when the image calls _exit() through " +
               PosixExit +
               ", not when another image calls _exit() or the image calls it "
               "through a pointer";
  }
  for (const std::string &Note : Notes)
    Message += "; " + Note;
  return Message;
}

//===----------------------------------------------------------------------===//
// The startup stub and the wrappers of the stubs of exit()
//===----------------------------------------------------------------------===//

namespace {

/// Size that is reserved for the stub. The longest stub has 50 instructions.
constexpr uint32_t StubSize = 224;

// The frame of the stub:
//   sp + 88  x30, the return address to dyld
//   sp + 80  x29; x29 points here while the stub has its frame
//   sp + 72  not used
//   sp + 64  x8
//   sp +  0  x0 - x7, later the result of the original entry
constexpr uint32_t FrameSize = 96;
constexpr uint32_t FrameRecordOffset = 80;

/// Size that is reserved for a wrapper. The longest one has 13 instructions.
constexpr uint32_t WrapperSize = 64;

// The frame of a wrapper:
//   sp + 24  x30, the return address of the call to exit()
//   sp + 16  x29; x29 points here while the wrapper has its frame
//   sp +  8  not used
//   sp +  0  x0, the argument of exit()
constexpr uint32_t WrapperFrameSize = 32;
constexpr uint32_t WrapperFrameRecordOffset = 16;

// Compact unwind encodings: a frame record that x29 points to, and no frame
// record with the return address in x30 and a stack of the given size.
constexpr uint32_t UnwindFrame = 0x04000000;
constexpr uint32_t UnwindNoStack = 0x02000000;
constexpr uint32_t getUnwindStack(uint32_t Size) {
  return UnwindNoStack | (Size / 16) << 12;
}

enum Register : unsigned { X0 = 0, X1, X2, X8 = 8, X16 = 16, FP = 29, LR, SP };

constexpr uint32_t BrkInstruction = 0xd4200020;

/// Addresses are in the lower half of the address space. The distance of two
/// of them is then a signed number of 64 bits, and the end of a range is not
/// before its start.
constexpr uint64_t AddressLimit = 1ULL << 63;

/// Return true if [Address, Address + Size) is a range of such addresses that
/// does not start at 0.
bool isAddressRange(uint64_t Address, uint64_t Size) {
  return Address != 0 && Address < AddressLimit &&
         AddressLimit - Address >= Size;
}

/// Return true if two such ranges have an address in common.
bool overlaps(uint64_t Address, uint64_t Size, uint64_t OtherAddress,
              uint64_t OtherSize) {
  return Address < OtherAddress + OtherSize && OtherAddress < Address + Size;
}

/// An assembler that encodes the instructions of a stub or a wrapper at their
/// final address.
class StubAssembler {
public:
  /// A position in the code that instructions before it branch to.
  struct Label {
    SmallVector<unsigned, 2> Branches;
  };

private:
  const uint64_t Address;
  /// A description of the code, for messages.
  const StringRef Name;
  SmallVector<uint32_t, StubSize / 4> Code;
  SmallVector<StubUnwindRange, 12> Unwind;
  std::string Failure;

  uint64_t pc() const { return Address + 4 * Code.size(); }

  void emit(uint32_t Instruction) { Code.push_back(Instruction); }

  static uint32_t getPairOffset(uint32_t Offset) {
    assert(Offset % 8 == 0 && Offset < 512 && "invalid offset of a pair");
    return (Offset / 8) << 15;
  }

  static uint32_t getOffset(uint32_t Offset) {
    assert(Offset % 8 == 0 && Offset < 32768 && "invalid offset");
    return (Offset / 8) << 10;
  }

  /// adrp Rd, Target
  void adrp(unsigned Rd, uint64_t Target, StringRef TargetName) {
    int64_t Offset = (Target & ~0xfffULL) - (pc() & ~0xfffULL);
    if (!isInt<33>(Offset)) {
      if (Failure.empty())
        Failure = (TargetName + " at 0x" + Twine::utohexstr(Target) +
                   " is not within 4 GiB of " + Name + " at 0x" +
                   Twine::utohexstr(Address))
                      .str();
      Offset = 0;
    }
    const uint32_t Pages = uint32_t(Offset >> 12) & 0x1fffff;
    emit(0x90000000 | (Pages & 3) << 29 | (Pages >> 2) << 5 | Rd);
  }

public:
  StubAssembler(uint64_t Address, StringRef Name)
      : Address(Address), Name(Name) {}

  /// Start the range of code that has the unwind state \p Encoding.
  void setUnwindState(uint32_t Encoding) {
    const uint32_t Offset = 4 * Code.size();
    if (!Unwind.empty()) {
      if (Unwind.back().Encoding == Encoding)
        return;
      Unwind.back().End = Offset;
    }
    Unwind.push_back({Offset, Offset, Encoding});
  }

  /// add Rd, Rn, #Value, where either register can be sp
  void add(unsigned Rd, unsigned Rn, uint32_t Value) {
    assert(Value < 4096 && "invalid immediate");
    emit(0x91000000 | Value << 10 | Rn << 5 | Rd);
  }

  /// sub Rd, Rn, #Value, where either register can be sp
  void sub(unsigned Rd, unsigned Rn, uint32_t Value) {
    assert(Value < 4096 && "invalid immediate");
    emit(0xd1000000 | Value << 10 | Rn << 5 | Rd);
  }

  /// stp Rt, Rt2, [sp, #Offset]
  void storePair(unsigned Rt, unsigned Rt2, uint32_t Offset) {
    emit(0xa9000000 | getPairOffset(Offset) | Rt2 << 10 | SP << 5 | Rt);
  }

  /// ldp Rt, Rt2, [sp, #Offset]
  void loadPair(unsigned Rt, unsigned Rt2, uint32_t Offset) {
    emit(0xa9400000 | getPairOffset(Offset) | Rt2 << 10 | SP << 5 | Rt);
  }

  /// str Rt, [sp, #Offset]
  void store(unsigned Rt, uint32_t Offset) {
    emit(0xf9000000 | getOffset(Offset) | SP << 5 | Rt);
  }

  /// ldr Rt, [sp, #Offset]
  void load(unsigned Rt, uint32_t Offset) {
    emit(0xf9400000 | getOffset(Offset) | SP << 5 | Rt);
  }

  /// mov Rd, #0
  void setZero(unsigned Rd) { emit(0xd2800000 | Rd); }

  /// Set \p Rd to the address \p Target.
  void setAddress(unsigned Rd, uint64_t Target, StringRef Name) {
    adrp(Rd, Target, Name);
    if (Target & 0xfff)
      add(Rd, Rd, Target & 0xfff);
  }

  /// Load the pointer at \p Target, an address that is a multiple of 8.
  void loadPointer(unsigned Rt, uint64_t Target, StringRef Name) {
    adrp(Rt, Target, Name);
    emit(0xf9400000 | getOffset(Target & 0xfff) | Rt << 5 | Rt);
  }

  /// Call the code at \p Target, or branch to it without changing x30.
  void branch(uint64_t Target, bool IsCall, StringRef Name) {
    const int64_t Offset = Target - pc();
    if (isInt<28>(Offset)) {
      emit((IsCall ? 0x94000000 : 0x14000000) |
           (uint32_t(Offset >> 2) & 0x03ffffff));
      return;
    }
    setAddress(X16, Target, Name);
    branchToRegister(X16, IsCall);
  }

  void call(uint64_t Target, StringRef Name) { branch(Target, true, Name); }

  /// blr Rn, or br Rn
  void branchToRegister(unsigned Rn, bool IsCall) {
    emit((IsCall ? 0xd63f0000 : 0xd61f0000) | Rn << 5);
  }

  /// ret
  void ret() { emit(0xd65f03c0); }

  /// cbz Rt, L
  void branchIfZero(unsigned Rt, Label &L) {
    L.Branches.push_back(Code.size());
    emit(0xb4000000 | Rt);
  }

  /// cbnz Rt, L, for the low 32 bits of the register
  void branchIfNotZero32(unsigned Rt, Label &L) {
    L.Branches.push_back(Code.size());
    emit(0x35000000 | Rt);
  }

  /// Make the branches to \p L continue with the next instruction.
  void bind(const Label &L) {
    for (unsigned Branch : L.Branches)
      Code[Branch] |= uint32_t(Code.size() - Branch) << 5;
  }

  /// Return the code, followed by brk instructions up to \p Size bytes, and its
  /// description. \p T is StartupStub or ExitWrapper.
  template <typename T> Expected<T> finish(uint32_t Size) {
    if (!Failure.empty())
      return createStringError(errc::result_out_of_range, Failure);
    T Result;
    Result.CodeSize = 4 * Code.size();
    if (Result.CodeSize > Size)
      return createStringError(errc::invalid_argument,
                               Name + " does not fit its size");
    Unwind.back().End = Result.CodeSize;
    Result.Unwind.assign(Unwind.begin(), Unwind.end());
    Code.resize(Size / 4, BrkInstruction);
    Result.Bytes.resize(Size);
    for (size_t I = 0; I < Code.size(); ++I)
      support::endian::write32le(Result.Bytes.data() + 4 * I, Code[I]);
    return Result;
  }
};

} // namespace

uint64_t macho_hooks::getStartupStubSize() { return StubSize; }

uint64_t macho_hooks::getExitWrapperSize() { return WrapperSize; }

uint64_t ExitHookPlan::getCodeSize() const {
  return StubSize + ExitStubs.size() * uint64_t(WrapperSize);
}

uint32_t macho_hooks::getStartupStubFrameEncoding() { return UnwindFrame; }

Expected<StartupStub>
macho_hooks::buildStartupStub(const ExitImport &Import,
                              const StartupStubAddresses &Addresses) {
  const StartupStubAddresses &A = Addresses;
  auto checkCode = [&](uint64_t Address, StringRef Name) -> Error {
    if (!isAddressRange(Address, 4) || Address % 4)
      return createStringError(errc::invalid_argument,
                               "invalid address of " + Name + ": 0x" +
                                   Twine::utohexstr(Address));
    if (overlaps(Address, 4, A.Stub, StubSize))
      return createStringError(errc::invalid_argument,
                               Name + " is inside the startup stub");
    return Error::success();
  };
  if (!isAddressRange(A.Stub, StubSize) || A.Stub % 4)
    return createStringError(errc::invalid_argument,
                             "invalid address of the startup stub: 0x" +
                                 Twine::utohexstr(A.Stub));
  if (Error E = checkCode(A.Main, "the original entry"))
    return std::move(E);
  if (Error E = checkCode(A.Setup, "the setup routine"))
    return std::move(E);
  if (Error E = checkCode(A.Fini, "the exit routine"))
    return std::move(E);
  if (A.RegistrationFailed)
    if (Error E = checkCode(A.RegistrationFailed, "the helper that reports "
                                                  "a failed registration"))
      return std::move(E);
  if (Import.isUsable()) {
    if (Import.Function == ExitFunction::None)
      return createStringError(errc::invalid_argument,
                               "import of an unknown function");
    if (Import.Access == ImportAccess::Stub) {
      if (Error E = checkCode(Import.Address, "the stub of the import"))
        return std::move(E);
    } else if (!isAddressRange(Import.Address, 8) || Import.Address % 8 ||
               overlaps(Import.Address, 8, A.Stub, StubSize)) {
      return createStringError(errc::invalid_argument,
                               "invalid address of the pointer of the "
                               "import: 0x" +
                                   Twine::utohexstr(Import.Address));
    }
    if (Import.Function == ExitFunction::CxaAtExit &&
        A.DsoHandle >= AddressLimit)
      return createStringError(errc::invalid_argument,
                               "invalid address of the header of the image: "
                               "0x" +
                                   Twine::utohexstr(A.DsoHandle));
  }

  StubAssembler Asm(A.Stub, "the startup stub");

  auto restoreArguments = [&]() {
    Asm.loadPair(X0, X0 + 1, 0);
    Asm.loadPair(X0 + 2, X0 + 3, 16);
    Asm.loadPair(X0 + 4, X0 + 5, 32);
    Asm.loadPair(X0 + 6, X0 + 7, 48);
    Asm.load(X8, 64);
  };
  auto removeFrame = [&]() {
    Asm.loadPair(FP, LR, FrameRecordOffset);
    Asm.setUnwindState(getUnwindStack(FrameSize));
    Asm.add(SP, SP, FrameSize);
    Asm.setUnwindState(UnwindNoStack);
  };

  // Create the frame and save what the original entry is called with. Nothing
  // is stored below sp.
  Asm.setUnwindState(UnwindNoStack);
  Asm.sub(SP, SP, FrameSize);
  Asm.setUnwindState(getUnwindStack(FrameSize));
  Asm.storePair(FP, LR, FrameRecordOffset);
  Asm.add(FP, SP, FrameRecordOffset);
  Asm.setUnwindState(UnwindFrame);
  Asm.storePair(X0, X0 + 1, 0);
  Asm.storePair(X0 + 2, X0 + 3, 16);
  Asm.storePair(X0 + 4, X0 + 5, 32);
  Asm.storePair(X0 + 6, X0 + 7, 48);
  Asm.store(X8, 64);

  Asm.call(A.Setup, "the setup routine");

  if (Import.isUsable()) {
    // atexit(Fini), or __cxa_atexit(Fini, nullptr, DsoHandle). The exit
    // routine ignores the argument that __cxa_atexit makes exit() pass to it.
    StubAssembler::Label NotRegistered;
    Asm.setAddress(X0, A.Fini, "the exit routine");
    if (Import.Function == ExitFunction::CxaAtExit) {
      Asm.setZero(X1);
      if (A.DsoHandle)
        Asm.setAddress(X2, A.DsoHandle, "the header of the image");
      else
        Asm.setZero(X2);
    }
    if (Import.Access == ImportAccess::Stub) {
      Asm.call(Import.Address, "the stub of the import");
    } else {
      // The pointer of a weak import is null if the symbol is missing.
      Asm.loadPointer(X16, Import.Address, "the pointer of the import");
      Asm.branchIfZero(X16, NotRegistered);
      Asm.branchToRegister(X16, /*IsCall=*/true);
    }
    Asm.branchIfNotZero32(X0, NotRegistered);

    // exit() runs the exit routine. Continue with the original entry as if
    // dyld had called it.
    restoreArguments();
    removeFrame();
    Asm.branch(A.Main, /*IsCall=*/false, "the original entry");

    Asm.setUnwindState(UnwindFrame);
    Asm.bind(NotRegistered);
    if (A.RegistrationFailed)
      Asm.call(A.RegistrationFailed,
               "the helper that reports a failed registration");
  }

  // Nothing runs the exit routine at exit(): run it when the original entry
  // returns, and return what it returned.
  restoreArguments();
  Asm.call(A.Main, "the original entry");
  Asm.store(X0, 0);
  Asm.call(A.Fini, "the exit routine");
  Asm.load(X0, 0);
  removeFrame();
  Asm.ret();

  Expected<StartupStub> Stub = Asm.finish<StartupStub>(StubSize);
  if (Stub)
    Stub->RegistersExitRoutine = Import.isUsable();
  return Stub;
}

Expected<ExitWrapper> macho_hooks::buildExitWrapper(const ExitStub &Stub,
                                                    uint64_t Address,
                                                    uint64_t Fini) {
  if (!isAddressRange(Address, WrapperSize) || Address % 4)
    return createStringError(errc::invalid_argument,
                             "invalid address of the wrapper: 0x" +
                                 Twine::utohexstr(Address));
  if (!isAddressRange(Fini, 4) || Fini % 4)
    return createStringError(errc::invalid_argument,
                             "invalid address of the exit routine: 0x" +
                                 Twine::utohexstr(Fini));
  if (overlaps(Fini, 4, Address, WrapperSize))
    return createStringError(errc::invalid_argument,
                             "the exit routine is inside the wrapper");
  if (!isAddressRange(Stub.Address, 12) || Stub.Address % 4)
    return createStringError(errc::invalid_argument,
                             "invalid address of the stub: 0x" +
                                 Twine::utohexstr(Stub.Address));
  // A wrapper at its stub would be the code that the stub is redirected to
  // and the code that the redirection replaces.
  if (overlaps(Stub.Address, 12, Address, WrapperSize))
    return createStringError(errc::invalid_argument,
                             "the wrapper overlaps its stub");
  if (!isAddressRange(Stub.Pointer, 8) || Stub.Pointer % 8 ||
      overlaps(Stub.Pointer, 8, Stub.Address, 12))
    return createStringError(errc::invalid_argument,
                             "invalid address of the pointer of the stub: 0x" +
                                 Twine::utohexstr(Stub.Pointer));
  if (overlaps(Stub.Pointer, 8, Address, WrapperSize))
    return createStringError(errc::invalid_argument,
                             "the pointer of the stub is inside the "
                             "wrapper");

  StubAssembler Asm(Address, "the wrapper");

  // The wrapper is entered like exit(). Keep its argument and the frame of
  // its caller while the exit routine runs. Nothing is stored below sp.
  Asm.setUnwindState(UnwindNoStack);
  Asm.sub(SP, SP, WrapperFrameSize);
  Asm.setUnwindState(getUnwindStack(WrapperFrameSize));
  Asm.storePair(FP, LR, WrapperFrameRecordOffset);
  Asm.add(FP, SP, WrapperFrameRecordOffset);
  Asm.setUnwindState(UnwindFrame);
  Asm.store(X0, 0);

  Asm.call(Fini, "the exit routine");

  Asm.load(X0, 0);
  Asm.loadPair(FP, LR, WrapperFrameRecordOffset);
  Asm.setUnwindState(getUnwindStack(WrapperFrameSize));
  Asm.add(SP, SP, WrapperFrameSize);
  Asm.setUnwindState(UnwindNoStack);

  // Continue like the stub, which is not used again: the pointer is in x16
  // when exit(), or the stub helper that binds the pointer, is entered.
  Asm.loadPointer(X16, Stub.Pointer, "the pointer of the stub");
  Asm.branchToRegister(X16, /*IsCall=*/false);

  return Asm.finish<ExitWrapper>(WrapperSize);
}

Expected<ExitWrapper> macho_hooks::buildManualWrapper(uint64_t Address,
                                                      uint64_t Runtime) {
  if (!isAddressRange(Address, ManualWrapperSize) || Address % 4 ||
      !isAddressRange(Runtime, 4) || Runtime % 4 ||
      overlaps(Address, ManualWrapperSize, Runtime, 4))
    return createStringError(errc::invalid_argument,
                             "invalid manual profile hook address");
  StubAssembler Asm(Address, "the manual dump wrapper");
  Asm.setUnwindState(UnwindNoStack);
  Asm.branch(Runtime, /*IsCall=*/false, "the profile snapshot routine");
  return Asm.finish<ExitWrapper>(ManualWrapperSize);
}
