//===- bolt/Rewrite/MachOUnwindInfo.cpp - Compact unwind tables -----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "bolt/Rewrite/MachOUnwindInfo.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/Errc.h"
#include "llvm/Support/raw_ostream.h"
#include <algorithm>
#include <deque>

using namespace llvm;
using namespace llvm::support::endian;

namespace llvm {
namespace bolt {

namespace {

// Layout of __unwind_info, see <mach-o/compact_unwind_encoding.h>.
enum : uint32_t {
  UnwindSectionVersion = 1,
  SecondLevelRegular = 2,
  SecondLevelCompressed = 3,

  UnwindIsNotFunctionStart = 0x80000000,
  UnwindHasLSDA = 0x40000000,
  UnwindPersonalityMask = 0x30000000,
  UnwindPersonalityShift = 28,

  UnwindARM64ModeMask = 0x0F000000,
  UnwindARM64ModeDwarf = 0x03000000,
  UnwindX86_64ModeMask = 0x0F000000,
  UnwindX86_64ModeDwarf = 0x04000000,
};

constexpr size_t HeaderSize = 28;
constexpr size_t IndexEntrySize = 12;
constexpr size_t LSDAEntrySize = 8;
constexpr size_t SecondLevelPageSize = 4096;
constexpr size_t RegularPageHeaderSize = 8;
constexpr size_t RegularEntrySize = 8;
constexpr size_t CompressedPageHeaderSize = 12;
constexpr size_t CompressedEntrySize = 4;
constexpr size_t MaxCommonEncodings = 127;
constexpr size_t MaxEncodingIndex = 256;
constexpr size_t MaxPersonalities = 3;
constexpr uint64_t MaxCompressedDelta = 1ULL << 24;
constexpr size_t MaxRegularEntries =
    (SecondLevelPageSize - RegularPageHeaderSize) / RegularEntrySize;

} // anonymous namespace

static Error unwindError(const Twine &Message) {
  return createStringError(errc::invalid_argument,
                           "malformed __unwind_info: " + Message);
}

namespace {

/// Reader of little-endian values. The caller checks the bounds with valid()
/// before it reads.
class Reader {
  StringRef Data;

public:
  explicit Reader(StringRef Data) : Data(Data) {}

