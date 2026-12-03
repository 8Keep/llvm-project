//===- bolt/Rewrite/MachOWriter.cpp - Write a modified Mach-O image -------===//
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
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/BinaryFormat/MachO.h"
#include "llvm/Object/MachO.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/Errc.h"
#include "llvm/Support/LEB128.h"
#include "llvm/Support/MD5.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"
#include <algorithm>
#include <cstring>
#include <optional>
#include <string>
#include <tuple>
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

// Only file-placement limits can be relieved by omitting the optional page
// (including the extra signature hashes for it).
class FileLayoutLimit final : public ErrorInfo<FileLayoutLimit, StringError> {
public:
  static char ID;
  explicit FileLayoutLimit(const Twine &Message)
      : ErrorInfo("Mach-O writer: " + Message, errc::result_out_of_range) {}
};
char FileLayoutLimit::ID;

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
  uint64_t size() const { return End - Begin; }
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
  // Set in the copy of the commands that write() makes: the command is not
  // written.
  bool Omit = false;
  uint32_t u32(unsigned Offset) const {
    return read32le(Bytes.data() + Offset);
  }
  uint64_t reclaimable(bool NeedsSplitInfo) const {
    switch (Type) {
    case LC_SEGMENT_SPLIT_INFO:
      return NeedsSplitInfo ? 0 : Bytes.size();
    case LC_DATA_IN_CODE:
      return u32(offsetof(linkedit_data_command, datasize)) == 0 ? Bytes.size()
                                                                 : 0;
    case LC_SOURCE_VERSION:
    case LC_DYLIB_CODE_SIGN_DRS:
      return Bytes.size();
    case LC_BUILD_VERSION:
      return Bytes.size() - sizeof(build_version_command);
    default:
      return 0;
    }
  }
  void set32(unsigned Offset, uint32_t Value) {
    write32le(Bytes.data() + Offset, Value);
  }
};

template <typename T> void put(std::string &Bytes, size_t Off, T Value) {
  if constexpr (llvm::endianness::native == llvm::endianness::big)
    MachO::swapStruct(Value);
  memcpy(Bytes.data() + Off, &Value, sizeof(T));
}

template <typename T> T get(StringRef Bytes, size_t Off) {
  T Value;
  memcpy(&Value, Bytes.data() + Off, sizeof(T));
  if constexpr (llvm::endianness::native == llvm::endianness::big)
    MachO::swapStruct(Value);
  return Value;
}

// The kind of a table of __LINKEDIT.
// Order used only for pieces with no original location (e.g. a new symbol
// table). Located pieces retain their input order.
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
  // Offset of the record of the section in the load command of its segment.
  size_t CmdOffset;
  bool isVirtual() const {
    return isVirtualSection(Header.flags & SECTION_TYPE);
  }
  bool hasInstructions() const {
    return Header.flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS);
  }
  Range fileRange() const {
    return {Header.offset, Header.offset + Header.size};
  }
};

// A patch that was passed to addPatch().
struct Patch {
  // File offset of the bytes to replace; none if their addresses are not in
  // the file contents of one original segment. addPatch() does not return
  // that as an error: whether a patch is allowed also depends on the rest of
  // the request, so planLayout() and write() check all of it in one place.
  std::optional<uint64_t> Offset;
  std::string Bytes;
};

struct Edit {
  Range FileRange;
  StringRef Bytes;
};

struct OutputSymbol {
  std::string Name;
  uint64_t Address;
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
  // The addresses of LC_FUNCTION_STARTS, in ascending order.
  std::vector<uint64_t> Starts;
  // Ranges of the file that are in use: the sections of __TEXT other than
  // __unwind_info, data in code, the locations that dyld fixes up and every
  // byte that Referenced names. Unused bytes of __TEXT are looked for between
  // them. findPadding() makes them disjoint intervals, sorted by end as well
  // as by beginning.
  std::vector<Range> Occupied;
  // Ranges of the file that a patch must not overlap: data in code and the
  // locations that dyld fixes up. Disjoint and sorted like Occupied.
  std::vector<Range> NoPatch;
  // Offsets in __TEXT of the bytes that LC_MAIN, a symbol, a function start,
  // an export or a rebased pointer refers to. Only findPadding() reads them.
  std::vector<uint64_t> Referenced;
  // Index of __TEXT in Segments and SegHeaders.
  size_t TextIndex = SIZE_MAX;
  // Index of the load command of __TEXT in Commands.
  size_t TextCommand = SIZE_MAX;
  // Index of __LINKEDIT in Segments and SegHeaders.
  size_t LinkIndex = SIZE_MAX;
  // Index of the load command of __LINKEDIT in Commands.
  size_t LinkCommand = SIZE_MAX;
  // __TEXT,__unwind_info; null if the image has no such section.
  const InputSection *Unwind = nullptr;
  // The nonempty, file-backed section of __TEXT that ends at the first byte
  // of __unwind_info; null if there is none. Input sections are disjoint, so
  // it is the only one. A reference to that byte can mean the end of this
  // section and not the table.
  const InputSection *UnwindPredecessor = nullptr;
  // True if a rebased pointer has the address at which UnwindPredecessor
  // ends, and that section holds no instructions: a new table has to start
  // where the old one does.
  bool KeepUnwindAddress = false;
  // Mach-O has no field for the segment page size. Use the target's mapping
  // granule and verify it against every segment, not the host's page size.
  static constexpr uint64_t PageSize = 16384;
  // File offset of the first byte after the load commands.
  uint64_t HeaderEnd = 0;
  // File offset at which the unused bytes after the load commands end;
  // findPadding() finds it. The load commands of the output must not go
  // beyond it.
  uint64_t HeaderLimit = 0;
  // The ranges that a new __unwind_info can use whatever the load commands
  // of the output are: the old table with the unused bytes after it and,
  // unless KeepUnwindAddress is set, the unused bytes after the last section
  // of __TEXT. Their bytes are checked once, not on every layout query. Empty
  // if the image has no __unwind_info or bytes of the old table are in
  // Occupied.
  SmallVector<Range, 2> FixedUnwindRanges;
  // True if the output is signed: the input is, or AddSignCommand is set.
  bool Sign = false;
  // True if the input has no signature and is for macOS, which does not run
  // arm64 code without one: the output gets LC_CODE_SIGNATURE.
  bool AddSignCommand = false;
  // True if a load command says that the image is for macOS.
  bool IsMacOS = false;
  // True if LC_SEGMENT_SPLIT_INFO has to stay; see parseCommand().
  bool NeedsSplitInfo = false;
  // True if the image has LC_SEGMENT_SPLIT_INFO.
  bool HasSplitInfo = false;
  // True if the image has LC_FUNCTION_STARTS.
  bool HasFunctionStarts = false;
  // entryoff of LC_MAIN, if the image has the command.
  std::optional<uint64_t> Entry;
  // The address that setEntryAddress() got, if it was called.
  std::optional<uint64_t> NewEntry;
  // The file range that LC_ENCRYPTION_INFO_64 names, if it is not empty. The
  // bytes are not encrypted: create() rejects an image that says they are.
  std::optional<Range> Crypt;
  // The properties of the signature of the input, if it has one.
  SigningInfo Signing;
  // The file name of the install name of a dylib. It is the identifier of
  // the signature that an unsigned input gets, unless setOutputName() was
  // called.
  std::string InstallName;
  // LC_SYMTAB and LC_DYSYMTAB; all zero if the image lacks the command.
  symtab_command Symtab{};
  dysymtab_command Dysymtab{};
  // Number of local symbols. They are the first ones of the symbol table.
  unsigned LocalCount = 0;

