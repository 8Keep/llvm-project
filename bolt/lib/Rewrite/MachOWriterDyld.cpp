//===- bolt/Rewrite/MachOWriterDyld.cpp - Mach-O writer dyld metadata -----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "MachOWriterDyld.h"
#include "MachODyldInternal.h"
#include "bolt/Rewrite/MachODyldInfo.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/BinaryFormat/MachO.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/MathExtras.h"
#include <algorithm>
#include <bitset>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <map>
#include <optional>

using namespace llvm;
using namespace llvm::MachO;
using namespace llvm::support::endian;

namespace llvm::bolt::macho_writer {
namespace {

// Call only after checking the size of the fixed header (not a trailing array).
template <typename T> T readHeader(const char *Data) {
  T H;
  std::memcpy(&H, Data, sizeof(H));
  if (!sys::IsLittleEndianHost)
    MachO::swapStruct(H);
  return H;
}

// A dylib ordinal counts dependencies, not all load commands or segments. Only
// walk the commands if metadata actually references a dependency.
Expected<uint32_t> countLibraries(StringRef File) {
  if (File.size() < sizeof(mach_header_64))
    return dyldError("missing Mach-O header for dylib ordinal");
  auto H = readHeader<mach_header_64>(File.data());
  if (H.magic != MH_MAGIC_64 || !fits(sizeof(H), H.sizeofcmds, File.size()))
    return dyldError("invalid Mach-O load commands for dylib ordinal");
  StringRef Cmds = File.substr(sizeof(H), H.sizeofcmds);
  uint32_t Count = 0;
  for (uint32_t I = 0; I < H.ncmds; ++I) {
    if (Cmds.size() < sizeof(load_command))
      return dyldError("truncated load command");
    auto LC = readHeader<load_command>(Cmds.data());
    if (LC.cmdsize < sizeof(LC) || LC.cmdsize > Cmds.size())
      return dyldError("invalid load command size");
    switch (LC.cmd) {
    case LC_LOAD_DYLIB:
    case LC_LOAD_WEAK_DYLIB:
    case LC_REEXPORT_DYLIB:
    case LC_LAZY_LOAD_DYLIB:
    case LC_LOAD_UPWARD_DYLIB:
      ++Count;
      break;
    }
    Cmds = Cmds.drop_front(LC.cmdsize);
  }
  if (!Cmds.empty())
    return dyldError("inconsistent load command count");
  return Count;
}

// The writer supplies original segment ordinals. Use a separate VA index for
// looking up targets: VM extents include zerofill; site extents never do.
class Image {
  SmallVector<const SegmentInfo *> Mapped;
  std::optional<uint32_t> LibraryCount;

public:
  StringRef File;
  ArrayRef<SegmentInfo> Segments;
  uint64_t Base;
  DyldReferences Refs;

  Image(StringRef File, ArrayRef<SegmentInfo> Segments, uint64_t Base)
      : File(File), Segments(Segments), Base(Base) {}

  Error init() {
    if (Segments.empty())
      return dyldError("missing __LINKEDIT");
    const SegmentInfo &LinkEdit = Segments.back();
    SmallVector<const SegmentInfo *> Backed;
    for (const SegmentInfo &S : Segments) {
      if (!fits(S.FileOff, S.FileSize, File.size()) || S.FileSize > S.VMSize ||
          !fits(S.VMAddr, S.VMSize, UINT64_MAX))
        return dyldError("invalid segment extent");
      if (&S == &LinkEdit)
        continue;
      if ((S.FileSize && !fits(S.FileOff, S.FileSize, LinkEdit.FileOff)) ||
          (S.VMSize && !fits(S.VMAddr, S.VMSize, LinkEdit.VMAddr)))
        return dyldError("__LINKEDIT is not the last segment");
      if (S.VMSize && S.VMAddr >= Base)
        Mapped.push_back(&S);
      if (S.FileSize)
        Backed.push_back(&S);
    }
    auto CheckDisjoint = [](auto &Index, auto Start, auto Size) {
      llvm::sort(Index,
                 [=](auto *A, auto *B) { return A->*Start < B->*Start; });
      for (size_t I = 1; I < Index.size(); ++I)
        if (Index[I - 1]->*Size > Index[I]->*Start - Index[I - 1]->*Start)
          return false;
      return true;
    };
    if (!CheckDisjoint(Mapped, &SegmentInfo::VMAddr, &SegmentInfo::VMSize) ||
        !CheckDisjoint(Backed, &SegmentInfo::FileOff, &SegmentInfo::FileSize))
      return dyldError("overlapping segment extents");
    return Error::success();
  }