  bool valid(uint64_t Offset, uint64_t Size) const {
    return Offset <= Data.size() && Size <= Data.size() - Offset;
  }
  uint32_t u32(uint64_t Offset) const { return read32le(Data.data() + Offset); }
  uint16_t u16(uint64_t Offset) const { return read16le(Data.data() + Offset); }
};

} // anonymous namespace

static void append32(std::string &Out, uint32_t Value) {
  char Buf[4];
  write32le(Buf, Value);
  Out.append(Buf, 4);
}

static void append16(std::string &Out, uint16_t Value) {
  char Buf[2];
  write16le(Buf, Value);
  Out.append(Buf, 2);
}

bool MachOUnwindInfo::isDwarfEncoding(uint32_t Encoding, bool IsAArch64) {
  if (IsAArch64)
    return (Encoding & UnwindARM64ModeMask) == UnwindARM64ModeDwarf;
  return (Encoding & UnwindX86_64ModeMask) == UnwindX86_64ModeDwarf;
}

Error MachOUnwindInfo::parse(StringRef Contents, uint64_t ImageBase) {
  Entries.clear();
  EndAddress = 0;

  const Reader R(Contents);
  if (!R.valid(0, HeaderSize))
    return unwindError("section is too small");
  if (R.u32(0) != UnwindSectionVersion)
    return unwindError("unsupported version " + Twine(R.u32(0)));

  const uint32_t CommonOffset = R.u32(4);
  const uint32_t CommonCount = R.u32(8);
  const uint32_t PersonalityOffset = R.u32(12);
  const uint32_t PersonalityCount = R.u32(16);
  const uint32_t IndexOffset = R.u32(20);
  const uint32_t IndexCount = R.u32(24);

  if (!R.valid(CommonOffset, uint64_t(CommonCount) * 4) ||
      !R.valid(PersonalityOffset, uint64_t(PersonalityCount) * 4) ||
      !R.valid(IndexOffset, uint64_t(IndexCount) * IndexEntrySize))
    return unwindError("table is out of bounds");
  // The unwinder reads the first entry of the index without checking the number
  // of entries.
  if (IndexCount == 0)
    return unwindError("no index");

  auto personalityAt = [&](uint32_t Encoding) -> Expected<uint64_t> {
    const uint32_t Index =
        (Encoding & UnwindPersonalityMask) >> UnwindPersonalityShift;
    if (Index == 0)
      return 0;
    if (Index > PersonalityCount)
      return unwindError("invalid personality index");
    // The unwinder reads the offset as a signed number.
    return ImageBase + int32_t(R.u32(PersonalityOffset + (Index - 1) * 4));
  };

  // The unwinder looks up an address in the index, then in the page of the
  // index entry, then, for the exception table, in the range of the page.
  // What it finds is what the entries say if the index and the pages are in
  // address order, a page starts where its index entry says,
  // and the exception tables of its functions are in its range.
  for (uint32_t I = 0; I + 1 < IndexCount; ++I) {
    const uint64_t IndexEntry = IndexOffset + I * IndexEntrySize;
    const uint32_t FirstFunctionOffset = R.u32(IndexEntry);
    const uint32_t NextFunctionOffset = R.u32(IndexEntry + IndexEntrySize);
    const uint32_t PageOffset = R.u32(IndexEntry + 4);
    const uint32_t LSDABegin = R.u32(IndexEntry + 8);
    const uint32_t LSDAEnd = R.u32(IndexEntry + IndexEntrySize + 8);

    if (NextFunctionOffset < FirstFunctionOffset)
      return unwindError("index is not sorted by address");
    // The unwinder finds no address in a page that ends where it starts.
    // ld64.lld writes one for an image whose code starts with a symbol that
    // has no size.
    if (NextFunctionOffset == FirstFunctionOffset)
      continue;
    if (LSDAEnd < LSDABegin || !R.valid(LSDABegin, LSDAEnd - LSDABegin) ||
        (LSDAEnd - LSDABegin) % LSDAEntrySize)
      return unwindError("LSDA index is out of bounds");
    DenseMap<uint64_t, uint64_t> LSDAs;
    for (uint32_t Offset = LSDABegin; Offset < LSDAEnd;
         Offset += LSDAEntrySize) {
      if (Offset != LSDABegin && R.u32(Offset) <= R.u32(Offset - LSDAEntrySize))
        return unwindError("LSDA index is not strictly increasing by address");
      LSDAs[ImageBase + R.u32(Offset)] = ImageBase + R.u32(Offset + 4);
    }

    // For an address in a range without a page, the unwinder looks for unwind
    // information of another kind. The table that BOLT writes cannot express
    // this.
    if (PageOffset == 0)
      return unwindError("index entry without a page");
    if (!R.valid(PageOffset, RegularPageHeaderSize))
      return unwindError("second-level page is out of bounds");

    const size_t FirstEntry = Entries.size();
    bool IsPageComplete = false;
    auto addEntry = [&](uint32_t FunctionOffset, uint32_t Encoding) -> Error {
      if (Encoding & UnwindIsNotFunctionStart)
        return unwindError("entries for a part of a function are not "
                           "supported");
      if (IsPageComplete) {
        if (FunctionOffset < NextFunctionOffset)
          return unwindError("page is not sorted by address");
        return Error::success();
      }
      if (Entries.size() == FirstEntry
              ? FunctionOffset != FirstFunctionOffset
              : ImageBase + FunctionOffset < Entries.back().Address)
        return unwindError("page does not start at the address of its index "
                           "entry or is not sorted by address");
      // Of the entries for one address, which linkers write for a symbol
      // that has no size, the unwinder finds the last one.
      if (Entries.size() != FirstEntry &&
          ImageBase + FunctionOffset == Entries.back().Address)
        Entries.pop_back();
      // The unwinder does not get to an entry that is not before the
      // next page, whatever its encoding. A linker writes one without an
      // encoding for the end of the code that the table describes, and
      // ld64.lld can end the table at the start of the last function.
      if (FunctionOffset >= NextFunctionOffset) {
        IsPageComplete = true;
        return Error::success();
      }
      Expected<uint64_t> Personality = personalityAt(Encoding);
      if (!Personality)
        return Personality.takeError();
      CompactUnwindEntry Entry;
      Entry.Address = ImageBase + FunctionOffset;
      Entry.Encoding = Encoding & ~(UnwindHasLSDA | UnwindPersonalityMask);
      Entry.Personality = *Personality;
      if (Encoding & UnwindHasLSDA) {
        auto It = LSDAs.find(Entry.Address);
        if (It == LSDAs.end())
          return unwindError("no LSDA for a function that needs one");
        Entry.LSDA = It->second;
      }
      Entries.push_back(Entry);
      return Error::success();
    };

    const uint32_t Kind = R.u32(PageOffset);
    if (Kind == SecondLevelRegular) {
      const uint64_t EntriesOffset =
          uint64_t(PageOffset) + R.u16(PageOffset + 4);
      const uint32_t Count = R.u16(PageOffset + 6);
      if (!R.valid(EntriesOffset, uint64_t(Count) * RegularEntrySize))
        return unwindError("regular page is out of bounds");
      for (uint32_t J = 0; J < Count; ++J)
        if (Error E = addEntry(R.u32(EntriesOffset + J * RegularEntrySize),
                               R.u32(EntriesOffset + J * RegularEntrySize + 4)))
          return E;
    } else if (Kind == SecondLevelCompressed) {
      if (!R.valid(PageOffset, CompressedPageHeaderSize))
        return unwindError("compressed page is out of bounds");
      const uint64_t EntriesOffset =
          uint64_t(PageOffset) + R.u16(PageOffset + 4);
      const uint32_t Count = R.u16(PageOffset + 6);
      const uint64_t LocalOffset = uint64_t(PageOffset) + R.u16(PageOffset + 8);
      const uint32_t LocalCount = R.u16(PageOffset + 10);
      if (!R.valid(EntriesOffset, uint64_t(Count) * CompressedEntrySize) ||
          !R.valid(LocalOffset, uint64_t(LocalCount) * 4))
        return unwindError("compressed page is out of bounds");
      for (uint32_t J = 0; J < Count; ++J) {
        const uint32_t Value = R.u32(EntriesOffset + J * CompressedEntrySize);
        const uint32_t EncodingIndex = Value >> 24;
        uint32_t Encoding;
        if (EncodingIndex < CommonCount)
          Encoding = R.u32(CommonOffset + EncodingIndex * 4);
        else if (EncodingIndex - CommonCount < LocalCount)
          Encoding = R.u32(LocalOffset + (EncodingIndex - CommonCount) * 4);
        else
          return unwindError("invalid encoding index");
        if (Error E =
                addEntry(FirstFunctionOffset + (Value & 0xFFFFFF), Encoding))
          return E;
      }
    } else {
      return unwindError("unknown second-level page kind " + Twine(Kind));
    }
    // The unwinder looks for the exception table of a function only if the
    // entry of the function says that it has one. The linkers also list the
    // exception tables of functions with DWARF unwind information.
    if (Entries.size() == FirstEntry)
      return unwindError("page without entries");
  }

  // The last entry of the index gives the end of the code that the table
  // describes. The unwinder treats it as the entry of a page if it has a page.
  const uint64_t LastIndexEntry =
      IndexOffset + (IndexCount - 1) * IndexEntrySize;
  if (R.u32(LastIndexEntry + 4) != 0)
    return unwindError("index does not end with an entry without a page");
  EndAddress = ImageBase + R.u32(LastIndexEntry);
  return Error::success();
}

const CompactUnwindEntry *MachOUnwindInfo::getEntryFor(uint64_t Address) const {
  if (Address >= EndAddress)
    return nullptr;
  auto It = llvm::upper_bound(
      Entries, Address, [](uint64_t Address, const CompactUnwindEntry &Entry) {
        return Address < Entry.Address;
      });
  if (It == Entries.begin())
    return nullptr;
  return &*std::prev(It);
}

uint64_t MachOUnwindInfo::getMaxSize(uint64_t NumEntries,
                                     uint64_t NumExceptionTables) {
  // A page that is not the last one has as many entries as a regular page
  // has room for, or more. An entry takes the room of an entry of a
  // regular page at most: in a compressed page, an entry and an encoding
  // of its own.
  const uint64_t NumPages = NumEntries / MaxRegularEntries + 1;
  return HeaderSize + (MaxCommonEncodings + MaxPersonalities) * 4 +
         (NumPages + 1) * IndexEntrySize + NumPages * CompressedPageHeaderSize +
         NumEntries * RegularEntrySize + NumExceptionTables * LSDAEntrySize;
}

Expected<std::string>
MachOUnwindInfo::build(ArrayRef<CompactUnwindEntry> Entries,
                       uint64_t EndAddress, uint64_t ImageBase,
                       PageChoice PageKinds) {
  auto imageOffset = [&](uint64_t Address) -> Expected<uint32_t> {
    if (Address < ImageBase || Address - ImageBase > UINT32_MAX)
      return createStringError(errc::invalid_argument,
                               "address 0x" + Twine::utohexstr(Address) +
                                   " cannot be described by __unwind_info");
    return static_cast<uint32_t>(Address - ImageBase);
  };

  for (size_t I = 0; I < Entries.size(); ++I) {
    if (Entries[I].Encoding & UnwindIsNotFunctionStart)
      return createStringError(errc::invalid_argument,
                               "entries for a part of a function are not "
                               "supported in __unwind_info");
    if (I && Entries[I].Address <= Entries[I - 1].Address)
      return createStringError(
          errc::invalid_argument,
          "entries of __unwind_info are not strictly increasing by address");
  }
  if (!Entries.empty() && EndAddress <= Entries.back().Address)
    return createStringError(errc::invalid_argument,
                             "__unwind_info ends before its last entry");

  // Personality routines referenced by the entries.
  SmallVector<uint64_t, MaxPersonalities> Personalities;
  for (const CompactUnwindEntry &Entry : Entries) {
    if (!Entry.Personality ||
        llvm::is_contained(Personalities, Entry.Personality))
      continue;
    if (Personalities.size() == MaxPersonalities)
      return createStringError(
          errc::invalid_argument,
          "more than 3 personality routines in __unwind_info");
    Personalities.push_back(Entry.Personality);
  }

  // The encoding stored for an entry includes the personality index and the
  // LSDA flag.
  std::vector<uint32_t> Offsets;
  std::vector<uint32_t> Encodings;
  std::vector<std::pair<uint32_t, uint32_t>> LSDAs;
  Offsets.reserve(Entries.size());
  Encodings.reserve(Entries.size());
  for (const CompactUnwindEntry &Entry : Entries) {
    Expected<uint32_t> Offset = imageOffset(Entry.Address);
    if (!Offset)
      return Offset.takeError();
    uint32_t Encoding =
        Entry.Encoding & ~(UnwindHasLSDA | UnwindPersonalityMask);
    if (Entry.Personality) {
      const uint32_t Index =
          llvm::find(Personalities, Entry.Personality) - Personalities.begin();
      Encoding |= (Index + 1) << UnwindPersonalityShift;
    }
    if (Entry.LSDA) {
      Expected<uint32_t> LSDAOffset = imageOffset(Entry.LSDA);
      if (!LSDAOffset)
        return LSDAOffset.takeError();
      Encoding |= UnwindHasLSDA;
      LSDAs.emplace_back(*Offset, *LSDAOffset);
    }
    Offsets.push_back(*Offset);
    Encodings.push_back(Encoding);
  }
  Expected<uint32_t> EndOffset = imageOffset(EndAddress);
  if (!EndOffset)
    return EndOffset.takeError();

  // The most frequent encodings go into the table shared by all pages.
  std::vector<uint32_t> Common;
  DenseMap<uint32_t, uint32_t> CommonIndex;
  {
    DenseMap<uint32_t, uint32_t> Frequency;
    for (uint32_t Encoding : Encodings)
      ++Frequency[Encoding];
    std::vector<std::pair<uint32_t, uint32_t>> Sorted(Frequency.begin(),
                                                      Frequency.end());
    llvm::sort(Sorted, [](const auto &LHS, const auto &RHS) {
      return std::tie(RHS.second, LHS.first) < std::tie(LHS.second, RHS.first);
    });
    for (const auto &[Encoding, Count] : Sorted) {
      if (Common.size() == MaxCommonEncodings || Count < 2)
        break;
      CommonIndex[Encoding] = Common.size();
      Common.push_back(Encoding);
    }
  }

  // Split the entries into second-level pages.
  struct Page {
    size_t First;
    size_t Count;
    bool IsCompressed;
    std::vector<uint32_t> Local;
  };
  const size_t NumEntries = Offsets.size();
  auto needsLocal = [&](uint32_t Encoding) {
    return !CommonIndex.count(Encoding);
  };
  // Return true if a compressed page that starts with the entry \p First
  // and has \p Count entries with \p NumLocal encodings of its own has room
  // for the entry \p Next too, which needs \p NumNewLocal more of them.
  auto fitsCompressed = [&](size_t First, size_t Next, size_t Count,
                            size_t NumLocal, size_t NumNewLocal) {
    return uint64_t(Offsets[Next]) - Offsets[First] < MaxCompressedDelta &&
           Common.size() + NumLocal + NumNewLocal <= MaxEncodingIndex &&
           CompressedPageHeaderSize + (Count + 1) * CompressedEntrySize +
                   (NumLocal + NumNewLocal) * 4 <=
               SecondLevelPageSize;
  };

  // For the table that is built for its size: the number of entries of the
  // regular page and of the compressed page that start with each entry. The
  // page that the smallest table has is the regular one if that has entries.
  std::vector<uint16_t> RegularCounts, CompressedCounts;
  if (PageKinds != PageChoice::MostEntries) {
    // The largest compressed page that starts with each entry.
    CompressedCounts.resize(NumEntries);
    std::vector<uint32_t> CompressedSizes(NumEntries);
    DenseMap<uint32_t, uint32_t> NumUses;
    size_t NumLocal = 0;
    for (size_t I = 0, J = 0; I < NumEntries; ++I) {
      for (; J < NumEntries; ++J) {
        const bool IsNewLocal =
            needsLocal(Encodings[J]) && !NumUses.lookup(Encodings[J]);
        if (!fitsCompressed(I, J, J - I, NumLocal, IsNewLocal))
          break;
        if (needsLocal(Encodings[J]) && !NumUses[Encodings[J]]++)
          ++NumLocal;
      }
      CompressedCounts[I] = J - I;
      CompressedSizes[I] = CompressedPageHeaderSize +
                           (J - I) * CompressedEntrySize + NumLocal * 4;
      if (needsLocal(Encodings[I]) && !--NumUses[Encodings[I]])
        --NumLocal;
    }

    // For the smallest table: the encodings that a compressed page holds
    // itself, numbered, and for each of them the last page that was found
    // to have it.
    constexpr uint32_t NotLocal = UINT32_MAX;
    std::vector<uint32_t> LocalIds;
    std::vector<size_t> LastPages;
    if (PageKinds == PageChoice::FewestBytes) {
      DenseMap<uint32_t, uint32_t> Ids;
      LocalIds.assign(NumEntries, NotLocal);
      for (size_t I = 0; I < NumEntries; ++I)
        if (needsLocal(Encodings[I]))
          LocalIds[I] = Ids.try_emplace(Encodings[I], Ids.size()).first->second;
      LastPages.assign(Ids.size(), SIZE_MAX);
    }

    // The size of the pages for the entries from each one on. The best
    // regular page ends before the entry that has the smallest sum of
    // that size and of the size of the entries before it.
    std::vector<uint64_t> Sizes(NumEntries + 1);
    RegularCounts.resize(NumEntries);
    std::deque<size_t> Ends;
    auto getRegularSize = [&](size_t End) {
      return Sizes[End] + End * RegularEntrySize;
    };
    for (size_t I = NumEntries; I-- > 0;) {
      while (!Ends.empty() &&
             getRegularSize(Ends.back()) >= getRegularSize(I + 1))
        Ends.pop_back();
      Ends.push_back(I + 1);
      if (Ends.front() > I + MaxRegularEntries)
        Ends.pop_front();
      uint64_t CompressedSize =
          CompressedSizes[I] + Sizes[I + CompressedCounts[I]];
      // A compressed page with fewer entries can have fewer encodings of
      // its own.
      if (PageKinds == PageChoice::FewestBytes) {
        size_t NumPageLocal = 0;
        for (size_t Count = 1, Most = CompressedCounts[I]; Count < Most;
             ++Count) {
          const uint32_t Id = LocalIds[I + Count - 1];
          if (Id != NotLocal && LastPages[Id] != I) {
            LastPages[Id] = I;
            ++NumPageLocal;
          }
          const uint64_t Size = CompressedPageHeaderSize +
                                Count * CompressedEntrySize + NumPageLocal * 4 +
                                Sizes[I + Count];
          if (Size < CompressedSize) {
            CompressedSize = Size;
            CompressedCounts[I] = Count;
          }
        }
      }
      const uint64_t RegularSize = RegularPageHeaderSize +
                                   getRegularSize(Ends.front()) -
                                   I * RegularEntrySize;
      Sizes[I] = IndexEntrySize + std::min(CompressedSize, RegularSize);
      RegularCounts[I] = RegularSize < CompressedSize ? Ends.front() - I : 0;
    }
  }

  std::vector<Page> Pages;
  for (size_t I = 0, E = NumEntries; I < E;) {
    Page P{I, 0, true, {}};
    DenseMap<uint32_t, uint32_t> LocalIndex;
    while (I + P.Count < E &&
           (CompressedCounts.empty() || P.Count < CompressedCounts[I])) {
      const size_t J = I + P.Count;
      const bool IsNewLocal =
          needsLocal(Encodings[J]) && !LocalIndex.count(Encodings[J]);
      if (!fitsCompressed(I, J, P.Count, P.Local.size(), IsNewLocal))
        break;
      if (IsNewLocal) {
        LocalIndex[Encodings[J]] = P.Local.size();
        P.Local.push_back(Encodings[J]);
      }
      ++P.Count;
    }
    // Use a regular page if it holds more entries, or if the table is built
    // for its size and is smaller with one.
    size_t RegularCount = std::min(E - I, MaxRegularEntries);
    bool UseRegular = P.Count < RegularCount;
    if (PageKinds != PageChoice::MostEntries) {
      RegularCount = RegularCounts[I];
      UseRegular = RegularCount != 0;
    }
    if (UseRegular) {
      P.Count = RegularCount;
      P.IsCompressed = false;
      P.Local.clear();
    }
    I += P.Count;
    Pages.push_back(std::move(P));
  }

  // Sizes and offsets.
  const size_t CommonOffset = HeaderSize;
  const size_t PersonalityOffset = CommonOffset + Common.size() * 4;
  const size_t IndexOffset = PersonalityOffset + Personalities.size() * 4;
  const size_t IndexEnd = IndexOffset + (Pages.size() + 1) * IndexEntrySize;
  // The LSDA index and the second-level pages follow the index.
  const uint64_t BodyOffset = IndexEnd;

  std::string Body;
  for (const auto &[FunctionOffset, LSDAOffset] : LSDAs) {
    append32(Body, FunctionOffset);
    append32(Body, LSDAOffset);
  }

  std::vector<uint64_t> PageOffsets;
  for (const Page &P : Pages) {
    // Keep pages 4-byte aligned.
    while (Body.size() % 4)
      Body.push_back(0);
    PageOffsets.push_back(BodyOffset + Body.size());
    if (!P.IsCompressed) {
      append32(Body, SecondLevelRegular);
      append16(Body, RegularPageHeaderSize);
      append16(Body, P.Count);
      for (size_t J = P.First; J < P.First + P.Count; ++J) {
        append32(Body, Offsets[J]);
        append32(Body, Encodings[J]);
      }
      continue;
    }
    DenseMap<uint32_t, uint32_t> LocalIndex;
    for (size_t J = 0; J < P.Local.size(); ++J)
      LocalIndex[P.Local[J]] = Common.size() + J;
    append32(Body, SecondLevelCompressed);
    append16(Body, CompressedPageHeaderSize);
    append16(Body, P.Count);
    append16(Body, CompressedPageHeaderSize + P.Count * CompressedEntrySize);
    append16(Body, P.Local.size());
    for (size_t J = P.First; J < P.First + P.Count; ++J) {
      auto CI = CommonIndex.find(Encodings[J]);
      const uint32_t Index =
          CI != CommonIndex.end() ? CI->second : LocalIndex[Encodings[J]];
      append32(Body, (Index << 24) | (Offsets[J] - Offsets[P.First]));
    }
    for (uint32_t Encoding : P.Local)
      append32(Body, Encoding);
  }
  if (BodyOffset + Body.size() > UINT32_MAX)
    return createStringError(errc::invalid_argument,
                             "__unwind_info is larger than 4 GiB");

  std::string Out;
  append32(Out, UnwindSectionVersion);
  append32(Out, CommonOffset);
  append32(Out, Common.size());
  append32(Out, PersonalityOffset);
  append32(Out, Personalities.size());
  append32(Out, IndexOffset);
  append32(Out, Pages.size() + 1);
  for (uint32_t Encoding : Common)
    append32(Out, Encoding);
  for (uint64_t Personality : Personalities) {
    // The unwinder reads the offset as a signed number.
    if (Personality - ImageBase > INT32_MAX)
      return createStringError(errc::invalid_argument,
                               "address 0x" + Twine::utohexstr(Personality) +
                                   " cannot be described by __unwind_info");
    Expected<uint32_t> Offset = imageOffset(Personality);
    if (!Offset)
      return Offset.takeError();
    append32(Out, *Offset);
  }
  size_t LSDAIndex = 0;
  for (size_t I = 0; I < Pages.size(); ++I) {
    const uint32_t FirstOffset = Offsets[Pages[I].First];
    while (LSDAIndex < LSDAs.size() && LSDAs[LSDAIndex].first < FirstOffset)
      ++LSDAIndex;
    append32(Out, FirstOffset);
    append32(Out, PageOffsets[I]);
    append32(Out, BodyOffset + LSDAIndex * LSDAEntrySize);
  }
  append32(Out, *EndOffset);
  append32(Out, 0);
  append32(Out, BodyOffset + LSDAs.size() * LSDAEntrySize);
  assert(Out.size() == IndexEnd && "unexpected size of the index");

  Out += Body;
  return Out;
}

} // namespace bolt
} // namespace llvm