  // The changes that the caller requested.
  std::vector<Segment> NewSegments;
  std::vector<Patch> Patches;
  std::vector<OutputSymbol> Symbols;
  std::vector<uint64_t> NewStarts;
  // The table of setUnwindInfo().
  std::optional<std::string> UnwindBytes;
  // The address and the bytes of setHeaderPaddingBytes(); no bytes if no
  // islands are requested.
  uint64_t BankAddress = 0;
  std::string BankBytes;
  bool KeepUUID = false;
  bool MatchImageOffset = false;
  // The file name that setOutputName() was given.
  std::string OutputName;
  // The notes of the last write() for the user; see getNotes().
  std::vector<std::string> Notes;

  // Sort the ranges, drop empty ones and merge those that overlap or touch.
  static void mergeRanges(std::vector<Range> &Ranges) {
    llvm::sort(Ranges, [](Range A, Range B) { return A.Begin < B.Begin; });
    size_t N = 0;
    for (Range R : Ranges) {
      if (!R.size())
        continue;
      if (N && R.Begin <= Ranges[N - 1].End)
        Ranges[N - 1].End = std::max(Ranges[N - 1].End, R.End);
      else
        Ranges[N++] = R;
    }
    Ranges.resize(N);
  }
  // True if R overlaps one of Ranges, which mergeRanges() has put in order.
  static bool intersects(ArrayRef<Range> Ranges, Range R) {
    auto I = llvm::partition_point(Ranges,
                                   [&](Range X) { return X.End <= R.Begin; });
    return I != Ranges.end() && I->overlaps(R);
  }
  const SegmentInfo &text() const { return Segments[TextIndex]; }
  const SegmentInfo &linkedit() const { return Segments[LinkIndex]; }
  StringRef contents(const Piece &P) const {
    return File.substr(P.Offset, P.size());
  }
  // Clip to the first occupied byte, including references into bytes released
  // by command compaction, whose offsets can precede HeaderEnd.
  uint64_t unoccupiedEnd(uint64_t Begin, uint64_t End) const {
    auto I = llvm::partition_point(Occupied,
                                   [&](Range R) { return R.End <= Begin; });
    return I == Occupied.end() ? End : std::clamp(I->Begin, Begin, End);
  }
  bool canDropSplitInfo() const { return HasSplitInfo && !NeedsSplitInfo; }
  uint64_t originalSpace() const;
  uint64_t unsignedSignatureRoom() const {
    return Sign ? 0 : sizeof(linkedit_data_command);
  }
  uint64_t requiredCommands(bool AddSymbols) const;
  enum class SplitInfoPolicy { Keep, DropFirst, DropLast };
  uint64_t compactCommands(uint64_t End, SplitInfoPolicy Policy,
                           function_ref<void(size_t)> Reclaim = nullptr) const;
  std::optional<uint64_t> fileOffset(uint64_t VA, uint64_t Size) const;
  void reference(uint64_t VA);
  Error parseCommand(const MachOObjectFile::LoadCommandInfo &L);
  Error parseSegments();
  Error parseLinkEdit();
  Error readSymbols();
  Error readStarts(StringRef Data);
  Error readDataInCode(StringRef Data);
  void findPadding();
  struct Placement {
    LayoutPlan Plan;
    uint64_t CmdEnd = 0; // Includes space for external signing.
    std::vector<Edit> Edits;
    std::optional<Range> Table;
  };
  Expected<std::vector<Edit>> collectEdits(uint64_t CmdEnd) const;
  Expected<Placement>
  layout(const LayoutRequest &Request, SplitInfoPolicy Policy,
         std::optional<uint64_t> FixedBank = std::nullopt) const;
  Error makeSegments(std::vector<Command> &Out, uint64_t &VA,
                     uint64_t &FO) const;
  Error makeSymbols(std::string &Nlist, std::string &Strings,
                    std::string &Indirect) const;
  Error applyEdits(std::string &Output, std::vector<Command> &Cmds,
                   const Placement &Placed,
                   SmallVectorImpl<uint8_t> &OrdinalMap) const;
  Expected<uint32_t> appendLinkEdit(std::string &Output,
                                    std::vector<Command> &Cmds,
                                    std::vector<Piece> &Tail, StringRef ID,
                                    ArrayRef<uint8_t> OrdinalMap) const;
  Error build(std::string &Output, std::vector<std::string> &Messages,
              uint64_t FilePadding) const;
  uint64_t getUnwindDumpFilePadding() const;

public:
  explicit Writer(const MachOObjectFile &Obj) : Obj(Obj), File(Obj.getData()) {}
  Error parse();
  uint64_t getImageBase() const override { return text().VMAddr; }
  uint64_t getPageSize() const override { return PageSize; }
  uint64_t getNewSegmentAddress() const override { return linkedit().VMAddr; }
  Expected<LayoutPlan> planLayout(const LayoutRequest &Request) const override;
  void setHeaderPaddingBytes(uint64_t Address, std::string Bytes) override {
    BankAddress = Address;
    BankBytes = std::move(Bytes);
  }
  void addSegment(Segment S) override { NewSegments.push_back(std::move(S)); }
  void addPatch(uint64_t VA, ArrayRef<uint8_t> Bytes) override {
    Patches.push_back({fileOffset(VA, Bytes.size()), toStringRef(Bytes).str()});
  }
  void setUnwindInfo(std::string S) override { UnwindBytes = std::move(S); }
  void addSymbol(StringRef Name, uint64_t VA) override {
    Symbols.push_back({Name.str(), VA});
  }
  void addFunctionStart(uint64_t VA) override {
    if (!HasFunctionStarts)
      return;
    NewStarts.push_back(VA);
  }
  void setKeepUUID(bool Keep) override { KeepUUID = Keep; }
  void setEntryAddress(uint64_t VA) override { NewEntry = VA; }
  void setMatchImageOffset(bool Match) override { MatchImageOffset = Match; }
  void setOutputName(StringRef S) override {
    OutputName = sys::path::filename(S).str();
  }
  Error write(raw_pwrite_stream &OS) override;
  ArrayRef<std::string> getNotes() const override { return Notes; }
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
      LinkCommand = I;
    } else if (name(S.segname) == "__TEXT") {
      if (TextIndex != SIZE_MAX)
        return error("multiple __TEXT segments");
      TextIndex = Segments.size();
      TextCommand = I;
    }
    if (!fits(S.vmaddr, S.vmsize, UINT64_MAX) ||
        !fits(S.fileoff, S.filesize, File.size()) || S.filesize > S.vmsize)
      return error("invalid LC_SEGMENT_64 range: " + name(S.segname));
    if (S.flags & (SG_HIGHVM | SG_FVMLIB | SG_PROTECTED_VERSION_1))
      return error("unsupported LC_SEGMENT_64 flags on " + name(S.segname));
    // dyld accepts __DATA_CONST without SG_READ_ONLY in images with split info.
    if (name(S.segname) == "__DATA_CONST" && !(S.flags & SG_READ_ONLY))
      NeedsSplitInfo = true;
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
      Sections.push_back({H, Segments.size(), sizeof(S) + N * sizeof(H)});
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
    HasFunctionStarts = true;
    add(Kind::Starts, offsetof(linkedit_data_command, dataoff));
    break;
  case LC_DATA_IN_CODE:
    add(Kind::DataInCode, offsetof(linkedit_data_command, dataoff));
    break;
  case LC_SEGMENT_SPLIT_INFO:
    HasSplitInfo = true;
    add(Kind::SplitInfo, offsetof(linkedit_data_command, dataoff));
    break;
  case LC_DYLIB_CODE_SIGN_DRS:
    add(Kind::DRs, offsetof(linkedit_data_command, dataoff));
    break;
  case LC_CODE_SIGNATURE:
    add(Kind::Signature, offsetof(linkedit_data_command, dataoff));
    Sign = true;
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
  case LC_ID_DYLIB: {
    auto D = Obj.getDylibIDLoadCommand(L);
    InstallName =
        sys::path::filename(
            StringRef(C.Bytes).drop_front(D.dylib.name).split('\0').first)
            .str();
    break;
  }
  case LC_BUILD_VERSION:
    IsMacOS |= Obj.getBuildVersionLoadCommand(L).platform == PLATFORM_MACOS;
    break;
  case LC_VERSION_MIN_MACOSX:
    IsMacOS = true;
    break;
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
  if (Unwind)
    for (const InputSection &S : Sections)
      if (S.SegIndex == TextIndex && S.Header.size && !S.isVirtual() &&
          S.Header.addr + S.Header.size == Unwind->Header.addr) {
        UnwindPredecessor = &S;
        break;
      }
  if (Entry) {
    if (*Entry < HeaderEnd || *Entry >= text().FileSize ||
        !(SegHeaders[TextIndex].initprot & VM_PROT_EXECUTE))
      return error("LC_MAIN entryoff is not in __TEXT contents");
    reference(text().VMAddr + *Entry);
  }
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