  Error checkOrdinal(uint64_t Ordinal) {
    if (!Ordinal) // Self.
      return Error::success();
    if (!LibraryCount) {
      Expected<uint32_t> Count = countLibraries(File);
      if (!Count)
        return Count.takeError();
      LibraryCount = *Count;
    }
    if (Ordinal > *LibraryCount)
      return dyldError("dylib ordinal out of range: " + Twine(Ordinal));
    return Error::success();
  }

  Error target(uint64_t VA, const Twine &Origin, bool MayBeOutside = false) {
    const SegmentInfo &LinkEdit = Segments.back();
    if (VA >= LinkEdit.VMAddr && VA - LinkEdit.VMAddr <= LinkEdit.VMSize) {
      // Exports and rebases have no section ordinal. The start of __LINKEDIT
      // is accepted only as the end of the segment before it, where that
      // segment ends there: a label at the end of its last section.
      if (VA == LinkEdit.VMAddr && LinkEdit.VMSize && !Mapped.empty() &&
          VA - Mapped.back()->VMAddr == Mapped.back()->VMSize) {
        Refs.Targets.push_back(VA);
        return Error::success();
      }
      return dyldError(Origin + " targets __LINKEDIT at 0x" +
                       Twine::utohexstr(VA));
    }
    auto It = llvm::upper_bound(
        Mapped, VA, [](uint64_t A, auto *S) { return A < S->VMAddr; });
    if (It != Mapped.begin()) {
      const SegmentInfo &S = **std::prev(It);
      if (VA - S.VMAddr < S.VMSize) {
        Refs.Targets.push_back(VA);
        return Error::success();
      }
    }
    if (MayBeOutside)
      return Error::success();
    return dyldError(Origin +
                     " targets an address outside original segments: 0x" +
                     Twine::utohexstr(VA));
  }

  Error rebaseTarget(uint64_t Word, uint64_t Site, StringRef Kind) {
    const SegmentInfo &LinkEdit = Segments.back();
    if ((Word >> 56) && !isUInt<56>(LinkEdit.VMAddr + LinkEdit.VMSize))
      return dyldError(Kind + " at file offset 0x" + Twine::utohexstr(Site) +
                       " has a tagged target in a high-address image: 0x" +
                       Twine::utohexstr(Word));
    // Dyld adds the slide to the stored value, not to a resolved symbol. A
    // rebase does not have to point into the image. Preserve its high byte;
    // only strip it for checking the referent against ranges that we may move.
    return target(Word & maskTrailingOnes<uint64_t>(56),
                  Kind + " at file offset 0x" + Twine::utohexstr(Site),
                  /*MayBeOutside=*/true);
  }

  Error relativeTarget(uint64_t Offset, StringRef Origin) {
    if (!fits(Base, Offset, UINT64_MAX))
      return dyldError(Origin + " image-relative target overflows: 0x" +
                       Twine::utohexstr(Offset));
    return target(Base + Offset, Origin);
  }