void Writer::reference(uint64_t VA) {
  if (VA >= text().VMAddr && VA - text().VMAddr < text().FileSize)
    Referenced.push_back(VA - text().VMAddr);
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
      // An N_SECT end label belongs to its own section, not to the first
      // byte of the next. A symbol owned by __unwind_info still pins it.
      if (SectionSymbol && &Sections[S.n_sect - 1] == UnwindPredecessor &&
          S.n_value == Unwind->Header.addr)
        continue;
      reference(S.n_value);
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
    Starts.push_back(VA);
    // ld64.lld can give a trailing empty code atom a function start at the
    // end of __text. Keep the start, but it owns no byte of the adjacent
    // unwind table. Other kinds of references to that byte still count.
    if (UnwindPredecessor && VA == Unwind->Header.addr &&
        (SegHeaders[TextIndex].initprot & VM_PROT_EXECUTE) &&
        UnwindPredecessor->hasInstructions())
      continue;
    reference(VA);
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
    Range R{*Off, *Off + D.length};
    Occupied.push_back(R);
    NoPatch.push_back(R);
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
      for (uint64_t Target : Exports.Targets)
        reference(Target);
      // Pos accounts for the entire input LC range. Write only its live prefix.
      P.Count = *Used;
      break;
    }
    case Kind::Signature: {
      auto Info = readSigningInfo(B);
      if (!Info)
        return Info.takeError();
      Signing = std::move(*Info);
      break;
    }
    default:
      break;
    }
  }
  if (!padding(File.size()))
    return error("unclaimed trailing bytes in __LINKEDIT");
  for (uint64_t Off : Refs.Sites) {
    if (Off < HeaderEnd || !fits(Off, 8, linkedit().FileOff))
      return error("fixup inside headers or __LINKEDIT");
    Range R{Off, Off + 8};
    Occupied.push_back(R);
    NoPatch.push_back(R);
  }
  for (uint64_t Target : Refs.Targets) {
    // A rebase carries no section ordinal. An array's end pointer can be
    // indistinguishable from a pointer to the compact unwind header. Keep
    // both addresses valid: the array stays put and the table may only be
    // rebuilt in place. This does not waive any other reference to the table.
    if (UnwindPredecessor && Target == Unwind->Header.addr &&
        !UnwindPredecessor->hasInstructions()) {
      KeepUnwindAddress = true;
      continue;
    }
    reference(Target);
  }
  return readSymbols();
}

void Writer::findPadding() {
  // Only zero padding between known structures may be claimed. In particular,
  // don't erase unnamed payload just because it precedes the first section.
  llvm::sort(Referenced);
  Referenced.erase(std::unique(Referenced.begin(), Referenced.end()),
                   Referenced.end());
  for (uint64_t Off : Referenced)
    Occupied.push_back({Off, Off + 1});
  HeaderLimit = text().FileSize;
  if (Crypt)
    HeaderLimit = std::min(HeaderLimit, Crypt->Begin);
  uint64_t LastSection = HeaderEnd;
  for (const auto &S : Sections) {
    if (S.SegIndex != TextIndex)
      continue;
    uint64_t Start = S.Header.addr - getImageBase();
    if (Start >= HeaderEnd && Start < text().FileSize)
      HeaderLimit = std::min(HeaderLimit, Start);
    LastSection = std::max(LastSection, Start + S.Header.size);
    if (&S != Unwind && S.Header.size)
      Occupied.push_back({Start, Start + S.Header.size});
  }
  // An opaque, sectionless __TEXT has no boundary proving that the zero
  // bytes after the commands are linker padding.
  if (LastSection == HeaderEnd)
    HeaderLimit = HeaderEnd;
  mergeRanges(Occupied);
  mergeRanges(NoPatch);
  HeaderLimit = unoccupiedEnd(HeaderEnd, HeaderLimit);
  size_t N = File.slice(HeaderEnd, HeaderLimit).find_first_not_of('\0');
  if (N != StringRef::npos)
    HeaderLimit = HeaderEnd + N;
  if (!Unwind || intersects(Occupied, Unwind->fileRange()))
    return;
  const Range Old = Unwind->fileRange();
  const uint64_t Alignment =
      std::max<uint64_t>(4, uint64_t(1) << Unwind->Header.align);
  auto add = [&](uint64_t Begin, bool InPlace) {
    Begin = alignToPowerOf2(Begin, Alignment);
    uint64_t End = text().FileSize;
    if (Begin >= End || (InPlace && Begin != Old.Begin))
      return;
    End = unoccupiedEnd(Begin, End);
    const uint64_t KnownEnd = InPlace ? std::min(End, Old.End) : Begin;
    // With cryptid == 0 existing bytes are plaintext, but the command's
    // declared encryption range is not evidence of free padding.
    if (Crypt && Crypt->End > KnownEnd && Crypt->Begin < End)
      End = std::max(KnownEnd, Crypt->Begin);
    size_t N = File.slice(KnownEnd, End).find_first_not_of('\0');
    if (N != StringRef::npos)
      End = KnownEnd + N;
    if (Begin < End)
      FixedUnwindRanges.push_back({Begin, End});
  };
  add(Old.Begin, true);
  if (!KeepUnwindAddress)
    add(std::min(LastSection, text().FileSize), false);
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
  if (Error E = parseLinkEdit())
    return E;
  findPadding();
  AddSignCommand = !Sign && IsMacOS;
  Sign |= AddSignCommand;
  return Error::success();
}

uint64_t Writer::originalSpace() const {
  uint64_t Space = HeaderLimit - HeaderEnd;
  for (const Command &C : Commands)
    Space += C.reclaimable(NeedsSplitInfo);
  return Space;
}

uint64_t Writer::requiredCommands(bool AddSymbols) const {
  uint64_t Size =
      AddSignCommand ? sizeof(linkedit_data_command) : unsignedSignatureRoom();
  if ((AddSymbols || !Symbols.empty()) && !Symtab.cmd)
    Size += sizeof(symtab_command);
  return Size;
}

// End includes the LC_CODE_SIGNATURE an external signer may add later. Use the
// same removal decisions whether estimating the table or emitting it.
uint64_t Writer::compactCommands(uint64_t End, SplitInfoPolicy Policy,
                                 function_ref<void(size_t)> Reclaim) const {
  auto remove = [&](uint32_t Type) {
    for (auto [I, C] : enumerate(Commands)) {
      if (C.Type != Type)
        continue;
      uint64_t Size = C.reclaimable(NeedsSplitInfo);
      if (!Size)
        continue;
      End -= Size;
      if (Reclaim)
        Reclaim(I);
      // Among these commands llvm::object accepts only LC_BUILD_VERSION more
      // than once. Removing its tool entries is the last resort, so stop as
      // soon as the commands fit and keep the entries of the commands that
      // follow.
      if (Type == LC_BUILD_VERSION && End <= HeaderLimit)
        break;
    }
  };
  if (Policy == SplitInfoPolicy::DropFirst)
    remove(LC_SEGMENT_SPLIT_INFO);
  for (uint32_t Type : {LC_SOURCE_VERSION, LC_DATA_IN_CODE,
                        LC_DYLIB_CODE_SIGN_DRS, LC_BUILD_VERSION}) {
    if (End <= HeaderLimit)
      break;
    remove(Type);
  }
  if (Policy == SplitInfoPolicy::DropLast)
    remove(LC_SEGMENT_SPLIT_INFO);
  return End;
}

Error Writer::makeSegments(std::vector<Command> &Out, uint64_t &VA,
                           uint64_t &FO) const {
  const uint64_t FilePadding = FO - linkedit().FileOff;
  size_t NumSections = Sections.size();
  for (const Segment &S : NewSegments) {
    if (S.Name.empty() || S.Name.size() > 16 ||
        S.Name.find('\0') != std::string::npos)
      return error("invalid new segment name");
    if (llvm::any_of(
            SegHeaders,
            [&](const auto &H) { return name(H.segname) == S.Name; }) ||
        llvm::any_of(Out, [&](const Command &C) {
          return name(get<segment_command_64>(C.Bytes, 0).segname) == S.Name;
        }))
      return error("duplicate new segment name: " + S.Name);
    if (S.Sections.size() > UINT8_MAX - NumSections)
      return error("more than 255 Mach-O sections");
    NumSections += S.Sections.size();
    if (S.Address != VA || S.VMSize < S.Contents.size() || !S.VMSize ||
        !fits(S.VMSize, PageSize - 1, UINT64_MAX) || (S.Prot & ~7u))
      return error("invalid address, size or protections for new segment " +
                   S.Name);
    if (!(S.Prot & VM_PROT_READ) ||
        (S.Prot & VM_PROT_EXECUTE && S.Prot & VM_PROT_WRITE))
      return error(
          "unsupported new segment protections (expected R, RW, or RX): " +
          S.Name);
    segment_command_64 H{};
    H.cmd = LC_SEGMENT_64;
    H.nsects = S.Sections.size();
    H.cmdsize = getSegmentCommandSize(H.nsects);
    memcpy(H.segname, S.Name.data(), S.Name.size());
    H.vmaddr = VA;
    H.vmsize = alignToPowerOf2(S.VMSize, PageSize);
    H.fileoff = FO;
    H.filesize = alignToPowerOf2(S.Contents.size(), PageSize);
    H.maxprot = H.initprot = S.Prot;
    if (!fits(VA, H.vmsize, UINT64_MAX))
      return error("new segment VM address overflow");
    if (!fits(FO, H.filesize, UINT32_MAX))
      return make_error<FileLayoutLimit>(
          "new segment 32-bit file offset overflow");
    Command C{LC_SEGMENT_64, std::string(H.cmdsize, 0)};
    put(C.Bytes, 0, H);
    uint64_t SectionEnd = VA;
    for (auto [I, Sec] : enumerate(S.Sections)) {
      if (Sec.Name.empty() || Sec.Name.size() > 16 ||
          Sec.Name.find('\0') != std::string::npos ||
          Sec.Address < SectionEnd ||
          !fits(Sec.Address - VA, Sec.Size, S.VMSize) || Sec.Align >= 63 ||
          (Sec.Address & ((uint64_t(1) << Sec.Align) - 1)))
        return error("invalid new section name, bounds or alignment in " +
                     S.Name);
      section_64 SH{};
      memcpy(SH.segname, H.segname, sizeof(SH.segname));
      memcpy(SH.sectname, Sec.Name.data(), Sec.Name.size());
      SH.addr = Sec.Address;
      SH.size = Sec.Size;
      SH.align = Sec.Align;
      SH.flags = Sec.Flags;
      uint32_t Type = Sec.Flags & SECTION_TYPE;
      // The API carries bytes and attributes, not new indirect symbols,
      // bind/rebase sites, stub strides or relocations.
      if (Type != S_REGULAR && Type != S_CSTRING_LITERALS &&
          Type != S_4BYTE_LITERALS && Type != S_8BYTE_LITERALS &&
          Type != S_16BYTE_LITERALS && !isVirtualSection(Type))
        return error("unsupported new section type in " + Sec.Name);
      if (Sec.Flags & (S_ATTR_EXT_RELOC | S_ATTR_LOC_RELOC))
        return error("unsupported relocations on new section " + Sec.Name);
      if (!isVirtualSection(Type)) {
        if (!fits(SH.addr - VA, SH.size, S.Contents.size()))
          return error("new section exceeds segment contents: " + Sec.Name);
        SH.offset = FO + (SH.addr - VA);
        const uint64_t Mask = (uint64_t(1) << Sec.Align) - 1;
        if (SH.offset & Mask) {
          if (FilePadding && !((SH.offset - FilePadding) & Mask))
            return make_error<FileLayoutLimit>(
                "misaligned new section file offset");
          return error("misaligned new section file offset");
        }
      } else if (SH.size && SH.addr - VA < S.Contents.size())
        return error("zerofill section overlaps new segment contents");
      SectionEnd = SH.addr + SH.size;
      put(C.Bytes, sizeof(H) + I * sizeof(SH), SH);
    }
    Out.push_back(std::move(C));
    VA += H.vmsize;
    FO += H.filesize;
  }
  return Error::success();
}

// Mach-O STABS use n_sect for section ordinals on address-bearing entries.
// N_OSO is exceptional: its n_sect can hold the object file's CPU subtype.
Error remapSymbols(std::string &Nlist, ArrayRef<uint8_t> Ordinals) {
  if (Ordinals.empty())
    return Error::success();
  for (size_t Pos = 0; Pos != Nlist.size(); Pos += sizeof(nlist_64)) {
    auto N = get<nlist_64>(Nlist, Pos);
    if (!N.n_sect || N.n_type == N_OSO)
      continue;
    if (N.n_type & N_STAB) {
      switch (N.n_type) {
      case N_GSYM:
      case N_FUN:
      case N_STSYM:
      case N_LCSYM:
      case N_BNSYM:
      case N_SLINE:
      case N_ENSYM:
      case N_SO:
      case N_SOL:
      case N_ENTRY:
      case N_ECOMM:
      case N_ECOML:
        break;
      default:
        return error("unmodeled STABS n_sect for type 0x" +
                     Twine::utohexstr(N.n_type));
      }
    } else if ((N.n_type & N_TYPE) != N_SECT) {
      return error("unsupported non-section symbol with a nonzero n_sect");
    }
    if (N.n_sect >= Ordinals.size())
      return error("LC_SYMTAB section ordinal out of range");
    Nlist[Pos + offsetof(nlist_64, n_sect)] = Ordinals[N.n_sect];
  }
  return Error::success();
}

Error Writer::makeSymbols(std::string &Nlist, std::string &Strings,
                          std::string &Indirect) const {
  if (Symbols.empty())
    return Error::success();
  if (!fits(Symtab.nsyms, Symbols.size(), UINT32_MAX / sizeof(nlist_64)))
    return error("LC_SYMTAB nlist count overflow");
  size_t InsertAt = size_t(LocalCount) * sizeof(nlist_64);
  if (Strings.empty())
    Strings.append(1, '\0');
  std::string NewSymbols(Symbols.size() * sizeof(nlist_64), 0);
  for (auto [I, Sym] : enumerate(Symbols)) {
    if (Sym.Name.empty() || Sym.Name.find('\0') != std::string::npos ||
        !fits(Strings.size(), Sym.Name.size() + 1, UINT32_MAX - 7))
      return error("invalid symbol name or string table overflow");
    unsigned Ordinal = Sections.size() + !BankBytes.empty();
    nlist_64 N{};
    for (const Segment &S : NewSegments) {
      for (const Section &Sec : S.Sections) {
        ++Ordinal;
        if (Sym.Address >= Sec.Address && Sym.Address - Sec.Address < Sec.Size)
          N.n_sect = Ordinal;
      }
    }
    if (!N.n_sect)
      return error("symbol " + Sym.Name + " is not in a new section");
    N.n_strx = Strings.size();
    N.n_type = N_SECT;
    N.n_value = Sym.Address;
    put(NewSymbols, I * sizeof(N), N);
    Strings.append(Sym.Name);
    Strings.push_back('\0');
  }
  Nlist.insert(InsertAt, NewSymbols);
  Strings.resize(alignTo<8>(Strings.size()), 0);
  for (size_t Off = 0; Off != Indirect.size(); Off += 4) {
    uint32_t Index = read32le(Indirect.data() + Off);
    if (!(Index & (INDIRECT_SYMBOL_LOCAL | INDIRECT_SYMBOL_ABS)) &&
        Index >= LocalCount) {
      if (!fits(Index, Symbols.size(), INDIRECT_SYMBOL_ABS - 1))
        return error("indirect symbol index overflow");
      write32le(Indirect.data() + Off, Index + Symbols.size());
    }
  }
  return Error::success();
}