  void publish(DyldReferences &Out) {
    Out.Sites.insert(Out.Sites.end(), Refs.Sites.begin(), Refs.Sites.end());
    Out.Targets.insert(Out.Targets.end(), Refs.Targets.begin(),
                       Refs.Targets.end());
  }
};

using FixupsHeader = dyld_chained_fixups_header;
using SegmentStarts = dyld_chained_starts_in_segment;
constexpr size_t PageStartsOffset = offsetof(SegmentStarts, page_start);

Error checkImports(Image &Img, StringRef Blob, const FixupsHeader &H) {
  uint32_t EntrySize;
  switch (H.imports_format) {
  case DYLD_CHAINED_IMPORT:
    EntrySize = sizeof(dyld_chained_import);
    break;
  case DYLD_CHAINED_IMPORT_ADDEND:
    EntrySize = sizeof(dyld_chained_import_addend);
    break;
  case DYLD_CHAINED_IMPORT_ADDEND64:
    return dyldError("chained imports with 64-bit addends are not supported");
  default:
    return dyldError("unsupported chained imports format " +
                     Twine(H.imports_format));
  }
  if (H.imports_count > (1u << 24) || H.imports_offset % 4 ||
      !fits(H.imports_offset, uint64_t(H.imports_count) * EntrySize,
            H.symbols_offset) ||
      H.symbols_offset > Blob.size())
    return dyldError("invalid chained imports or symbols extent");
  StringRef Names = Blob.drop_front(H.symbols_offset);
  // Symbols can share strings or suffixes. One reverse scan suffices to
  // establish termination for every name, even if all offsets are identical.
  size_t LastNul = Names.rfind('\0');
  for (uint32_t I = 0; I < H.imports_count; ++I) {
    const char *P = Blob.data() + H.imports_offset + uint64_t(I) * EntrySize;
    uint32_t Word = read32le(P);
    uint32_t Name = Word >> 9;
    if (LastNul == StringRef::npos || Name >= LastNul || !Names[Name])
      return dyldError("invalid chained import name");
    constexpr uint32_t Mask = 0xff;
    uint32_t Ordinal = Word & Mask;
    // The top fifteen encodings are signed special ordinals, not dylib indexes.
    if (Ordinal > Mask - 15) {
      if (Ordinal < Mask - 2)
        return dyldError("unsupported chained import special ordinal");
    } else if (Error E = Img.checkOrdinal(Ordinal))
      return E;
  }
  return Error::success();
}

Error collectChain(Image &Img, const SegmentInfo &S, const SegmentStarts &H,
                   uint32_t Page, uint32_t Start, uint32_t NumImports) {
  constexpr unsigned Stride = 4; // Both PTR_64 and PTR_64_OFFSET.
  if (Start % Stride)
    return dyldError("misaligned chained page start");
  for (uint32_t Off = Start;;) {
    uint64_t SegOff = uint64_t(Page) * H.page_size + Off;
    if (!fits(Off, PointerSize, H.page_size) ||
        !fits(SegOff, PointerSize, S.FileSize))
      return dyldError("chained fixup outside page or file-backed segment");
    uint64_t Site = S.FileOff + SegOff;
    uint64_t Word = read64le(Img.File.data() + Site);
    Img.Refs.Sites.push_back(Site);
    if (Word >> 63) {
      if (((Word >> 32) & maskTrailingOnes<uint64_t>(19)) ||
          (Word & 0xffffff) >= NumImports)
        return dyldError("invalid chained bind word or import index");
    } else {
      if ((Word >> 44) & 0x7f)
        return dyldError("reserved bits in chained rebase");
      // high8 is the top byte of the dyld pointer, not part of the low
      // address. Preserve the tag in the original word, protect its referent.
      uint64_t Address = Word & maskTrailingOnes<uint64_t>(36);
      uint64_t Tag = ((Word >> 36) & 0xff) << 56;
      if (H.pointer_format == DYLD_CHAINED_PTR_64_OFFSET) {
        if (!fits(Img.Base, Address, UINT64_MAX))
          return dyldError("chained rebase offset overflow");
        Address += Img.Base;
      }
      if (Error E = Img.rebaseTarget(Address | Tag, Site, "chained rebase"))
        return E;
    }
    uint32_t Next = (Word >> 51) & 0xfff;
    if (!Next)
      return Error::success();
    if (Next * Stride < PointerSize)
      return dyldError("overlapping chained pointer words");
    Off += Next * Stride;
  }
}

Error collectSegmentChains(Image &Img, const SegmentInfo &S, StringRef Record,
                           uint64_t RecordVMOffset, uint32_t NumImports,
                           uint16_t &ImageFormat) {
  // The fixed prefix excludes the variable-length page_start member.
  SegmentStarts H{};
  std::memcpy(&H, Record.data(), PageStartsOffset);
  if (!sys::IsLittleEndianHost)
    MachO::swapStruct(H);
  if (H.pointer_format != DYLD_CHAINED_PTR_64 &&
      H.pointer_format != DYLD_CHAINED_PTR_64_OFFSET)
    return dyldError("unsupported chained pointer format " +
                     Twine(H.pointer_format));
  if (ImageFormat && ImageFormat != H.pointer_format)
    return dyldError("inconsistent chained pointer formats");
  ImageFormat = H.pointer_format;
  if (H.page_size != 0x1000 && H.page_size != 0x4000)
    return dyldError("unsupported chained page size");
  if (H.segment_offset != RecordVMOffset || H.max_valid_pointer != 0 ||
      H.page_count > divideCeil(S.VMSize, H.page_size) ||
      !fits(PageStartsOffset, uint64_t(H.page_count) * 2, Record.size()))
    return dyldError("invalid chained starts-in-segment header");
  for (uint32_t Page = 0; Page < H.page_count; ++Page) {
    uint16_t Start = read16le(Record.data() + PageStartsOffset + 2 * Page);
    if (Start == DYLD_CHAINED_PTR_START_NONE)
      continue;
    // A 12-bit next field at stride 4 spans even a whole 16 KiB page.
    // Neither supported format needs the 32-bit multi-start overflow list.
    if (Start & DYLD_CHAINED_PTR_START_MULTI)
      return dyldError("unsupported multi-start chained page");
    if (Error E = collectChain(Img, S, H, Page, Start, NumImports))
      return E;
  }
  return Error::success();
}

} // namespace

Expected<std::string> rewriteChainedFixups(StringRef Blob, StringRef File,
                                           ArrayRef<SegmentInfo> Segments,
                                           uint64_t ImageBase,
                                           uint32_t AddedSegments,
                                           DyldReferences &Refs) {
  if (Blob.size() < sizeof(FixupsHeader) || Blob.size() > UINT32_MAX)
    return dyldError("invalid chained fixups size");
  auto H = readHeader<FixupsHeader>(Blob.data());
  if (H.fixups_version != 0 ||
      H.symbols_format != DYLD_CHAINED_SYMBOL_UNCOMPRESSED)
    return dyldError(
        "unsupported chained fixups version or compressed symbols");
  uint64_t Starts = H.starts_offset;
  if (Starts < sizeof(H) || Starts % 4 || !fits(Starts, 4, H.imports_offset) ||
      H.imports_offset > Blob.size())
    return dyldError("invalid chained starts offset");
  uint32_t Count = read32le(Blob.data() + Starts);
  uint64_t Slots =
      Starts + offsetof(dyld_chained_starts_in_image, seg_info_offset);
  uint64_t SlotBytes = uint64_t(Count) * 4;
  if (!Count || Count != Segments.size() ||
      !fits(Slots, SlotBytes, H.imports_offset))
    return dyldError("invalid chained segment count or offset table");

  Image Img(File, Segments, ImageBase);
  if (Error E = Img.init())
    return E;
  if (Error E = checkImports(Img, Blob, H))
    return E;
  // Accept the linker layout: nonoverlapping records in segment order, then
  // imports, then strings. No record can alias the offset table or be replayed.
  const uint64_t TableEnd = Slots + SlotBytes;
  uint64_t RecordsEnd = TableEnd;
  uint64_t FirstPayload = H.imports_offset;
  uint16_t Format = 0;
  for (uint32_t I = 0; I < Count; ++I) {
    uint32_t Relative = read32le(Blob.data() + Slots + uint64_t(I) * 4);
    if (!Relative)
      continue;
    if (I == Count - 1)
      return dyldError("chained starts in __LINKEDIT");
    uint64_t Begin = Starts + Relative;
    if (Begin < RecordsEnd || Begin % 8 ||
        !fits(Begin, PageStartsOffset, H.imports_offset))
      return dyldError("invalid chained segment record offset");
    FirstPayload = std::min(FirstPayload, Begin);
    uint32_t Size = read32le(Blob.data() + Begin);
    if (Size < PageStartsOffset || Size % 2 ||
        !fits(Begin, Size, H.imports_offset))
      return dyldError("invalid chained segment record size");
    const SegmentInfo &S = Segments[I];
    if (S.VMAddr < ImageBase)
      return dyldError("chained starts below image base");
    if (Error E =
            collectSegmentChains(Img, S, Blob.substr(Begin, Size),
                                 S.VMAddr - ImageBase, H.imports_count, Format))
      return E;
    RecordsEnd = Begin + Size;
  }

  // A legal set of added LC_SEGMENT_64 commands itself has a 32-bit sizeofcmds.
  uint64_t ExtraSlots = uint64_t(AddedSegments) * sizeof(uint32_t);
  uint64_t Padding = FirstPayload - TableEnd;
  if (Blob.slice(TableEnd, FirstPayload).find_first_not_of('\0') !=
      StringRef::npos)
    return dyldError("unrecognized data after chained segment offset table");
  uint64_t Growth = alignTo<8>(ExtraSlots - std::min(ExtraSlots, Padding));
  if (uint64_t(AddedSegments) * sizeof(segment_command_64) > UINT32_MAX ||
      !fits(Blob.size(), Growth, UINT32_MAX))
    return dyldError(
        "chained fixups growth exceeds 32-bit load command limits");
  std::string Out = Blob.str();
  if (AddedSegments) {
    // The final __LINKEDIT slot is already zero. Extend that run of zero
    // offsets into the existing padding before moving any record or import.
    Out.insert(FirstPayload, Growth, '\0');
    write32le(&Out[Starts], Count + AddedSegments);
    write32le(&Out[offsetof(FixupsHeader, imports_offset)],
              H.imports_offset + Growth);
    write32le(&Out[offsetof(FixupsHeader, symbols_offset)],
              H.symbols_offset + Growth);
    for (uint32_t I = 0; I + 1 < Count; ++I) {
      char *P = &Out[Slots + uint64_t(I) * 4];
      if (uint32_t Offset = read32le(P))
        write32le(P, Offset + Growth);
    }
  }
  Img.publish(Refs);
  return Out;
}

namespace {

Error collectTerminal(Image &Img, StringRef Term) {
  constexpr uint64_t KnownFlags =
      EXPORT_SYMBOL_FLAGS_KIND_MASK | EXPORT_SYMBOL_FLAGS_WEAK_DEFINITION |
      EXPORT_SYMBOL_FLAGS_REEXPORT | EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER;
  uint64_t Flags, Value;
  if (!readLEB(Term, Flags) || (Flags & ~KnownFlags) || !readLEB(Term, Value))
    return dyldError("invalid export flags or terminal value");
  uint64_t Kind = Flags & EXPORT_SYMBOL_FLAGS_KIND_MASK;
  bool Reexport = Flags & EXPORT_SYMBOL_FLAGS_REEXPORT;
  bool Resolver = Flags & EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER;
  if (Kind > EXPORT_SYMBOL_FLAGS_KIND_ABSOLUTE ||
      ((Reexport || Resolver) && Kind != EXPORT_SYMBOL_FLAGS_KIND_REGULAR) ||
      (Reexport && Resolver))
    return dyldError("unsupported export terminal kind");
  if (Reexport) {
    StringRef Alias;
    if (!readCString(Term,
                     Alias)) // An empty import name denotes the same name.
      return dyldError("unterminated re-export name");
    if (Error E = Img.checkOrdinal(Value))
      return E;
  } else {
    if (Error E =
            Kind == EXPORT_SYMBOL_FLAGS_KIND_ABSOLUTE
                ? Img.target(Value, "absolute export", /*MayBeOutside=*/true)
                : Img.relativeTarget(Value, "export"))
      return E;
    if (Resolver) {
      if (!readLEB(Term, Value))
        return dyldError("missing export resolver");
      if (Error E = Img.relativeTarget(Value, "export resolver"))
        return E;
    }
  }
  if (!Term.empty())
    return dyldError("unrecognized data in export terminal");
  return Error::success();
}

Expected<uint32_t> collectExports(Image &Img, StringRef Blob) {
  if (Blob.empty())
    return 0;
  // Apple's ld emits backward edges as well as forward ones. Discover each
  // node once and parse it in the gap between its nearest known neighbors.
  // A pending node has no extent yet; its start alone already bounds reads.
  // Never expand paths or follow a shared subtree more than once.
  SmallVector<size_t> Work{0};
  std::map<size_t, size_t> Nodes{{0, 0}};
  std::bitset<256> PrefixInitials;
  while (!Work.empty()) {
    size_t Start = Work.pop_back_val();
    auto Node = Nodes.find(Start);
    if (Node != Nodes.begin() && std::prev(Node)->second > Start)
      return dyldError("export edge into another node");
    auto Next = std::next(Node);
    size_t Limit = Next == Nodes.end() ? Blob.size() : Next->first;
    StringRef In = Blob.slice(Start, Limit);
    uint64_t Size;
    if (!readLEB(In, Size) || Size >= In.size()) // Also need the child count.
      return dyldError("truncated or overlapping export node");
    if (Size) {
      if (!Start)
        return dyldError("export with an empty name");
      if (Error E = collectTerminal(Img, In.take_front(Size)))
        return E;
    }
    In = In.drop_front(Size);
    uint8_t Children = In.front();
    In = In.drop_front();
    if (PrefixInitials.any() && !Size)
      return dyldError("empty export edge does not name a terminal");
    std::bitset<256> Initials = PrefixInitials;
    PrefixInitials.reset();
    std::optional<size_t> EmptyChild;
    for (unsigned I = 0; I < Children; ++I) {
      StringRef Edge;
      uint64_t Child;
      if (!readCString(In, Edge) || !readLEB(In, Child) || Child >= Blob.size())
        return dyldError("invalid export edge or child offset");
      if (Edge.empty() && (!Start || Size))
        return dyldError(Start ? "duplicate export name"
                               : "export with an empty name");
      uint8_t Initial = Edge.empty() ? 0 : Edge.front();
      if (Initials.test(Initial) || !Nodes.try_emplace(Child, Child).second)
        return dyldError("duplicate export edge, cycle, or shared child");
      Initials.set(Initial);
      if (Edge.empty())
        EmptyChild = Child;
      else
        Work.push_back(Child);
    }
    // Apple's classic linker (ld64) can put a prefix symbol's terminal on an
    // empty edge. Its children and the parent's other children extend the same
    // name. Visit it next so they share one set of initial bytes, including NUL
    // for the empty label. No export names need to be materialized.
    if (EmptyChild) {
      PrefixInitials = Initials;
      Work.push_back(*EmptyChild);
    }
    Node->second = Limit - In.size();
    // One of this node's own edges may have introduced a nearer neighbor.
    Next = std::next(Node);
    if (Next != Nodes.end() && Next->first < Node->second)
      return dyldError("export edge overlaps node encoding");
  }
  // Apple's ld can leave zero padding inside the trie, not just at the end.
  size_t End = 0;
  for (auto [Start, NodeEnd] : Nodes) {
    if (Blob.slice(End, Start).find_first_not_of('\0') != StringRef::npos)
      return dyldError("unreferenced nonzero bytes in export trie");
    End = NodeEnd;
  }
  // strip can shorten the trie without clearing or shrinking its allocation.
  // Every reachable edge was followed within the original bounds, so nothing
  // after the last node is needed in the output.
  return static_cast<uint32_t>(End);
}

Error collectInfoStream(Image &Img, uint32_t Kind, StringRef Blob) {
  MachODyldInfo::FixupStream Stream;
  switch (Kind) {
  case offsetof(dyld_info_command, rebase_off):
    Stream = MachODyldInfo::FixupStream::Rebase;
    break;
  case offsetof(dyld_info_command, bind_off):
    Stream = MachODyldInfo::FixupStream::Bind;
    break;
  case offsetof(dyld_info_command, weak_bind_off):
    Stream = MachODyldInfo::FixupStream::WeakBind;
    break;
  case offsetof(dyld_info_command, lazy_bind_off):
    Stream = MachODyldInfo::FixupStream::LazyBind;
    break;
  default:
    return dyldError("unknown dyld info kind " + Twine(Kind));
  }
  // A segment before the image base has no pointers for dyld.
  SmallVector<uint64_t> FileSizes;
  for (const SegmentInfo &S : Img.Segments)
    FileSizes.push_back(S.VMAddr < Img.Base ? 0 : S.FileSize);
  const bool Rebase = Stream == MachODyldInfo::FixupStream::Rebase;
  return MachODyldInfo::forEachFixup(
      Stream, arrayRefFromStringRef(Blob), FileSizes,
      [&](const MachODyldInfo::Fixup &Fixup) -> Error {
        // An ordinal above zero is one of the libraries that the image loads.
        if (Fixup.Ordinal > 0)
          if (Error E = Img.checkOrdinal(Fixup.Ordinal))
            return E;
        // Bound the total work even when the bytecode revisits previous sites.
        if (!fits(Img.Refs.Sites.size(), 1, Img.File.size() / PointerSize))
          return dyldError("fixup repetition exceeds file-backed site budget");
        uint64_t Site = Img.Segments[Fixup.Segment].FileOff + Fixup.Offset;
        Img.Refs.Sites.push_back(Site);
        if (Rebase)
          return Img.rebaseTarget(read64le(Img.File.data() + Site), Site,
                                  "rebase");
        return Error::success();
      });
}

} // namespace

Expected<uint32_t> collectExportTrie(StringRef Blob, StringRef File,
                                     ArrayRef<SegmentInfo> Segments,
                                     uint64_t ImageBase, DyldReferences &Refs) {
  if (Blob.size() > UINT32_MAX)
    return dyldError("export trie size exceeds load command limit");
  Image Img(File, Segments, ImageBase);
  if (Error E = Img.init())
    return E;
  auto Used = collectExports(Img, Blob);
  if (Used)
    Img.publish(Refs);
  return Used;
}

Error collectDyldInfo(uint32_t Kind, StringRef Blob, StringRef File,
                      ArrayRef<SegmentInfo> Segments, uint64_t ImageBase,
                      DyldReferences &Refs) {
  if (Kind == offsetof(dyld_info_command, export_off))
    return collectExportTrie(Blob, File, Segments, ImageBase, Refs).takeError();
  if (Blob.size() > UINT32_MAX)
    return dyldError("dyld info size exceeds load command limit");
  Image Img(File, Segments, ImageBase);
  if (Error E = Img.init())
    return E;
  if (Error E = collectInfoStream(Img, Kind, Blob))
    return E;
  Img.publish(Refs);
  return Error::success();
}

} // namespace llvm::bolt::macho_writer