Expected<std::vector<Edit>> Writer::collectEdits(uint64_t CmdEnd) const {
  std::vector<Edit> Edits;
  Edits.reserve(Patches.size());
  for (const Patch &P : Patches) {
    if (!P.Offset)
      return error(
          "patch outside original file-backed segments (or in __LINKEDIT)");
    if (*P.Offset < std::max(HeaderEnd, CmdEnd))
      return error("patch overlaps Mach-O headers or signing reserve");
    if (!P.Bytes.empty())
      Edits.push_back({{*P.Offset, *P.Offset + P.Bytes.size()}, P.Bytes});
  }
  llvm::sort(Edits, [](const Edit &A, const Edit &B) {
    return A.FileRange.Begin < B.FileRange.Begin;
  });
  uint64_t End = 0;
  auto I = NoPatch.begin();
  for (const Edit &E : Edits) {
    Range R = E.FileRange;
    if (End > R.Begin)
      return error("overlapping byte patches");
    End = R.End;
    while (I != NoPatch.end() && I->End <= R.Begin)
      ++I;
    if (I != NoPatch.end() && I->overlaps(R))
      return error("patch overlaps fixup or reserved data");
  }
  return Edits;
}

Expected<Writer::Placement>
Writer::layout(const LayoutRequest &R, SplitInfoPolicy Policy,
               std::optional<uint64_t> FixedBank) const {
  if (R.SegmentCommandBytes > UINT32_MAX || R.UnwindSize > UINT32_MAX ||
      R.IslandBytes > UINT32_MAX)
    return error(
        "requested layout exceeds the Mach-O writer's 32-bit file limit");
  const uint64_t CodeAlign = 4;
  if (R.IslandBytes % CodeAlign ||
      (R.IslandBytes && FixedBank && *FixedBank % CodeAlign))
    return error(
        "header padding bank address and size must be instruction aligned");
  Placement Out;
  LayoutPlan &P = Out.Plan;
  const uint64_t BaseAdded =
      R.SegmentCommandBytes + requiredCommands(R.AddSymbols);
  // A real branch island section needs its own record in the original __TEXT
  // LC. Even a speculative bank offer must pay for it, but a table-only request
  // must not. Compaction can make the two command ends differ by less than
  // sizeof(section_64), or even put the larger plan's end before the smaller.
  const uint64_t BankCmdEnd =
      compactCommands(HeaderEnd + BaseAdded + sizeof(section_64), Policy);
  const uint64_t Added = BaseAdded + (R.IslandBytes ? sizeof(section_64) : 0);
  Out.CmdEnd =
      R.IslandBytes ? BankCmdEnd : compactCommands(HeaderEnd + Added, Policy);
  const uint64_t Metadata = Added - R.SegmentCommandBytes;
  const uint64_t Space = originalSpace();
  P.LoadCommandSpace = Space - std::min(Space, Metadata);
  uint64_t QueuedSections = 0;
  for (const Segment &S : NewSegments)
    QueuedSections += S.Sections.size();
  uint64_t NewSections = std::max(QueuedSections, R.NewSectionCount);
  const bool OrdinaryFit = fits(Sections.size(), NewSections, UINT8_MAX);
  const bool HasOrdinal =
      OrdinaryFit && Sections.size() + NewSections < UINT8_MAX;
  P.SectionOrdinalsFit = OrdinaryFit && (!R.IslandBytes || HasOrdinal);
  P.KeepsUnwindAddress = KeepUnwindAddress;
  const bool HasName = llvm::none_of(Sections, [&](const InputSection &S) {
    return S.SegIndex == TextIndex &&
           name(S.Header.sectname) == "__bolt_islands";
  });
  if (R.IslandBytes && !HasName)
    return error("__TEXT already has a __bolt_islands section");
  if (R.UnwindSize && !Unwind)
    return error("missing __TEXT,__unwind_info section");
  const uint64_t Align =
      Unwind ? std::max<uint64_t>(4, uint64_t(1) << Unwind->Header.align) : 1;
  const bool CanRetry =
      canDropSplitInfo() && Policy != SplitInfoPolicy::DropLast;
  const uint64_t EditLimit = std::min(Out.CmdEnd, HeaderLimit);
  auto Edits = collectEdits(CanRetry ? HeaderEnd : EditLimit);
  if (!Edits)
    return Edits.takeError();
  Out.Edits = std::move(*Edits);
  // An edit in the padding can fit after reclaiming optional split info.
  if (CanRetry && !Out.Edits.empty() &&
      Out.Edits.front().FileRange.Begin < EditLimit)
    return Out;
  auto firstEdit = [&](uint64_t Begin) {
    return llvm::partition_point(
        Out.Edits, [&](const Edit &E) { return E.FileRange.End <= Begin; });
  };
  bool Replaceable = Unwind != nullptr;
  if (Unwind) {
    Range Old = Unwind->fileRange();
    auto I = firstEdit(Old.Begin);
    if (intersects(Occupied, Old) ||
        (I != Out.Edits.end() && I->FileRange.overlaps(Old))) {
      if (R.UnwindSize)
        return error(
            "cannot replace referenced or patched original __unwind_info");
      Replaceable = false;
    }
  }
  // Prefer in-place then tail placement, with or without a bank. A patch
  // truncates the capacity at a fixed start.
  if (Replaceable) {
    for (Range Free : FixedUnwindRanges) {
      auto I = firstEdit(Free.Begin);
      if (I != Out.Edits.end())
        Free.End = std::clamp(I->FileRange.Begin, Free.Begin, Free.End);
      P.UnwindCapacity = std::max(P.UnwindCapacity, Free.size());
      if (!Out.Table && R.UnwindSize && Free.size() >= R.UnwindSize)
        Out.Table = Range{Free.Begin, Free.Begin + R.UnwindSize};
    }
  }
  // A total for a fresh link, not a deficit. Do not depend on the linker
  // emitting reclaimable commands or reproducing the input alignment phase.
  uint64_t Hint = Added + R.IslandBytes + (R.IslandBytes ? CodeAlign - 1 : 0);
  if (R.UnwindSize && !Out.Table)
    Hint += R.UnwindSize + Align - 1;
  P.RequiredHeaderPad = alignTo<16>(Hint);
  if (!P.SectionOrdinalsFit || Out.CmdEnd > HeaderLimit) {
    P.UnwindCapacity = 0;
    return Out;
  }
  const auto &T = SegHeaders[TextIndex];
  constexpr unsigned RX = VM_PROT_READ | VM_PROT_EXECUTE;
  // For the hypothetical bank case a larger LC can run into an ordinary
  // patch that was valid for the table-only request. Do not offer that bank.
  bool CanHostIslands =
      HasOrdinal && HasName && T.initprot == RX && T.maxprot == RX &&
      BankCmdEnd <= HeaderLimit &&
      (Out.Edits.empty() || BankCmdEnd <= Out.Edits.front().FileRange.Begin);
  bool NeedsHeaderTable = R.UnwindSize && !Out.Table;
  bool BankFits = false;
  std::optional<Range> PairedTable;
  auto gaps = [&](uint64_t CmdEnd, function_ref<void(Range)> Visit) {
    uint64_t Begin = CmdEnd, End = unoccupiedEnd(CmdEnd, HeaderLimit);
    for (const Edit &E : Out.Edits) {
      Range Patch = E.FileRange;
      if (Patch.Begin >= End)
        break;
      if (Begin < Patch.Begin)
        Visit({Begin, Patch.Begin});
      Begin = Patch.End;
    }
    if (Begin < End)
      Visit({Begin, End});
  };
  auto packTable = [&](uint64_t Top) -> Range {
    uint64_t Start = alignDown(Top - R.UnwindSize, Align);
    return {Start, Start + R.UnwindSize};
  };
  if (Replaceable && !KeepUnwindAddress)
    gaps(Out.CmdEnd, [&](Range G) {
      uint64_t Start = alignToPowerOf2(G.Begin, Align);
      if (Start >= G.End)
        return;
      P.UnwindCapacity = std::max(P.UnwindCapacity, G.End - Start);
      if (NeedsHeaderTable && R.UnwindSize <= G.End - Start)
        Out.Table = packTable(G.End);
    });
  if (CanHostIslands && !(NeedsHeaderTable && KeepUnwindAddress))
    gaps(BankCmdEnd, [&](Range G) {
      // With no table, or with a table located outside the header, the
      // bank's own section is the first obstacle to external LC growth.
      uint64_t First = G.Begin;
      if (NeedsHeaderTable)
        First = alignToPowerOf2(First, Align) + R.UnwindSize;
      First = alignToPowerOf2(std::max(First, HeaderEnd), CodeAlign);
      G.End = alignDown(G.End, CodeAlign);
      if (First >= G.End)
        return;
      uint64_t Size = G.End - First;
      if (P.Islands.Size <= Size)
        P.Islands = {getImageBase() + First, Size};
      if (!R.IslandBytes || R.IslandBytes > Size)
        return;
      uint64_t Bank = G.End - R.IslandBytes;
      if (FixedBank) {
        if (*FixedBank < getImageBase() + First ||
            !fits(*FixedBank - getImageBase(), R.IslandBytes, G.End))
          return;
        Bank = *FixedBank - getImageBase();
      }
      BankFits = true;
      if (NeedsHeaderTable)
        PairedTable = packTable(Bank);
    });
  if (R.IslandBytes && NeedsHeaderTable)
    Out.Table = PairedTable;
  P.Fits = (!R.UnwindSize || Out.Table) && (!R.IslandBytes || BankFits);
  return Out;
}

Expected<MachOWriter::LayoutPlan>
Writer::planLayout(const LayoutRequest &R) const {
  // Report the maximum capacity: optional split info can also make room for
  // an unwind table or island bank, even when the commands themselves fit.
  auto Out = layout(R, canDropSplitInfo() ? SplitInfoPolicy::DropLast
                                          : SplitInfoPolicy::Keep);
  if (!Out)
    return Out.takeError();
  return Out->Plan;
}

Error Writer::applyEdits(std::string &Output, std::vector<Command> &Cmds,
                         const Placement &Placed,
                         SmallVectorImpl<uint8_t> &OrdinalMap) const {
  uint64_t CmdEnd = Placed.CmdEnd - unsignedSignatureRoom();
  const std::optional<Range> &UnwindOut = Placed.Table;
  std::string &Bytes = Cmds[TextCommand].Bytes;
  bool SortText = !BankBytes.empty();
  if (UnwindOut) {
    section_64 H = Unwind->Header;
    H.offset = UnwindOut->Begin;
    H.addr = text().VMAddr + H.offset;
    H.size = UnwindOut->size();
    put(Bytes, Unwind->CmdOffset, H);
    SortText |= H.addr != Unwind->Header.addr;
  }
  if (SortText) {
    // __TEXT sections are emitted in VA order. Carry every old section's
    // global ordinal, including sections of the following segments. The
    // island has no input ordinal; zero is never a section ordinal.
    SmallVector<std::pair<section_64, unsigned>> Sorted;
    OrdinalMap.resize(Sections.size() + 1);
    unsigned First = 1;
    for (auto [I, Sec] : enumerate(Sections)) {
      if (Sec.SegIndex < TextIndex)
        ++First;
      OrdinalMap[I + 1] =
          I + 1 + (!BankBytes.empty() && Sec.SegIndex > TextIndex);
      if (Sec.SegIndex == TextIndex)
        Sorted.emplace_back(get<section_64>(Bytes, Sec.CmdOffset), I + 1);
    }
    if (!BankBytes.empty()) {
      section_64 Bank{};
      memcpy(Bank.segname, "__TEXT", sizeof("__TEXT"));
      memcpy(Bank.sectname, "__bolt_islands", sizeof("__bolt_islands"));
      Bank.addr = BankAddress;
      Bank.offset = BankAddress - getImageBase();
      Bank.size = BankBytes.size();
      Bank.align = 2;
      Bank.flags =
          S_REGULAR | S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS;
      Sorted.emplace_back(Bank, 0);
      auto H = SegHeaders[TextIndex];
      ++H.nsects;
      H.cmdsize = getSegmentCommandSize(H.nsects);
      Bytes.resize(H.cmdsize);
      put(Bytes, 0, H);
    }
    llvm::stable_sort(Sorted, [](const auto &A, const auto &B) {
      return A.first.addr < B.first.addr;
    });
    bool Changed = !BankBytes.empty();
    for (auto [I, Item] : enumerate(Sorted)) {
      auto &[Section, OldOrdinal] = Item;
      if (OldOrdinal) {
        OrdinalMap[OldOrdinal] = First + I;
        Changed |= OldOrdinal != First + I;
      }
      put(Bytes, sizeof(segment_command_64) + I * sizeof(section_64), Section);
    }
    if (!Changed)
      OrdinalMap.clear();
  }

  Output.assign(File.data(), linkedit().FileOff);
  if (CmdEnd < HeaderEnd)
    memset(Output.data() + CmdEnd, 0, HeaderEnd - CmdEnd);
  for (const auto &[R, B] : Placed.Edits)
    memcpy(Output.data() + R.Begin, B.data(), B.size());
  if (!BankBytes.empty())
    memcpy(Output.data() + (BankAddress - getImageBase()), BankBytes.data(),
           BankBytes.size());
  if (UnwindOut) {
    Range Old = Unwind->fileRange();
    memset(Output.data() + Old.Begin, 0, Old.size());
    memcpy(Output.data() + UnwindOut->Begin, UnwindBytes->data(),
           UnwindOut->size());
  }
  return Error::success();
}

Expected<uint32_t> Writer::appendLinkEdit(std::string &Output,
                                          std::vector<Command> &Cmds,
                                          std::vector<Piece> &Tail,
                                          StringRef ID,
                                          ArrayRef<uint8_t> OrdinalMap) const {
  auto stored = [&](Kind K) -> std::string {
    for (const Piece &P : Pieces)
      if (P.K == K)
        return contents(P).str();
    return {};
  };
  std::string Nlist = stored(Kind::Symbols), Strings = stored(Kind::Strings),
              Indirect = stored(Kind::Indirect);
  if (Error E = remapSymbols(Nlist, OrdinalMap))
    return E;
  if (Error E = makeSymbols(Nlist, Strings, Indirect))
    return E;
  for (auto &C : Cmds)
    if (C.Type == LC_DYSYMTAB) {
      dysymtab_command D = Dysymtab;
      if (!Symbols.empty()) {
        D.nlocalsym += Symbols.size();
        D.iextdefsym = D.nlocalsym;
        D.iundefsym = D.iextdefsym + D.nextdefsym;
      }
      // These five tables were verified empty on input; clear their unused
      // offsets.
      D.tocoff = D.modtaboff = D.extrefsymoff = D.extreloff = D.locreloff = 0;
      put(C.Bytes, 0, D);
    }
  std::vector<uint64_t> AllStarts = Starts;
  for (uint64_t VA : NewStarts) {
    bool InCode = false;
    for (auto [I, S] : enumerate(Segments))
      InCode |= (SegHeaders[I].initprot & VM_PROT_EXECUTE) && VA >= S.VMAddr &&
                VA - S.VMAddr < S.FileSize;
    for (const Segment &S : NewSegments)
      InCode |= (S.Prot & VM_PROT_EXECUTE) && VA >= S.Address &&
                VA - S.Address < S.Contents.size();
    if (!InCode || VA <= getImageBase())
      return error(
          "new LC_FUNCTION_STARTS address is not in executable file contents");
    AllStarts.push_back(VA);
  }
  llvm::sort(AllStarts);
  std::string EncodedStarts;
  if (llvm::any_of(Tail, [](const Piece &P) { return P.K == Kind::Starts; })) {
    uint64_t Last = getImageBase();
    for (uint64_t VA : AllStarts)
      if (VA != Last) {
        uint8_t Buf[10];
        unsigned Len = encodeULEB128(VA - Last, Buf);
        EncodedStarts.append(reinterpret_cast<char *>(Buf), Len);
        Last = VA;
      }
    EncodedStarts.push_back('\0');
    EncodedStarts.resize(alignTo<8>(EncodedStarts.size()), 0);
  }

  uint32_t SignatureOff = 0;
  llvm::stable_sort(Tail, [](const Piece &A, const Piece &B) {
    if (A.K == Kind::Signature || B.K == Kind::Signature)
      return A.K != Kind::Signature && B.K == Kind::Signature;
    return std::tie(A.Offset, A.K) < std::tie(B.Offset, B.K);
  });
  for (const Piece &P : Tail) {
    Command &C = Cmds[P.Cmd];
    if (C.Omit)
      continue;
    StringRef Data = P.Count ? contents(P) : StringRef();
    std::string Fixups;
    switch (P.K) {
    case Kind::Fixups:
      if (!NewSegments.empty()) {
        DyldReferences Refs;
        auto New = rewriteChainedFixups(Data, File, Segments, getImageBase(),
                                        NewSegments.size(), Refs);
        if (!New)
          return New.takeError();
        Fixups = std::move(*New);
        Data = Fixups;
      }
      break;
    case Kind::Starts:
      Data = EncodedStarts;
      break;
    case Kind::Symbols:
      Data = Nlist;
      break;
    case Kind::Strings:
      Data = Strings;
      break;
    case Kind::Indirect:
      Data = Indirect;
      break;
    default:
      break;
    }
    bool Signature = P.K == Kind::Signature;
    if (Data.empty() && !Signature) {
      C.set32(P.Field, 0);
      C.set32(P.Field + 4, 0);
      continue;
    }
    uint64_t Offset = alignToPowerOf2(Output.size(), Signature ? 16 : 8);
    uint64_t Size = Data.size();
    // Apple linkedit tools expect the export LC to include its pointer padding.
    if (P.K == Kind::Exports)
      Size = alignTo<8>(Size);
    if (Signature) {
      if (Offset > UINT32_MAX)
        return make_error<FileLayoutLimit>(
            "32-bit code signature offset overflow");
      auto SizeOrErr = signatureSize(Offset, ID);
      if (!SizeOrErr)
        return SizeOrErr.takeError();
      Size = *SizeOrErr;
    }
    if (!fits(Offset, Size, UINT32_MAX))
      return make_error<FileLayoutLimit>(
          "32-bit __LINKEDIT offset or size overflow");
    C.set32(P.Field, Offset);
    C.set32(P.Field + 4, Size / P.Stride);
    Output.resize(Offset, 0);
    if (Signature)
      SignatureOff = Offset;
    else
      Output.append(Data.data(), Data.size());
    Output.resize(Offset + Size, 0);
  }
  return SignatureOff;
}

uint64_t Writer::getUnwindDumpFilePadding() const {
  if (!MatchImageOffset || NewSegments.empty())
    return 0;
  const Segment &First = NewSegments.front();

  // See setMatchImageOffset(). Not for a larger gap: the file would get the
  // size of the memory that the image only reserves.
  if (First.Address < getImageBase())
    return 0;
  const uint64_t ImageOffset = First.Address - getImageBase();
  const uint64_t FileOffset = linkedit().FileOff;
  if (ImageOffset <= FileOffset || ImageOffset - FileOffset > PageSize)
    return 0;
  return ImageOffset - FileOffset;
}

Error Writer::build(std::string &Output, std::vector<std::string> &Messages,
                    uint64_t FilePadding) const {
  uint64_t NewVA = linkedit().VMAddr, NewFO = linkedit().FileOff + FilePadding;
  std::vector<Command> SegCmds;
  if (Error E = makeSegments(SegCmds, NewVA, NewFO))
    return E;
  auto Cmds = Commands;
  if (NewEntry) {
    if (Header.filetype != MH_EXECUTE || !Entry)
      return error("setting an entry requires an executable with LC_MAIN");
    uint64_t VA = *NewEntry;
    unsigned Width = Header.cputype == CPU_TYPE_ARM64 ? 4 : 1;
    bool Executable = false;
    if (auto Off = fileOffset(VA, Width)) {
      for (auto [I, S] : enumerate(Segments))
        if (VA >= S.VMAddr && fits(VA - S.VMAddr, Width, S.FileSize) &&
            *Off >= HeaderLimit && (SegHeaders[I].initprot & VM_PROT_EXECUTE))
          Executable = true;
    }
    for (const Segment &S : NewSegments)
      if (VA >= S.Address && fits(VA - S.Address, Width, S.Contents.size()) &&
          (S.Prot & VM_PROT_EXECUTE))
        Executable = true;
    if (!Executable || VA < getImageBase() || VA % Width)
      return error("LC_MAIN entry is not aligned file-backed executable code");
    // entryoff is the distance of the entry from the Mach-O header, as
    // ld64.lld computes it (LCMain in lld/MachO/Writer.cpp). A segment
    // without file contents before the entry makes it larger than the
    // offset of the entry in the file.
    for (Command &C : Cmds)
      if (C.Type == LC_MAIN)
        write64le(C.Bytes.data() + offsetof(entry_point_command, entryoff),
                  VA - getImageBase());
  }
  auto Tail = Pieces;
  LayoutRequest Request;
  for (const Command &C : SegCmds)
    Request.SegmentCommandBytes += C.Bytes.size();
  Request.AddSymbols = !Symbols.empty();
  Request.UnwindSize = UnwindBytes ? UnwindBytes->size() : 0;
  Request.IslandBytes = BankBytes.size();
  SplitInfoPolicy Policy = SplitInfoPolicy::Keep;
  auto Placed = layout(Request, Policy, BankAddress);
  if (!Placed)
    return Placed.takeError();
  // Once split info has to go, try using its space before removing any
  // other metadata. Dropping it last may leave more room for the table,
  // bank or patches after the commands, as advertised by planLayout().
  for (SplitInfoPolicy Retry :
       {SplitInfoPolicy::DropFirst, SplitInfoPolicy::DropLast}) {
    if (Placed->Plan.Fits || !Placed->Plan.SectionOrdinalsFit ||
        !canDropSplitInfo())
      break;
    Policy = Retry;
    Placed = layout(Request, Policy, BankAddress);
    if (!Placed)
      return Placed.takeError();
  }
  if (!Placed->Plan.Fits) {
    const LayoutPlan &P = Placed->Plan;
    if (!P.SectionOrdinalsFit)
      return error("no Mach-O section ordinal available for __bolt_islands "
                   "(255 section limit)");
    std::string Hint = ("; relink with -Wl,-headerpad,0x" +
                        Twine::utohexstr(P.RequiredHeaderPad))
                           .str();
    if (Placed->CmdEnd > HeaderLimit)
      return error("load commands need " + Twine(Placed->CmdEnd - HeaderLimit) +
                   " more bytes" + Hint);
    if (KeepUnwindAddress && Request.UnwindSize > P.UnwindCapacity)
      return error("__TEXT,__unwind_info must fit at its original address: "
                   "a rebase targets its shared boundary with the preceding "
                   "section");
    if (Request.UnwindSize > P.UnwindCapacity)
      return error(
          "__TEXT,__unwind_info does not fit in unreferenced __TEXT padding" +
          Hint);
    if (P.Islands.Size >= Request.IslandBytes)
      return error(
          "header padding bank address conflicts with the final layout");
    return error("header padding bank does not fit in a free RX gap" + Hint);
  }
  uint64_t CmdEnd = HeaderEnd + Request.SegmentCommandBytes +
                    (Request.IslandBytes ? sizeof(section_64) : 0);
  auto addCommand = [&](uint32_t Type, uint32_t Size) {
    CmdEnd += Size;
    Cmds.push_back({Type, std::string(Size, 0)});
    Cmds.back().set32(offsetof(load_command, cmd), Type);
    Cmds.back().set32(offsetof(load_command, cmdsize), Size);
    return Cmds.size() - 1;
  };
  auto position = [&](Kind K) -> uint32_t {
    // No input offset exists for this table. Put it before the first
    // canonically later piece, keeping the relative order of all old bytes.
    for (const Piece &P : Pieces)
      if (P.K > K && P.Offset)
        return P.Offset;
    return File.size();
  };
  if (!Symbols.empty() && !Symtab.cmd) {
    size_t I = addCommand(LC_SYMTAB, sizeof(symtab_command));
    Tail.push_back({Kind::Symbols, I, offsetof(symtab_command, symoff),
                    position(Kind::Symbols), 0, sizeof(nlist_64)});
    Tail.push_back({Kind::Strings, I, offsetof(symtab_command, stroff),
                    position(Kind::Strings), 0, 1});
  }
  if (AddSignCommand) {
    size_t I = addCommand(LC_CODE_SIGNATURE, sizeof(linkedit_data_command));
    Tail.push_back({Kind::Signature, I,
                    offsetof(linkedit_data_command, dataoff),
                    uint32_t(File.size()), 0, 1});
  }
  const uint64_t Room = unsignedSignatureRoom();
  auto reclaim = [&](size_t I) {
    Command &C = Cmds[I];
    if (C.Type == LC_BUILD_VERSION) {
      unsigned Count = C.u32(offsetof(build_version_command, ntools));
      C.Bytes.resize(sizeof(build_version_command));
      C.set32(offsetof(build_version_command, cmdsize), C.Bytes.size());
      C.set32(offsetof(build_version_command, ntools), 0);
      Messages.push_back(
          ("removed LC_BUILD_VERSION tool entries: " + Twine(Count)).str());
    } else {
      C.Omit = true;
      Messages.push_back("removed " + commandName(C.Type));
    }
  };
  CmdEnd = compactCommands(CmdEnd + Room, Policy, reclaim) - Room;
  const uint64_t PlannedEnd = Placed->CmdEnd - Room;
  auto commandSizeError = [&](uint64_t ActualEnd) {
    return error("internal error: load command layout changed between planning "
                 "and writing (planned " +
                 Twine(PlannedEnd - sizeof(Header)) + " bytes, got " +
                 Twine(ActualEnd - sizeof(Header)) + " bytes)");
  };
  if (CmdEnd != PlannedEnd)
    return commandSizeError(CmdEnd);

  for (Piece &P : Tail)
    if (!P.Offset && !P.Count)
      P.Offset = position(P.K);
  SmallVector<uint8_t> OrdinalMap;
  if (Error E = applyEdits(Output, Cmds, *Placed, OrdinalMap))
    return E;
  Output.append(FilePadding, '\0');
  for (const Segment &S : NewSegments) {
    Output.append(S.Contents);
    Output.resize(alignToPowerOf2(Output.size(), PageSize), 0);
  }
  assert(Output.size() == NewFO);
  StringRef ID = Signing.Identifier;
  if (AddSignCommand) {
    ID = OutputName;
    if (ID.empty())
      ID = InstallName;
    if (ID.empty())
      ID = sys::path::filename(Obj.getFileName());
    if (ID.empty())
      return error("missing signing identifier; set an output name");
  }
  auto SignatureOff = appendLinkEdit(Output, Cmds, Tail, ID, OrdinalMap);
  if (!SignatureOff)
    return SignatureOff.takeError();
  auto LH = SegHeaders[LinkIndex];
  LH.vmaddr = NewVA;
  LH.fileoff = NewFO;
  LH.filesize = Output.size() - NewFO;
  LH.vmsize = alignToPowerOf2(LH.filesize, PageSize);
  if (!fits(NewVA, LH.vmsize, UINT64_MAX))
    return make_error<FileLayoutLimit>("__LINKEDIT VM address overflow");
  put(Cmds[LinkCommand].Bytes, 0, LH);
  mach_header_64 OutHeader = Header;
  OutHeader.ncmds = SegCmds.size() +
                    llvm::count_if(Cmds, [](const auto &C) { return !C.Omit; });
  OutHeader.sizeofcmds = CmdEnd - sizeof(Header);
  put(Output, 0, OutHeader);
  std::optional<size_t> UUID;
  uint64_t Pos = sizeof(Header);
  auto emit = [&](const Command &C) -> Error {
    const uint64_t End = Pos + C.Bytes.size();
    if (End > CmdEnd)
      return commandSizeError(End);
    if (C.Type == LC_UUID)
      UUID = Pos + offsetof(uuid_command, uuid);
    memcpy(Output.data() + Pos, C.Bytes.data(), C.Bytes.size());
    Pos = End;
    return Error::success();
  };
  for (auto [I, C] : enumerate(Cmds)) {
    if (I == LinkCommand)
      for (const auto &S : SegCmds)
        if (Error E = emit(S))
          return E;
    if (!C.Omit) {
      if (C.Type == LC_SEGMENT_SPLIT_INFO)
        Messages.emplace_back(
            "kept LC_SEGMENT_SPLIT_INFO for the original code only; "
            "output is not for the dyld shared cache");
      if (Error E = emit(C))
        return E;
    }
  }
  if (Pos != CmdEnd)
    return commandSizeError(Pos);
  if (UUID && !KeepUUID) {
    memset(Output.data() + *UUID, 0, 16);
    auto Digest = MD5::hash(arrayRefFromStringRef(Output));
    Digest[6] = (Digest[6] & 0x0f) | 0x30;
    Digest[8] = (Digest[8] & 0x3f) | 0x80;
    memcpy(Output.data() + *UUID, Digest.data(), Digest.size());
  }
  if (Sign) {
    writeSignature({reinterpret_cast<uint8_t *>(Output.data()), Output.size()},
                   *SignatureOff, ID, text().FileOff, text().FileSize,
                   Header.filetype == MH_EXECUTE);
    llvm::append_range(Messages, Signing.Notes);
  }
  return Error::success();
}

Error Writer::write(raw_pwrite_stream &OS) {
  Notes.clear();
  std::vector<std::string> Messages;
  std::string Output;
  const uint64_t Padding = getUnwindDumpFilePadding();
  if (Error E = build(Output, Messages, Padding)) {
    if (!Padding || !E.isA<FileLayoutLimit>())
      return E;
    // Retry a representable compact layout if the extra page (including its
    // signature hashes) does not fit or would misalign a section. Nothing
    // is published until the complete, checked build succeeds.
    consumeError(std::move(E));
    Output.clear();
    Messages.clear();
    if (Error Compact = build(Output, Messages, 0))
      return Compact;
  }
  if (OS.tell())
    return error("output stream is not positioned at the beginning");
  OS.write(Output.data(), Output.size());
  Notes = std::move(Messages);
  return Error::success();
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
