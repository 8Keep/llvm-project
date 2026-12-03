//===- bolt/unittests/Rewrite/MachOUnwindInfoTest.cpp ---------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Tests of the reader and writer of __TEXT,__unwind_info.
//
// The oracle for what a table means is not MachOUnwindInfo::parse() but
// unwinderLookup() below, a transcription of the lookup that libunwind does
// (UnwindCursor::getInfoFromCompactEncodingSection in
// libunwind/src/UnwindCursor.hpp), and decode(), which checks the layout
// rules of <mach-o/compact_unwind_encoding.h> that the lookup relies on.
//
//===----------------------------------------------------------------------===//

#include "bolt/Rewrite/MachOUnwindInfo.h"
#include "MachOTestUtils.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/BinaryFormat/MachO.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/Errno.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Testing/Support/Error.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include <algorithm>
#include <map>
#include <optional>
#include <random>
#include <set>
#if defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#include <unistd.h>
#endif

using namespace llvm;
using namespace llvm::bolt;
using namespace llvm::bolt::machotest;
using namespace llvm::support::endian;
using ::testing::HasSubstr;

namespace {

constexpr uint64_t Base = 0x100000000;

enum : uint32_t {
  SectionVersion = 1,
  RegularPage = 2,
  CompressedPage = 3,
  IsNotFunctionStart = 0x80000000,
  HasLSDA = 0x40000000,
  PersonalityMask = 0x30000000,
  ModeFrameless = 0x02000000,
  ModeDwarf = 0x03000000,
  ModeFrame = 0x04000000,
};
constexpr uint32_t FlagBits = HasLSDA | PersonalityMask;

/// The contents that a test expects of a table.
struct Model {
  std::vector<CompactUnwindEntry> Entries;
  uint64_t End = 0;
};

/// The result of the unwinder's lookup of a program counter.
struct Found {
  uint64_t Start;
  uint64_t End;
  /// Without the personality index and the LSDA flag.
  uint32_t Encoding;
  uint64_t LSDA;
  /// Address of the pointer to the personality routine.
  uint64_t Personality;

  bool operator==(const Found &RHS) const {
    return Start == RHS.Start && End == RHS.End && Encoding == RHS.Encoding &&
           LSDA == RHS.LSDA && Personality == RHS.Personality;
  }
};

raw_ostream &operator<<(raw_ostream &OS, const std::optional<Found> &F) {
  if (!F)
    return OS << "nothing";
  return OS << formatv("[{0:x}, {1:x}) encoding {2:x} lsda {3:x} "
                       "personality {4:x}",
                       F->Start, F->End, F->Encoding, F->LSDA, F->Personality);
}

std::string str(const std::optional<Found> &F) {
  std::string S;
  raw_string_ostream OS(S);
  OS << F;
  return S;
}

/// The range that contains \p PC according to \p M.
std::optional<Found> expectedLookup(const Model &M, uint64_t PC) {
  if (PC >= M.End)
    return std::nullopt;
  auto It = llvm::upper_bound(
      M.Entries, PC,
      [](uint64_t PC, const CompactUnwindEntry &E) { return PC < E.Address; });
  if (It == M.Entries.begin())
    return std::nullopt;
  const uint64_t End = It == M.Entries.end() ? M.End : It->Address;
  const CompactUnwindEntry &E = *std::prev(It);
  return Found{E.Address, End, E.Encoding & ~FlagBits, E.LSDA, E.Personality};
}

/// The bytes at the address of the section in a loaded image. Every read is
/// checked: the unwinder has no idea of the size of the table.
class Memory {
  StringRef Bytes;

public:
  mutable bool BadRead = false;

  explicit Memory(StringRef Bytes) : Bytes(Bytes) {}

  size_t size() const { return Bytes.size(); }
  uint32_t get32(uint64_t Offset) const {
    if (Offset > Bytes.size() || Bytes.size() - Offset < 4) {
      BadRead = true;
      return 0;
    }
    return read32le(Bytes.data() + Offset);
  }
  uint16_t get16(uint64_t Offset) const {
    if (Offset > Bytes.size() || Bytes.size() - Offset < 2) {
      BadRead = true;
      return 0;
    }
    return read16le(Bytes.data() + Offset);
  }
};

/// UnwindCursor::getInfoFromCompactEncodingSection of libunwind, statement by
/// statement, with the section at offset 0 of \p M and the image at \p Base.
std::optional<Found> unwinderLookup(const Memory &M, uint64_t PC) {
  if (M.get32(0) != SectionVersion)
    return std::nullopt;
  const uint32_t CommonOffset = M.get32(4);
  const uint32_t CommonCount = M.get32(8);
  const uint32_t PersonalityOffset = M.get32(12);
  const uint32_t PersonalityCount = M.get32(16);
  const uint32_t IndexOffset = M.get32(20);
  const uint32_t IndexCount = M.get32(24);
  const uint64_t Target = PC - Base;
  auto indexFunction = [&](uint32_t I) {
    return M.get32(IndexOffset + uint64_t(I) * 12);
  };

  uint32_t Low = 0;
  uint32_t High = IndexCount;
  uint32_t Last = High - 1;
  while (Low < High) {
    const uint32_t Mid = (Low + High) / 2;
    if (indexFunction(Mid) <= Target) {
      if (Mid == Last || indexFunction(Mid + 1) > Target) {
        Low = Mid;
        break;
      }
      Low = Mid + 1;
    } else {
      High = Mid;
    }
  }
  const uint32_t FirstLevelFunction = indexFunction(Low);
  const uint64_t Page = M.get32(IndexOffset + uint64_t(Low) * 12 + 4);
  const uint32_t PageKind = M.get32(Page);
  // The unwinder reads the next index entry before it reads the page. For
  // the last entry that is whatever follows the index; it is not used, since
  // the page offset of the last entry is zero and the section does not start
  // with a page kind.
  if (PageKind != RegularPage && PageKind != CompressedPage)
    return std::nullopt;
  const uint32_t NextPageFunction = indexFunction(Low + 1);
  const uint64_t LSDABegin = M.get32(IndexOffset + uint64_t(Low) * 12 + 8);
  const uint64_t LSDAEnd = M.get32(IndexOffset + uint64_t(Low + 1) * 12 + 8);

  uint32_t Encoding = 0;
  uint64_t FuncStart = 0;
  uint64_t FuncEnd = 0;
  if (PageKind == RegularPage) {
    const uint64_t Entries = Page + M.get16(Page + 4);
    const uint32_t Count = M.get16(Page + 6);
    auto function = [&](uint32_t I) { return M.get32(Entries + I * 8); };
    auto encoding = [&](uint32_t I) { return M.get32(Entries + I * 8 + 4); };
    Low = 0;
    High = Count;
    while (Low < High) {
      const uint32_t Mid = (Low + High) / 2;
      if (function(Mid) <= Target) {
        if (Mid == Count - 1) {
          Low = Mid;
          FuncEnd = NextPageFunction + Base;
          break;
        }
        if (function(Mid + 1) > Target) {
          Low = Mid;
          FuncEnd = function(Low + 1) + Base;
          break;
        }
        Low = Mid + 1;
      } else {
        High = Mid;
      }
    }
    Encoding = encoding(Low);
    FuncStart = function(Low) + Base;
    if (Encoding & IsNotFunctionStart) {
      if (Low == 0)
        return std::nullopt; // An assertion in libunwind.
      uint32_t Back = Low;
      do
        --Back;
      while (Back > 0 && (encoding(Back) & IsNotFunctionStart));
      FuncStart = function(Back) + Base;
    }
  } else {
    const uint64_t Entries = Page + M.get16(Page + 4);
    const uint32_t Count = M.get16(Page + 6);
    const uint64_t Encodings = Page + M.get16(Page + 8);
    auto function = [&](uint32_t I) {
      return M.get32(Entries + I * 4) & 0xFFFFFF;
    };
    auto encoding = [&](uint32_t I) {
      const uint32_t Index = M.get32(Entries + I * 4) >> 24;
      if (Index < CommonCount)
        return M.get32(CommonOffset + Index * 4);
      return M.get32(Encodings + uint16_t(Index - uint16_t(CommonCount)) * 4);
    };
    const uint32_t TargetInPage = uint32_t(Target - FirstLevelFunction);
    Low = 0;
    Last = Count - 1;
    High = Count;
    while (Low < High) {
      const uint32_t Mid = (Low + High) / 2;
      if (function(Mid) <= TargetInPage) {
        if (Mid == Last || function(Mid + 1) > TargetInPage) {
          Low = Mid;
          break;
        }
        Low = Mid + 1;
      } else {
        High = Mid;
      }
    }
    FuncStart = function(Low) + FirstLevelFunction + Base;
    if (Low < Last)
      FuncEnd = function(Low + 1) + FirstLevelFunction + Base;
    else
      FuncEnd = NextPageFunction + Base;
    Encoding = encoding(Low);
    if (Encoding & IsNotFunctionStart) {
      if (Low == 0)
        return std::nullopt; // An assertion in libunwind.
      uint32_t Back = Low;
      do
        --Back;
      while (Back > 0 && (encoding(Back) & IsNotFunctionStart));
      FuncStart = function(Back) + FirstLevelFunction + Base;
    }
  }
  if (PC < FuncStart || PC > FuncEnd)
    return std::nullopt;

  uint64_t LSDA = 0;
  if (Encoding & HasLSDA) {
    const uint32_t FuncStartOffset = uint32_t(FuncStart - Base);
    Low = 0;
    High = uint32_t(LSDAEnd - LSDABegin) / 8;
    while (Low < High) {
      const uint32_t Mid = (Low + High) / 2;
      const uint32_t Function = M.get32(LSDABegin + uint64_t(Mid) * 8);
      if (Function == FuncStartOffset) {
        LSDA = M.get32(LSDABegin + uint64_t(Mid) * 8 + 4) + Base;
        break;
      }
      if (Function < FuncStartOffset)
        Low = Mid + 1;
      else
        High = Mid;
    }
    if (LSDA == 0)
      return std::nullopt;
  }
  uint64_t Personality = 0;
  if (uint32_t Index = (Encoding & PersonalityMask) >> 28) {
    --Index;
    if (Index >= PersonalityCount)
      return std::nullopt;
    Personality = Base + int32_t(M.get32(PersonalityOffset + Index * 4));
  }
  return Found{FuncStart, FuncEnd, Encoding & ~FlagBits, LSDA, Personality};
}

/// Decode the table in \p M without the code under test and check the rules
/// of the format. Returns the entries of the table.
std::optional<Model> decode(const Memory &M) {
  Model Result;
  bool Good = true;
  auto fail = [&](const Twine &Message) {
    ADD_FAILURE() << Message.str();
    Good = false;
  };
  if (M.get32(0) != SectionVersion) {
    fail("bad version");
    return std::nullopt;
  }
  const uint32_t CommonOffset = M.get32(4);
  const uint32_t CommonCount = M.get32(8);
  const uint32_t PersonalityOffset = M.get32(12);
  const uint32_t PersonalityCount = M.get32(16);
  const uint32_t IndexOffset = M.get32(20);
  const uint32_t IndexCount = M.get32(24);
  if (CommonCount > 127)
    fail("more than 127 common encodings");
  if (PersonalityCount > 3)
    fail("more than 3 personalities");
  if (IndexCount == 0) {
    fail("no index entries: the unwinder needs the last one");
    return std::nullopt;
  }
  // The three arrays of the header part: inside it, 4-byte aligned, not
  // overlapping the header or each other.
  std::vector<std::pair<uint64_t, uint64_t>> Used{{0, 28}};
  auto use = [&](uint64_t Offset, uint64_t Size, uint64_t Limit,
                 const char *What) {
    if (Offset % 4 || Offset > Limit || Size > Limit - Offset)
      fail(Twine(What) + " is misaligned or out of bounds");
    if (Size)
      Used.emplace_back(Offset, Offset + Size);
  };
  use(CommonOffset, uint64_t(CommonCount) * 4, M.size(), "common encodings");
  use(PersonalityOffset, uint64_t(PersonalityCount) * 4, M.size(),
      "personalities");
  use(IndexOffset, uint64_t(IndexCount) * 12, M.size(), "index");
  if (!Good)
    return std::nullopt;

  std::set<uint32_t> Common;
  for (uint32_t I = 0; I != CommonCount; ++I)
    if (!Common.insert(M.get32(CommonOffset + I * 4)).second)
      fail("duplicate common encoding");

  auto personality = [&](uint32_t Encoding) -> uint64_t {
    const uint32_t Index = (Encoding & PersonalityMask) >> 28;
    if (Index == 0)
      return 0;
    if (Index > PersonalityCount) {
      fail("personality index out of range");
      return 0;
    }
    // The unwinder reads the offset as a signed number.
    return Base + int32_t(M.get32(PersonalityOffset + (Index - 1) * 4));
  };

  const uint64_t LSDAFirst = M.get32(IndexOffset + 8);
  const uint64_t LSDALast =
      M.get32(IndexOffset + uint64_t(IndexCount - 1) * 12 + 8);
  if (LSDALast < LSDAFirst || (LSDALast - LSDAFirst) % 8)
    fail("bad extent of the LSDA index");
  else
    use(LSDAFirst, LSDALast - LSDAFirst, M.size(), "LSDA index");
  if (LSDAFirst < 28 && LSDALast != LSDAFirst)
    fail("LSDA index is in the header");
  // The LSDA index as a whole is sorted by function.
  for (uint64_t Off = LSDAFirst; Off + 8 < LSDALast; Off += 8)
    if (M.get32(Off) >= M.get32(Off + 8))
      fail("LSDA index is not sorted");

  if (M.get32(IndexOffset + uint64_t(IndexCount - 1) * 12 + 4) != 0)
    fail("last index entry has a page");
  Result.End = Base + M.get32(IndexOffset + uint64_t(IndexCount - 1) * 12);

  uint64_t PrevLSDAEnd = LSDAFirst;
  for (uint32_t I = 0; I + 1 < IndexCount && Good; ++I) {
    const uint64_t IndexEntry = IndexOffset + uint64_t(I) * 12;
    const uint32_t First = M.get32(IndexEntry);
    const uint32_t NextFirst = M.get32(IndexEntry + 12);
    const uint64_t Page = M.get32(IndexEntry + 4);
    const uint64_t LSDABegin = M.get32(IndexEntry + 8);
    const uint64_t LSDAEnd = M.get32(IndexEntry + 20);
    if (First >= NextFirst)
      fail("index is not sorted");
    if (LSDABegin != PrevLSDAEnd || LSDAEnd < LSDABegin ||
        (LSDAEnd - LSDABegin) % 8 || LSDAEnd > LSDALast)
      fail("LSDA ranges of the pages are not consecutive");
    PrevLSDAEnd = LSDAEnd;
    if (Page < 28)
      fail("page is in the header");

    std::vector<std::pair<uint32_t, uint32_t>> Entries;
    const uint32_t Kind = M.get32(Page);
    uint64_t PageSize = 0;
    if (Kind == RegularPage) {
      const uint32_t EntriesOffset = M.get16(Page + 4);
      const uint32_t Count = M.get16(Page + 6);
      if (EntriesOffset < 8 || EntriesOffset % 4)
        fail("bad entries offset in a regular page");
      PageSize = EntriesOffset + uint64_t(Count) * 8;
      for (uint32_t J = 0; J != Count; ++J)
        Entries.emplace_back(M.get32(Page + EntriesOffset + J * 8),
                             M.get32(Page + EntriesOffset + J * 8 + 4));
    } else if (Kind == CompressedPage) {
      const uint32_t EntriesOffset = M.get16(Page + 4);
      const uint32_t Count = M.get16(Page + 6);
      const uint32_t LocalOffset = M.get16(Page + 8);
      const uint32_t LocalCount = M.get16(Page + 10);
      if (EntriesOffset < 12 || EntriesOffset % 4 || LocalOffset % 4 ||
          (LocalCount && LocalOffset < EntriesOffset + Count * 4))
        fail("bad offsets in a compressed page");
      if (CommonCount + LocalCount > 256)
        fail("encodings of a compressed page cannot be indexed by 8 bits");
      PageSize =
          std::max<uint64_t>(EntriesOffset + uint64_t(Count) * 4,
                             LocalCount ? LocalOffset + LocalCount * 4 : 0);
      std::set<uint32_t> Local;
      for (uint32_t J = 0; J != LocalCount; ++J) {
        const uint32_t Encoding = M.get32(Page + LocalOffset + J * 4);
        if (!Local.insert(Encoding).second || Common.count(Encoding))
          fail("duplicate encoding in a compressed page");
      }
      for (uint32_t J = 0; J != Count; ++J) {
        const uint32_t Value = M.get32(Page + EntriesOffset + J * 4);
        const uint32_t Index = Value >> 24;
        uint32_t Encoding = 0;
        if (Index < CommonCount)
          Encoding = M.get32(CommonOffset + Index * 4);
        else if (Index - CommonCount < LocalCount)
          Encoding = M.get32(Page + LocalOffset + (Index - CommonCount) * 4);
        else
          fail("encoding index out of range");
        Entries.emplace_back(First + (Value & 0xFFFFFF), Encoding);
      }
    } else {
      fail("unknown page kind " + Twine(Kind));
      break;
    }
    use(Page, PageSize, M.size(), "page");
    if (PageSize > 4096)
      fail("page is larger than 4096 bytes");
    if (Entries.empty()) {
      fail("page without entries");
      break;
    }
    // The first-level index is searched by the first function of a page.
    if (Entries.front().first != First)
      fail("page does not start with the function of its index entry");
    if (Entries.back().first >= NextFirst)
      fail("page reaches into the next one");

    std::map<uint32_t, uint32_t> LSDAs;
    for (uint64_t Off = LSDABegin; Off < LSDAEnd; Off += 8)
      LSDAs[M.get32(Off)] = M.get32(Off + 4);
    size_t NumWithLSDA = 0;
    for (size_t J = 0; J != Entries.size(); ++J) {
      const auto &[Function, Encoding] = Entries[J];
      if (J && Function <= Entries[J - 1].first)
        fail("page is not sorted");
      CompactUnwindEntry E;
      E.Address = Base + Function;
      E.Encoding = Encoding & ~FlagBits;
      E.Personality = personality(Encoding);
      if (Encoding & HasLSDA) {
        ++NumWithLSDA;
        auto It = LSDAs.find(Function);
        if (It == LSDAs.end())
          fail("no LSDA in the range of the page for a function with one");
        else
          E.LSDA = Base + It->second;
      }
      Result.Entries.push_back(E);
    }
    if (NumWithLSDA != LSDAs.size())
      fail("LSDA index has entries for functions without an LSDA");
  }
  if (PrevLSDAEnd != LSDALast)
    fail("LSDA index is larger than the ranges of the pages");

  llvm::sort(Used);
  for (size_t I = 1; I < Used.size(); ++I)
    if (Used[I - 1].second > Used[I].first)
      fail("parts of the table overlap");
  if (M.BadRead)
    fail("read outside of the table");
  if (!Good)
    return std::nullopt;
  return Result;
}

bool sameEntries(ArrayRef<CompactUnwindEntry> A,
                 ArrayRef<CompactUnwindEntry> B) {
  if (A.size() != B.size())
    return false;
  for (size_t I = 0; I != A.size(); ++I)
    if (A[I].Address != B[I].Address ||
        (A[I].Encoding & ~FlagBits) != (B[I].Encoding & ~FlagBits) ||
        A[I].Personality != B[I].Personality || A[I].LSDA != B[I].LSDA)
      return false;
  return true;
}

/// Addresses worth looking up: around every boundary of \p M and some random
/// ones.
std::vector<uint64_t> probes(const Model &M, std::mt19937_64 &Rng,
                             size_t NumRandom = 2000) {
  std::vector<uint64_t> Result{Base, M.End - 1, M.End, M.End + 4,
                               M.End + 0x100000};
  for (const CompactUnwindEntry &E : M.Entries) {
    Result.push_back(E.Address - 1);
    Result.push_back(E.Address);
    Result.push_back(E.Address + 1);
  }
  if (!M.Entries.empty()) {
    const uint64_t First = M.Entries.front().Address;
    const uint64_t Low = First - std::min<uint64_t>(First - Base, 64);
    for (size_t I = 0; I != NumRandom; ++I)
      Result.push_back(Low + Rng() % (M.End + 64 - Low + 1));
  }
  return Result;
}

/// Compare what the unwinder finds in \p Mem with \p M.
void checkLookups(const Model &M, const Memory &Mem, std::mt19937_64 &Rng) {
  size_t NumFailures = 0;
  for (uint64_t PC : probes(M, Rng)) {
    const std::optional<Found> Expected = expectedLookup(M, PC);
    const std::optional<Found> Actual = unwinderLookup(Mem, PC);
    if (Expected == Actual)
      continue;
    ADD_FAILURE() << "pc 0x" << utohexstr(PC) << ": expected " << str(Expected)
                  << ", the unwinder finds " << str(Actual);
    if (++NumFailures == 5)
      break;
  }
  EXPECT_FALSE(Mem.BadRead) << "the unwinder read outside of the table";
}

/// Build the table for \p M and check it against the format, the unwinder
/// and the reader.
void checkBuild(const Model &M, uint64_t Seed = 0,
                MachOUnwindInfo::PageChoice Pages =
                    MachOUnwindInfo::PageChoice::MostEntries) {
  std::mt19937_64 Rng(Seed);

  Expected<std::string> Table =
      MachOUnwindInfo::build(M.Entries, M.End, Base, Pages);
  ASSERT_THAT_EXPECTED(Table, Succeeded());
  const Memory Mem(*Table);
  std::optional<Model> Decoded = decode(Mem);
  ASSERT_TRUE(Decoded);
  EXPECT_TRUE(sameEntries(Decoded->Entries, M.Entries));
  EXPECT_EQ(Decoded->End, M.End);
  checkLookups(M, Mem, Rng);

  MachOUnwindInfo Parsed;
  ASSERT_THAT_ERROR(Parsed.parse(*Table, Base), Succeeded());
  EXPECT_TRUE(sameEntries(Parsed.entries(), M.Entries));
  EXPECT_EQ(Parsed.getEndAddress(), M.End);

  // The same input gives the same bytes.
  Expected<std::string> Again =
      MachOUnwindInfo::build(M.Entries, M.End, Base, Pages);
  ASSERT_THAT_EXPECTED(Again, Succeeded());
  EXPECT_EQ(*Again, *Table);
}

/// Parameters of a random table.
struct Shape {
  size_t NumEntries = 1000;
  /// Number of distinct encodings to choose from.
  unsigned NumEncodings = 8;
  /// Of 1000 entries, how many use an encoding nothing else uses.
  unsigned UniquePerMille = 0;
  unsigned NumPersonalities = 1;
  /// Of 1000 entries, how many have an exception table.
  unsigned LSDAPerMille = 100;
  /// Of 1000 entries, how many are more than 16 MiB after the previous one.
  unsigned FarPerMille = 0;
  /// Largest distance of other entries, in instructions.
  uint32_t MaxDistance = 64;
};

Model randomModel(const Shape &S, uint64_t Seed) {
  std::mt19937_64 Rng(Seed);
  auto below = [&](uint64_t N) { return Rng() % N; };
  Model M;
  uint64_t Address = Base + 0x4000 + 4 * below(64);
  uint32_t NextUnique = 0;
  for (size_t I = 0; I != S.NumEntries; ++I) {
    CompactUnwindEntry E;
    E.Address = Address;
    if (below(1000) < S.UniquePerMille)
      E.Encoding = ModeFrameless | (++NextUnique & 0xFFFFFF);
    else if (uint64_t Choice = below(S.NumEncodings))
      // The low encodings are chosen more often, as in a real program.
      E.Encoding = ModeFrame | uint32_t(below(Choice + 1));
    if (below(1000) < S.LSDAPerMille)
      E.LSDA = Base + 0x10000000 + 4 * below(0x1000000);
    if (S.NumPersonalities && (E.LSDA || below(50) == 0))
      E.Personality = Base + 0x8000 + 8 * below(S.NumPersonalities);
    M.Entries.push_back(E);
    Address += 4 * (1 + below(S.MaxDistance));
    if (below(1000) < S.FarPerMille)
      Address += 0x1000000 + 4 * below(0x400000);
  }
  M.End = Address;
  return M;
}

/// A mapping that ends before a page without access: reading past the
/// end of a buffer placed in it is a crash and not a silent success.
class GuardedBuffer {
  char *Map = nullptr;
  size_t Usable = 0;
#if defined(__unix__) || defined(__APPLE__)
  size_t MapSize = 0;
#endif
  std::string Fallback;

public:
  explicit GuardedBuffer(size_t Capacity) {
#if defined(__unix__) || defined(__APPLE__)
    const long Page = sysconf(_SC_PAGESIZE);
    if (Page <= 0) {
      ADD_FAILURE() << "cannot determine the guard page size";
      return;
    }
    Usable = alignTo(Capacity, Page);
    MapSize = Usable + Page;
    void *P = mmap(nullptr, MapSize, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANON, -1, 0);
    if (P == MAP_FAILED) {
      ADD_FAILURE() << "no buffer before a guard page: " << sys::StrError();
      return;
    }
    if (mprotect(static_cast<char *>(P) + Usable, Page, PROT_NONE) != 0) {
      ADD_FAILURE() << "no guard page after the buffer: " << sys::StrError();
      munmap(P, MapSize);
      return;
    }
    Map = static_cast<char *>(P);
#endif
  }
  ~GuardedBuffer() {
#if defined(__unix__) || defined(__APPLE__)
    if (Map)
      munmap(Map, MapSize);
#endif
  }
  StringRef place(StringRef Bytes) {
    if (!Map || Bytes.size() > Usable) {
      Fallback = Bytes.str();
      return Fallback;
    }
    char *P = Map + Usable - Bytes.size();
    memcpy(P, Bytes.data(), Bytes.size());
    return StringRef(P, Bytes.size());
  }
};

std::string buildOrDie(const Model &M) {
  Expected<std::string> Table = MachOUnwindInfo::build(M.Entries, M.End, Base);
  if (!Table) {
    ADD_FAILURE() << toString(Table.takeError());
    return std::string();
  }
  return *Table;
}

std::string parseFailure(StringRef Bytes) {
  MachOUnwindInfo Info;
  Error E = Info.parse(Bytes, Base);
  if (!E)
    return "<accepted>";
  return toString(std::move(E));
}

void set32(std::string &Bytes, size_t Offset, uint32_t Value) {
  ASSERT_LE(Offset + 4, Bytes.size());
  write32le(&Bytes[Offset], Value);
}
void set16(std::string &Bytes, size_t Offset, uint16_t Value) {
  ASSERT_LE(Offset + 2, Bytes.size());
  write16le(&Bytes[Offset], Value);
}

} // namespace

TEST(MachOUnwindInfo, NoEntries) {
  Model M;
  M.End = Base + 0x4000;
  checkBuild(M);
}

TEST(MachOUnwindInfo, OneEntry) {
  Model M;
  M.Entries.push_back({Base + 0x4000, ModeFrame, 0, 0});
  M.End = Base + 0x4010;
  checkBuild(M);

  M.Entries[0].LSDA = Base + 0x5000;
  M.Entries[0].Personality = Base + 0x8000;
  checkBuild(M);
}

TEST(MachOUnwindInfo, FlagsComeFromTheFields) {
  // Flag bits in the encoding of an entry are ignored when writing and
  // removed when reading.
  Model M;
  M.Entries.push_back({Base + 0x4000, ModeFrame | HasLSDA | 0x10000000, 0, 0});
  M.Entries.push_back({Base + 0x4010, ModeFrame, Base + 0x8000, Base + 0x9000});
  M.End = Base + 0x4020;
  const std::string Table = buildOrDie(M);
  const Memory Mem(Table);
  EXPECT_EQ(unwinderLookup(Mem, Base + 0x4000),
            (Found{Base + 0x4000, Base + 0x4010, ModeFrame, 0, 0}));
  EXPECT_EQ(unwinderLookup(Mem, Base + 0x4010),
            (Found{Base + 0x4010, Base + 0x4020, ModeFrame, Base + 0x9000,
                   Base + 0x8000}));
  MachOUnwindInfo Info;
  ASSERT_THAT_ERROR(Info.parse(Table, Base), Succeeded());
  ASSERT_EQ(Info.entries().size(), 2u);
  EXPECT_EQ(Info.entries()[0].Encoding, uint32_t(ModeFrame));
  EXPECT_EQ(Info.entries()[1].Encoding, uint32_t(ModeFrame));
}

TEST(MachOUnwindInfo, GetEntryFor) {
  Model M = randomModel(Shape(), 7);
  MachOUnwindInfo Info;
  ASSERT_THAT_ERROR(Info.parse(buildOrDie(M), Base), Succeeded());
  std::mt19937_64 Rng(1);
  for (uint64_t PC : probes(M, Rng)) {
    const std::optional<Found> Expected = expectedLookup(M, PC);
    const CompactUnwindEntry *E = Info.getEntryFor(PC);
    ASSERT_EQ(E != nullptr, Expected.has_value()) << utohexstr(PC);
    if (E)
      EXPECT_EQ(E->Address, Expected->Start) << utohexstr(PC);
  }
}

TEST(MachOUnwindInfo, RandomTables) {
  struct {
    const char *Name;
    Shape S;
  } Cases[] = {
      {"small", {40, 3, 0, 1, 200, 0, 16}},
      {"no exception tables", {3000, 20, 0, 0, 0, 0, 64}},
      {"every entry has an exception table", {3000, 6, 0, 2, 1000, 0, 64}},
      {"three personalities", {3000, 12, 0, 3, 300, 0, 64}},
      {"127 encodings", {3000, 127, 0, 1, 50, 0, 64}},
      {"128 encodings", {3000, 128, 0, 1, 50, 0, 64}},
      {"600 encodings", {3000, 600, 0, 1, 50, 0, 64}},
      {"some unique encodings", {3000, 40, 100, 1, 50, 0, 64}},
      {"many unique encodings", {3000, 100, 600, 1, 50, 0, 64}},
      {"all unique encodings", {3000, 1, 1000, 1, 50, 0, 64}},
      {"gaps above 16 MiB", {3000, 30, 0, 1, 100, 20, 64}},
      {"only gaps above 16 MiB", {120, 30, 0, 1, 500, 1000, 64}},
      {"sparse", {3000, 30, 0, 1, 100, 0, 20000}},
      {"two personalities", {3000, 300, 20, 2, 80, 0, 128}},
  };
  for (const auto &C : Cases) {
    SCOPED_TRACE(C.Name);
    checkBuild(randomModel(C.S, /*Seed=*/1), /*Seed=*/1);
  }
}

TEST(MachOUnwindInfo, PageBoundaries) {
  // A compressed page of 4096 bytes holds 1021 entries. Put functions with
  // and without exception tables at the first and at the last position of
  // pages: the LSDA index of a page is found through its first-level entry.
  for (size_t NumEntries : {1020, 1021, 1022, 2042, 2043, 3063, 3064})
    for (unsigned Period : {1, 2, 1021, 1022}) {
      SCOPED_TRACE("entries " + utostr(NumEntries) + ", period " +
                   utostr(Period));
      Model M;
      for (size_t I = 0; I != NumEntries; ++I) {
        CompactUnwindEntry E;
        E.Address = Base + 0x4000 + I * 16;
        E.Encoding = ModeFrame | (I % 3);
        if (I % Period == 0 || I % Period == Period - 1) {
          E.LSDA = Base + 0x100000 + I * 8;
          E.Personality = Base + 0x8000;
        }
        M.Entries.push_back(E);
      }
      M.End = Base + 0x4000 + NumEntries * 16;
      checkBuild(M);
    }
}

TEST(MachOUnwindInfo, CompressedPagesAreUsedWherePossible) {
  // 10000 entries with 21 encodings, close to each other: 4 bytes each, and
  // for each of the 10 pages a header and an index entry of 12 bytes.
  const Model M = randomModel({10000, 20, 0, 0, 0, 0, 64}, 5);
  const std::string Table = buildOrDie(M);
  EXPECT_LE(Table.size(), 28 + 21 * 4 + 11 * 12 + 10 * 12 + 10000 * 4u);
}

TEST(MachOUnwindInfo, MaxSize) {
  using PageChoice = MachOUnwindInfo::PageChoice;
  auto getSize = [](const Model &M, PageChoice Pages) -> size_t {
    Expected<std::string> Table =
        MachOUnwindInfo::build(M.Entries, M.End, Base, Pages);
    if (!Table) {
      ADD_FAILURE() << toString(Table.takeError());
      return 0;
    }
    return Table->size();
  };
  // No table is larger than the bound: with one encoding, with few, and
  // with an encoding for every entry; with entries close to each other and
  // too far apart for a compressed page; with an exception table for every
  // entry.
  for (size_t NumEntries : {1, 127, 128, 510, 511, 512, 1021, 1022, 3150})
    for (unsigned NumEncodings : {1u, 3u, 255u, 1u << 20})
      for (uint64_t Distance : {16ull, 1ull << 14}) {
        SCOPED_TRACE("entries " + utostr(NumEntries) + ", encodings " +
                     utostr(NumEncodings) + ", distance " + utostr(Distance));
        Model M;
        for (size_t I = 0; I != NumEntries; ++I) {
          CompactUnwindEntry E;
          E.Address = Base + 0x4000 + I * Distance;
          E.Encoding = ModeFrame | (I % NumEncodings);
          E.LSDA = Base + 0x100000 + I * 8;
          E.Personality = Base + 0x8000 + 8 * (I % 3);
          M.Entries.push_back(E);
        }
        M.End = Base + 0x4000 + NumEntries * Distance;
        for (PageChoice Pages :
             {PageChoice::MostEntries, PageChoice::FewestBytes,
              PageChoice::FewestBytesOfFullPages})
          EXPECT_LE(getSize(M, Pages),
                    MachOUnwindInfo::getMaxSize(NumEntries, NumEntries));
      }

  // Ten regular pages that are full, with three personality routines. The
  // bound has room for 127 encodings that pages share, which regular pages
  // do not use, for an eleventh page with its entry of the index, and for
  // the header of a compressed page, which is 4 bytes larger.
  Model M;
  const size_t NumEntries = 10 * 511;
  for (size_t I = 0; I != NumEntries; ++I) {
    CompactUnwindEntry E;
    E.Address = Base + 0x4000 + I * 16;
    E.Encoding = ModeFrame | I;
    E.LSDA = Base + 0x100000 + I * 8;
    E.Personality = Base + 0x8000 + 8 * (I % 3);
    M.Entries.push_back(E);
  }
  M.End = Base + 0x4000 + NumEntries * 16;
  EXPECT_EQ(getSize(M, PageChoice::MostEntries) + 127 * 4 + 24 + 10 * 4,
            MachOUnwindInfo::getMaxSize(NumEntries, NumEntries));
}

TEST(MachOUnwindInfo, PagesOfFewestBytes) {
  using PageChoice = MachOUnwindInfo::PageChoice;
  auto getSize = [](const Model &M, PageChoice Pages) -> size_t {
    Expected<std::string> Table =
        MachOUnwindInfo::build(M.Entries, M.End, Base, Pages);
    if (!Table) {
      ADD_FAILURE() << toString(Table.takeError());
      return 0;
    }
    return Table->size();
  };
  // Entries of one encoding, \p Gap bytes apart after every \p Run of them
  // and 16 bytes otherwise.
  auto getModel = [](size_t NumEntries, size_t Run, uint64_t Gap) {
    Model M;
    uint64_t Address = Base + 0x4000;
    for (size_t I = 0; I != NumEntries; ++I) {
      M.Entries.push_back({Address, ModeFrame, 0, 0});
      Address += (I + 1) % Run ? 16 : Gap;
    }
    M.End = Address;
    return M;
  };
  // The header and the encoding of all entries.
  constexpr size_t Header = 28 + 4;
  // Too far for the entries of one compressed page.
  constexpr uint64_t Far = uint64_t(1) << 25;

  // A compressed page ends after 300 entries here. A regular page holds
  // 511 entries and takes 8 bytes for each one, a compressed page 4.
  {
    const Model M = getModel(600, 300, Far);
    EXPECT_EQ(getSize(M, PageChoice::MostEntries),
              Header + 3 * 12 + (8 + 511 * 8) + (12 + 89 * 4));
    EXPECT_EQ(getSize(M, PageChoice::FewestBytes),
              Header + 3 * 12 + 2 * (12 + 300 * 4));
    checkBuild(M, 0, PageChoice::FewestBytes);
  }
  // Few entries of a compressed page do not make up for its header and its
  // entry of the index: with them, 5 entries are 44 bytes, which is more
  // than the 8 bytes of each entry of a full regular page. 6 entries are 48
  // bytes.
  {
    const Model M = getModel(600, 5, Far);
    EXPECT_EQ(getSize(M, PageChoice::MostEntries),
              Header + 3 * 12 + (8 + 511 * 8) + (8 + 89 * 8));
    EXPECT_EQ(getSize(M, PageChoice::FewestBytes),
              Header + 3 * 12 + (8 + 511 * 8) + (8 + 89 * 8));
  }
  {
    const Model M = getModel(600, 6, Far);
    EXPECT_EQ(getSize(M, PageChoice::MostEntries),
              Header + 3 * 12 + (8 + 511 * 8) + (8 + 89 * 8));
    EXPECT_EQ(getSize(M, PageChoice::FewestBytes),
              Header + 101 * 12 + 100 * (12 + 6 * 4));
    checkBuild(M, 0, PageChoice::FewestBytes);
  }
  // A regular page has a header and an entry of the index as well: for 20
  // entries they are a byte of each entry.
  {
    const Model M = getModel(20, 5, Far);
    EXPECT_EQ(getSize(M, PageChoice::MostEntries),
              Header + 2 * 12 + (8 + 20 * 8));
    EXPECT_EQ(getSize(M, PageChoice::FewestBytes),
              Header + 5 * 12 + 4 * (12 + 5 * 4));
  }
  // An encoding that is not one of all pages is 4 bytes of a compressed
  // page: entries that have an encoding each take 8 bytes there as well.
  {
    Model M = getModel(300, 300, 16);
    for (size_t I = 0; I != M.Entries.size(); ++I)
      M.Entries[I].Encoding = ModeFrame | I;
    EXPECT_EQ(getSize(M, PageChoice::MostEntries),
              28 + 2 * 12 + (8 + 300 * 8u));
    EXPECT_EQ(getSize(M, PageChoice::FewestBytes),
              28 + 2 * 12 + (8 + 300 * 8u));
  }
  // Ten entries that are too far apart for a compressed page, then 300
  // that are not: a regular page for the first ones, which does not have
  // to be full, and a compressed page.
  {
    Model M = getModel(10, 1, Far);
    const Model Dense = getModel(300, 300, 16);
    for (const CompactUnwindEntry &Entry : Dense.Entries)
      M.Entries.push_back({M.End + (Entry.Address - Base), ModeFrame, 0, 0});
    M.End += Dense.End - Base;
    EXPECT_EQ(getSize(M, PageChoice::MostEntries),
              Header + 2 * 12 + (8 + 310 * 8));
    EXPECT_EQ(getSize(M, PageChoice::FewestBytes),
              Header + 3 * 12 + (8 + 10 * 8) + (12 + 300 * 4));
    checkBuild(M, 0, PageChoice::FewestBytes);
  }
  // An entry, then 600 entries that have an encoding each: no encoding is
  // one of all pages, and the entries are more than the 511 of a regular
  // page. An entry of a compressed page is 8 bytes then, as on a regular
  // page, and the header of a compressed page is 4 bytes larger: the pages
  // are two regular ones, of 90 and of 511 entries.
  {
    Model M = getModel(1, 1, Far);
    for (size_t I = 0; I != 600; ++I)
      M.Entries.push_back(
          {M.End + 16 * I, ModeFrame | static_cast<uint32_t>(I + 1), 0, 0});
    M.End += 16 * 600;
    EXPECT_EQ(getSize(M, PageChoice::FewestBytes),
              28 + 3 * 12 + (8 + 511 * 8) + (8 + 90 * 8u));
    checkBuild(M, 0, PageChoice::FewestBytes);
  }
  // Two encodings that are not among the 127 of all pages, for two entries
  // each: a compressed page has each of them once.
  {
    Model M;
    uint64_t Address = Base + 0x4000;
    for (uint32_t I = 0; I != 3 * 127; ++I, Address += 16)
      M.Entries.push_back({Address, ModeFrame | (I % 127 + 1), 0, 0});
    Address += Far;
    for (uint32_t I = 0; I != 4; ++I, Address += 16)
      M.Entries.push_back({Address, ModeFrame | (200 + I % 2), 0, 0});
    M.End = Address;
    EXPECT_EQ(getSize(M, PageChoice::FewestBytes),
              28 + 127 * 4 + 3 * 12 + (12 + 381 * 4) + (12 + 4 * 4 + 2 * 4u));
    checkBuild(M, 0, PageChoice::FewestBytes);
  }
  // Tables of a few entries, some far apart and some with an encoding of
  // their own: the size is the smallest one of all the ways to make pages
  // of them, compressed pages that extend as far as their entries are in
  // reach and regular pages of any number of entries.
  for (uint64_t Seed = 0; Seed != 200; ++Seed) {
    SCOPED_TRACE("seed " + utostr(Seed));
    std::mt19937_64 Rng(Seed);
    Model M;
    uint64_t Address = Base + 0x4000;
    const size_t NumEntries = 1 + Rng() % 14;
    std::map<uint32_t, unsigned> NumUses;
    for (size_t I = 0; I != NumEntries; ++I) {
      // Half of the entries share three encodings.
      const uint32_t Encoding =
          ModeFrame | static_cast<uint32_t>(Rng() % 2 ? Rng() % 3 : 16 + I);
      M.Entries.push_back({Address, Encoding, 0, 0});
      ++NumUses[Encoding];
      Address += Rng() % 3 ? 16 : Far;
    }
    M.End = Address;
    size_t NumCommon = 0;
    for (const auto &[Encoding, Num] : NumUses)
      NumCommon += Num > 1;
    // The size of the pages for the entries from each one on, with their
    // entries of the index.
    std::vector<size_t> Sizes(NumEntries + 1);
    for (size_t I = NumEntries; I-- > 0;) {
      size_t Best = SIZE_MAX;
      for (size_t End = I + 1; End <= NumEntries; ++End)
        Best = std::min(Best, 12 + 8 + (End - I) * 8 + Sizes[End]);
      size_t End = I;
      std::set<uint32_t> Local;
      for (; End != NumEntries &&
             M.Entries[End].Address - M.Entries[I].Address < (1 << 24);
           ++End)
        if (NumUses[M.Entries[End].Encoding] == 1)
          Local.insert(M.Entries[End].Encoding);
      Best = std::min(Best,
                      12 + 12 + (End - I) * 4 + Local.size() * 4 + Sizes[End]);
      Sizes[I] = Best;
    }
    EXPECT_EQ(getSize(M, PageChoice::FewestBytes),
              28 + NumCommon * 4 + 12 + Sizes[0]);
    checkBuild(M, Seed, PageChoice::FewestBytes);
  }
  // 127 encodings for three entries each, which all pages have, and 80
  // encodings for two entries each. The first entry reaches the first
  // entries of these 80 and not the second ones: a compressed page with
  // all the entries that it has room for and a second page have the 80
  // encodings twice, in a regular page the second time. The smallest table
  // ends the first page before them.
  {
    Model M;
    uint64_t Address = Base + 0x4000;
    for (uint32_t I = 0; I != 3 * 127; ++I, Address += 16)
      M.Entries.push_back({Address, ModeFrame | (I % 127 + 1), 0, 0});
    Address += 12 << 20;
    for (uint32_t I = 0; I != 80; ++I, Address += 16)
      M.Entries.push_back({Address, ModeFrame | (200 + I), 0, 0});
    Address += 8 << 20;
    for (uint32_t I = 0; I != 80; ++I, Address += 16)
      M.Entries.push_back({Address, ModeFrame | (200 + I), 0, 0});
    M.End = Address;
    EXPECT_EQ(getSize(M, PageChoice::FewestBytesOfFullPages),
              28 + 127 * 4 + 3 * 12 + (12 + 461 * 4 + 80 * 4) + (8 + 80 * 8u));
    EXPECT_EQ(getSize(M, PageChoice::FewestBytes),
              28 + 127 * 4 + 3 * 12 + (12 + 381 * 4) +
                  (12 + 160 * 4 + 80 * 4u));
    checkBuild(M, 0, PageChoice::FewestBytes);
    checkBuild(M, 0, PageChoice::FewestBytesOfFullPages);
  }
  // The same kinds of entries in a random order, some of them far apart:
  // the sizes are the smallest ones of all the ways to make pages of them,
  // and of the ways whose compressed pages extend as far as they can.
  for (uint64_t Seed = 0; Seed != 60; ++Seed) {
    SCOPED_TRACE("seed " + utostr(Seed));
    std::mt19937_64 Rng(Seed);
    std::vector<uint32_t> Encodings;
    for (uint32_t I = 0; I != 3 * 127; ++I)
      Encodings.push_back(ModeFrame | (I % 127 + 1));
    const uint32_t NumOwn = 1 + Rng() % 40;
    for (uint32_t I = 0; I != 2 * NumOwn; ++I)
      Encodings.push_back(ModeFrame | (200 + I % NumOwn));
    std::shuffle(Encodings.begin(), Encodings.end(), Rng);
    Model M;
    uint64_t Address = Base + 0x4000;
    for (const uint32_t Encoding : Encodings) {
      M.Entries.push_back({Address, Encoding, 0, 0});
      Address += Rng() % 40 ? 16 : 5 << 20;
    }
    M.End = Address;
    const size_t NumEntries = M.Entries.size();
    for (const bool AreFull : {false, true}) {
      std::vector<size_t> Sizes(NumEntries + 1);
      for (size_t I = NumEntries; I-- > 0;) {
        size_t Best = SIZE_MAX;
        for (size_t End = I + 1; End <= NumEntries; ++End)
          Best = std::min(Best, 12 + 8 + (End - I) * 8 + Sizes[End]);
        std::set<uint32_t> Own;
        size_t BestCompressed = SIZE_MAX;
        for (size_t End = I;
             End != NumEntries &&
             M.Entries[End].Address - M.Entries[I].Address < (1 << 24);
             ++End) {
          if ((M.Entries[End].Encoding & 0xfff) >= 200)
            Own.insert(M.Entries[End].Encoding);
          const size_t Size =
              12 + 12 + (End + 1 - I) * 4 + Own.size() * 4 + Sizes[End + 1];
          BestCompressed = AreFull ? Size : std::min(BestCompressed, Size);
        }
        Sizes[I] = std::min(Best, BestCompressed);
      }
      const PageChoice Pages = AreFull ? PageChoice::FewestBytesOfFullPages
                                       : PageChoice::FewestBytes;
      EXPECT_EQ(getSize(M, Pages), 28 + 127 * 4 + 12 + Sizes[0]);
      checkBuild(M, Seed, Pages);
    }
  }
  // The tables of random entries say what the entries say, and are not
  // larger.
  for (uint64_t Seed = 0; Seed != 20; ++Seed) {
    SCOPED_TRACE("seed " + utostr(Seed));
    const Model M = randomModel({2000, 300, 4, 3, 50, 20, 1 << 16}, Seed);
    checkBuild(M, Seed, PageChoice::FewestBytes);
    checkBuild(M, Seed, PageChoice::FewestBytesOfFullPages);
    EXPECT_LE(getSize(M, PageChoice::FewestBytes),
              getSize(M, PageChoice::FewestBytesOfFullPages));
    EXPECT_LE(getSize(M, PageChoice::FewestBytesOfFullPages),
              getSize(M, PageChoice::MostEntries));
  }
}

TEST(MachOUnwindInfo, Personalities) {
  Model M;
  for (unsigned I = 0; I != 4; ++I)
    M.Entries.push_back({Base + 0x4000 + I * 16, ModeFrame,
                         Base + 0x8000 + I * 8, Base + 0x9000 + I * 32});
  M.End = Base + 0x4040;
  EXPECT_THAT_EXPECTED(MachOUnwindInfo::build(M.Entries, M.End, Base),
                       FailedWithMessage(HasSubstr("personality")));
  M.Entries.pop_back();
  checkBuild(M);
  // A personality routine without an exception table.
  M.Entries[1].LSDA = 0;
  checkBuild(M);
}

TEST(MachOUnwindInfo, AddressesThatCannotBeDescribed) {
  auto failure = [](const Model &M) {
    Expected<std::string> Table =
        MachOUnwindInfo::build(M.Entries, M.End, Base);
    if (Table)
      return std::string("<accepted>");
    return toString(Table.takeError());
  };
  Model Good;
  Good.Entries.push_back(
      {Base + 0x4000, ModeFrame, Base + 0x8000, Base + 0x9000});
  Good.End = Base + 0x4010;
  EXPECT_EQ(failure(Good), "<accepted>");

  Model M = Good;
  M.Entries[0].Address = Base - 4;
  EXPECT_THAT(failure(M), HasSubstr("cannot be described"));
  M = Good;
  M.Entries[0].LSDA = Base + (uint64_t(1) << 32);
  EXPECT_THAT(failure(M), HasSubstr("cannot be described"));
  M = Good;
  M.Entries[0].Personality = Base + (uint64_t(1) << 32);
  EXPECT_THAT(failure(M), HasSubstr("cannot be described"));
  // The offset of a personality routine is a signed number, of which the
  // writer takes the positive half.
  M = Good;
  M.Entries[0].Personality = Base - 8;
  EXPECT_THAT(failure(M), HasSubstr("cannot be described"));
  M = Good;
  M.Entries[0].Personality = Base + (uint64_t(1) << 31);
  EXPECT_THAT(failure(M), HasSubstr("cannot be described"));
  M = Good;
  M.Entries[0].Personality = Base + 0x7FFFFFF8;
  EXPECT_EQ(failure(M), "<accepted>");
  M = Good;
  M.End = Base + (uint64_t(1) << 32);
  EXPECT_THAT(failure(M), HasSubstr("cannot be described"));
  // The last address that fits.
  M = Good;
  M.Entries[0].Address = Base + 0xFFFFFFF0;
  M.End = Base + 0xFFFFFFFF;
  EXPECT_EQ(failure(M), "<accepted>");
}

// A range that ends before it starts is not a table. The writer has to
// reject it: the unwinder would find nothing for the last entries.
TEST(MachOUnwindInfo, EndBeforeLastEntry) {
  Model M;
  M.Entries.push_back({Base + 0x4000, ModeFrame, 0, 0});
  M.Entries.push_back({Base + 0x4010, ModeFrameless, 0, 0});
  M.End = Base + 0x4008;
  EXPECT_THAT_EXPECTED(MachOUnwindInfo::build(M.Entries, M.End, Base),
                       Failed());
  M.End = Base + 0x4010;
  EXPECT_THAT_EXPECTED(MachOUnwindInfo::build(M.Entries, M.End, Base),
                       Failed());
}

// ld64.lld can end the table at the start of the last function that it
// describes. The unwinder does not get to the entry of that function.
TEST(MachOUnwindInfo, EndAtLastEntry) {
  Model M;
  M.Entries.push_back({Base + 0x4000, ModeFrame, 0, 0});
  M.Entries.push_back({Base + 0x4010, ModeFrameless, 0, 0});
  M.Entries.push_back({Base + 0x4020, ModeFrame, 0, 0});
  M.End = Base + 0x4030;
  std::string Table = buildOrDie(M);
  const uint32_t IndexOffset = read32le(&Table[20]);
  const uint32_t IndexCount = read32le(&Table[24]);
  ASSERT_EQ(IndexCount, 2u);
  set32(Table, IndexOffset + (IndexCount - 1) * 12, 0x4020);
  MachOUnwindInfo Info;
  ASSERT_THAT_ERROR(Info.parse(Table, Base), Succeeded());
  ASSERT_EQ(Info.entries().size(), 2u);
  EXPECT_EQ(Info.entries().back().Address, Base + 0x4010);
}

// Two entries for one address: the unwinder finds one of them, which one
// depends on the position in the page.
TEST(MachOUnwindInfo, DuplicateAddress) {
  Model M;
  M.Entries.push_back({Base + 0x4000, ModeFrame, 0, 0});
  M.Entries.push_back({Base + 0x4000, ModeFrameless, 0, 0});
  M.End = Base + 0x4010;
  EXPECT_THAT_EXPECTED(MachOUnwindInfo::build(M.Entries, M.End, Base),
                       Failed());
}

TEST(MachOUnwindInfo, LinkedImages) {
  // Tables written by Apple's ld and by ld64.lld: the reader has to agree
  // with the unwinder for every instruction of __TEXT, and so does a table
  // built from what the reader returns.
  for (StringRef Name :
       {"apple-ld-arm64-exe.yaml", "apple-ld-arm64-exe-dyld-info.yaml",
        "lld-arm64-exe.yaml", "lld-arm64-dylib.yaml"}) {
    SCOPED_TRACE(Name);
    std::unique_ptr<TestImage> Image = loadFixture(Name);
    ASSERT_TRUE(Image);
    const MachO::section_64 *Section =
        Image->findSection("__TEXT", "__unwind_info");
    ASSERT_TRUE(Section);
    const uint64_t ImageBase = Image->imageBase();
    ASSERT_EQ(ImageBase, Image->header().filetype == MachO::MH_EXECUTE
                             ? Base
                             : uint64_t(0));
    const StringRef Bytes =
        Image->data().substr(Section->offset, Section->size);
    MachOUnwindInfo Info;
    ASSERT_THAT_ERROR(Info.parse(Bytes, Base), Succeeded());
    EXPECT_FALSE(Info.entries().empty());

    Model M{Info.entries(), Info.getEndAddress()};
    Expected<std::string> Rebuilt =
        MachOUnwindInfo::build(M.Entries, M.End, Base);
    ASSERT_THAT_EXPECTED(Rebuilt, Succeeded());
    const Memory Old(Bytes);
    const Memory New(*Rebuilt);
    const MachO::section_64 *Text = Image->findSection("__TEXT", "__text");
    ASSERT_TRUE(Text);
    const uint64_t TextBegin = Base + (Text->addr - ImageBase);
    size_t NumFound = 0;
    for (uint64_t PC = TextBegin - 64; PC < TextBegin + Text->size + 64;
         PC += 4) {
      const std::optional<Found> FromOld = unwinderLookup(Old, PC);
      NumFound += FromOld.has_value();
      ASSERT_EQ(str(FromOld), str(expectedLookup(M, PC))) << utohexstr(PC);
      ASSERT_EQ(str(FromOld), str(unwinderLookup(New, PC))) << utohexstr(PC);
    }
    EXPECT_GT(NumFound, 0u);
    EXPECT_FALSE(Old.BadRead);
    EXPECT_FALSE(New.BadRead);
  }
}

TEST(MachOUnwindInfo, ParseRejects) {
  Model M;
  for (unsigned I = 0; I != 600; ++I) {
    CompactUnwindEntry E;
    E.Address = Base + 0x4000 + I * 16;
    // Unique encodings in the first half: a regular page. Few in the second:
    // a compressed page.
    E.Encoding = I < 300 ? ModeFrameless | (I << 12) : ModeFrame | (I % 3);
    if (I % 7 == 0) {
      E.LSDA = Base + 0x100000 + I * 8;
      E.Personality = Base + 0x8000;
    }
    M.Entries.push_back(E);
  }
  M.End = Base + 0x4000 + 600 * 16;
  const std::string Good = buildOrDie(M);
  ASSERT_EQ(parseFailure(Good), "<accepted>");
  const uint32_t CommonCount = read32le(&Good[8]);
  const uint32_t IndexOffset = read32le(&Good[20]);
  const uint32_t IndexCount = read32le(&Good[24]);
  ASSERT_GE(IndexCount, 3u);
  ASSERT_GE(CommonCount, 1u);
  // The kinds of the pages this test relies on.
  uint32_t Regular = 0, Compressed = 0;
  for (uint32_t I = 0; I + 1 < IndexCount; ++I) {
    const uint32_t Page = read32le(&Good[IndexOffset + I * 12 + 4]);
    (read32le(&Good[Page]) == RegularPage ? Regular : Compressed) = Page;
  }
  ASSERT_NE(Regular, 0u);
  ASSERT_NE(Compressed, 0u);

  EXPECT_THAT(parseFailure(""), HasSubstr("too small"));
  EXPECT_THAT(parseFailure(StringRef(Good).take_front(27)),
              HasSubstr("too small"));
  auto mutated = [&](size_t Offset, uint32_t Value, bool Is16 = false) {
    std::string Bad = Good;
    if (Is16)
      set16(Bad, Offset, Value);
    else
      set32(Bad, Offset, Value);
    return parseFailure(Bad);
  };
  const uint32_t Size = Good.size();
  EXPECT_THAT(mutated(0, 2), HasSubstr("version"));
  // Arrays of the header.
  EXPECT_THAT(mutated(4, Size), HasSubstr("out of bounds"));
  EXPECT_THAT(mutated(8, 0x40000000), HasSubstr("out of bounds"));
  EXPECT_THAT(mutated(8, 0xFFFFFFFF), HasSubstr("out of bounds"));
  EXPECT_THAT(mutated(12, 0xFFFFFFFC), HasSubstr("out of bounds"));
  EXPECT_THAT(mutated(16, 0x40000001), HasSubstr("out of bounds"));
  EXPECT_THAT(mutated(20, Size - 4), HasSubstr("out of bounds"));
  EXPECT_THAT(mutated(24, 0x15555556), HasSubstr("out of bounds"));
  // A personality index without a personality.
  EXPECT_THAT(mutated(16, 0), HasSubstr("personality"));
  // Pages.
  EXPECT_THAT(mutated(IndexOffset + 4, Size - 4), HasSubstr("out of bounds"));
  EXPECT_THAT(mutated(IndexOffset + 4, 0xFFFFFFF8), HasSubstr("out of bounds"));
  EXPECT_THAT(mutated(Regular, 4), HasSubstr("page kind"));
  EXPECT_THAT(mutated(Regular + 6, 0xFFFF, true), HasSubstr("out of bounds"));
  EXPECT_THAT(mutated(Regular + 4, 0xFFFF, true), HasSubstr("out of bounds"));
  EXPECT_THAT(mutated(Compressed + 6, 0xFFFF, true),
              HasSubstr("out of bounds"));
  EXPECT_THAT(mutated(Compressed + 8, 0xFFFF, true),
              HasSubstr("out of bounds"));
  EXPECT_THAT(mutated(Compressed + 10, 0xFFFF, true),
              HasSubstr("out of bounds"));
  EXPECT_THAT(mutated(Compressed + 12, 0xFF000000),
              HasSubstr("encoding index"));
  // The LSDA index.
  EXPECT_THAT(mutated(IndexOffset + 8, Size), HasSubstr("LSDA"));
  EXPECT_THAT(mutated(IndexOffset + 12 + 8, Size + 8), HasSubstr("LSDA"));
  EXPECT_THAT(mutated(IndexOffset + (IndexCount - 1) * 12 + 8,
                      read32le(&Good[IndexOffset + 8])),
              HasSubstr("LSDA"));
}

TEST(MachOUnwindInfo, ParseTruncated) {
  const std::string Good =
      buildOrDie(randomModel({400, 300, 100, 2, 200, 5, 64}, 11));
  ASSERT_FALSE(Good.empty());
  GuardedBuffer Buffer(Good.size());
  size_t NumAccepted = 0;
  for (size_t Size = 0; Size <= Good.size(); ++Size) {
    MachOUnwindInfo Info;
    Error E = Info.parse(Buffer.place(StringRef(Good).take_front(Size)), Base);
    NumAccepted += !E;
    consumeError(std::move(E));
  }
  // Only the complete table has all of its pages.
  EXPECT_EQ(NumAccepted, 1u);
}

TEST(MachOUnwindInfo, ParseMutated) {
  // Whatever the bytes are, the reader returns an error or a table; it does
  // not read outside of the section (a crash here: the buffer ends at a page
  // without access), and the entries that it accepts are in address
  // order, at or after the base, and without the bits that the
  // writer derives.
  std::vector<std::string> Seeds;
  Seeds.push_back(buildOrDie(randomModel({40, 3, 0, 1, 200, 0, 16}, 1)));
  Seeds.push_back(buildOrDie(randomModel({3000, 300, 100, 3, 200, 5, 64}, 2)));
  Seeds.push_back(buildOrDie(randomModel({1500, 1, 1000, 1, 50, 0, 64}, 3)));
  for (StringRef Name : {"apple-ld-arm64-exe.yaml", "lld-arm64-exe.yaml"}) {
    std::unique_ptr<TestImage> Image = loadFixture(Name);
    ASSERT_TRUE(Image);
    const MachO::section_64 *Section =
        Image->findSection("__TEXT", "__unwind_info");
    ASSERT_TRUE(Section);
    Seeds.push_back(Image->data().substr(Section->offset, Section->size).str());
  }

  const uint64_t Iterations = 300;
  std::mt19937_64 Rng(42);
  auto below = [&](uint64_t N) { return Rng() % N; };
  size_t NumAccepted = 0, NumRejected = 0;
  for (const std::string &Seed : Seeds) {
    ASSERT_GE(Seed.size(), 28u);
    // The controls: the table as it is, and with another version.
    ASSERT_EQ(parseFailure(Seed), "<accepted>");
    EXPECT_THAT(parseFailure("\2" + Seed.substr(1)), HasSubstr("version"));
    GuardedBuffer Buffer(Seed.size() + 64);
    const uint32_t Interesting[] = {0,
                                    1,
                                    2,
                                    3,
                                    4,
                                    8,
                                    12,
                                    0x7F,
                                    0x80,
                                    0xFF,
                                    0x100,
                                    0xFFF,
                                    0x1000,
                                    0xFFFF,
                                    0x10000,
                                    0xFFFFFF,
                                    0x1000000,
                                    0x7FFFFFFF,
                                    0x80000000,
                                    0xFFFFFFF0,
                                    0xFFFFFFFC,
                                    0xFFFFFFFF,
                                    uint32_t(Seed.size()),
                                    uint32_t(Seed.size() - 1),
                                    uint32_t(Seed.size() - 4),
                                    uint32_t(Seed.size() + 1),
                                    uint32_t(Seed.size() / 12),
                                    uint32_t(Seed.size() / 8),
                                    uint32_t(Seed.size() / 4)};
    for (uint64_t Iteration = 0; Iteration != Iterations; ++Iteration) {
      std::string Bytes = Seed;
      const unsigned NumMutations = 1 + below(3);
      for (unsigned I = 0; I != NumMutations; ++I) {
        // Most of the structure is in the header and in the index.
        const size_t Limit =
            below(2) ? std::min<size_t>(Bytes.size(), 256) : Bytes.size();
        switch (below(5)) {
        case 0:
          Bytes[below(Limit)] ^= char(1 << below(8));
          break;
        case 1:
          write32le(&Bytes[below(Limit - 3) & ~size_t(3)],
                    Interesting[below(std::size(Interesting))]);
          break;
        case 2:
          write16le(&Bytes[below(Limit - 1) & ~size_t(1)],
                    uint16_t(Interesting[below(std::size(Interesting))]));
          break;
        case 3:
          write32le(&Bytes[below(Limit - 3) & ~size_t(3)], uint32_t(Rng()));
          break;
        case 4:
          Bytes.resize(below(Bytes.size() + 1));
          if (Bytes.size() < 4)
            Bytes.resize(4);
          break;
        }
      }
      MachOUnwindInfo Info;
      if (Error E = Info.parse(Buffer.place(Bytes), Base)) {
        consumeError(std::move(E));
        ++NumRejected;
        continue;
      }
      ++NumAccepted;
      ASSERT_TRUE(llvm::is_sorted(Info.entries()));
      for (const CompactUnwindEntry &E : Info.entries()) {
        ASSERT_EQ(E.Encoding & FlagBits, 0u);
        ASSERT_GE(E.Address, Base);
      }
    }
  }
  EXPECT_GE(NumAccepted, Iterations / 10);
  EXPECT_GE(NumRejected, Iterations / 10);
}

// For a table that the reader accepts, the unwinder and getEntryFor() have to
// agree on the first two instructions of every function of the table that
// was changed: BOLT copies the entries the reader returns into the
// table of the output. The reader rejects a table that the unwinder reads in
// another way than as a list of entries: an index or a page that is not in
// address order, an exception table outside of the range of its page, an index
// that does not end with an entry without a page.
TEST(MachOUnwindInfo, AcceptedTablesMeanTheSame) {
  const Model M = randomModel({400, 200, 100, 3, 300, 5, 64}, 2);
  const std::string Seed = buildOrDie(M);
  ASSERT_GE(Seed.size(), 28u);
  // A control that the reader has to reject: the unwinder does not read the
  // page of the entry that ends the index.
  std::string Rejected = Seed;
  const uint32_t Index = read32le(&Seed[20]);
  set32(Rejected, Index + (read32le(&Seed[24]) - 1) * 12 + 4,
        read32le(&Seed[Index + 4]));
  EXPECT_NE(parseFailure(Rejected), "<accepted>");

  const uint64_t Iterations = 1000;
  std::mt19937_64 Rng(43);
  auto below = [&](uint64_t N) { return Rng() % N; };
  size_t NumAccepted = 0, NumChanged = 0, NumDifferent = 0;
  std::string FirstDifference;
  // The first table is a control that the reader accepts: that of M.
  for (uint64_t Iteration = 0; Iteration <= Iterations; ++Iteration) {
    std::string Bytes = Seed;
    if (Iteration && below(2))
      Bytes[below(Bytes.size())] ^= char(1 << below(8));
    else if (Iteration)
      write32le(&Bytes[below(Bytes.size() - 3) & ~size_t(3)],
                uint32_t(Rng()) >> below(32));
    MachOUnwindInfo Info;
    if (Error E = Info.parse(Bytes, Base)) {
      // Iteration zero is the unmodified input, not a random mutation.
      ASSERT_NE(Iteration, 0u) << toString(std::move(E));
      consumeError(std::move(E));
      continue;
    }
    ++NumAccepted;
    const Memory Mem(Bytes);
    const Model Read{Info.entries(), Info.getEndAddress()};
    NumChanged += !sameEntries(Read.Entries, M.Entries);
    bool Different = false;
    for (const CompactUnwindEntry &E : M.Entries) {
      for (uint64_t PC : {E.Address, E.Address + 4}) {
        const std::optional<Found> U = unwinderLookup(Mem, PC);
        const std::optional<Found> R = expectedLookup(Read, PC);
        // Compare what BOLT uses: the encoding, the exception table and the
        // personality.
        const bool Same =
            U.has_value() == R.has_value() &&
            (!U || (U->Encoding == R->Encoding && U->LSDA == R->LSDA &&
                    U->Personality == R->Personality));
        if (!Same && !Different && FirstDifference.empty())
          FirstDifference = "pc 0x" + utohexstr(PC) + ": unwinder " + str(U) +
                            ", reader " + str(R);
        Different |= !Same;
      }
    }
    NumDifferent += Different;
  }
  EXPECT_GE(NumAccepted, Iterations / 10);
  EXPECT_GE(NumChanged, Iterations / 10);
  EXPECT_EQ(NumDifferent, 0u)
      << NumDifferent << " of " << NumAccepted
      << " accepted mutations mean something else to the unwinder; first: "
      << FirstDifference;
}

// An entry with UNWIND_IS_NOT_FUNCTION_START continues the function of the
// entry before it: libunwind (since LLVM 22) walks back in the page to
// the entry without the bit, reports that as the start of the function and
// looks up the exception table under it; it asserts that a page does not
// start with such an entry. The reader and the writer reject the bit, which
// no linker is known to set.
TEST(MachOUnwindInfo, NotFunctionStart) {
  Model M;
  for (unsigned I = 0; I != 8; ++I)
    M.Entries.push_back({Base + 0x4000 + I * 16, ModeFrame, 0, 0});
  M.End = Base + 0x4000 + 8 * 16;
  std::string Table = buildOrDie(M);

  M.Entries[3].Encoding |= IsNotFunctionStart;
  EXPECT_THAT_EXPECTED(MachOUnwindInfo::build(M.Entries, M.End, Base),
                       FailedWithMessage(HasSubstr("part of a function")));

  // The entries have the first encoding of the list of the table.
  const uint32_t CommonOffset = read32le(&Table[4]);
  ASSERT_EQ(read32le(&Table[8]), 1u);
  write32le(&Table[CommonOffset], ModeFrame | IsNotFunctionStart);
  MachOUnwindInfo Info;
  EXPECT_THAT_ERROR(Info.parse(Table, Base),
                    FailedWithMessage(HasSubstr("part of a function")));
}

// The mode that sends the unwinder to __eh_frame has another number on each
// architecture; the other bits of an encoding do not take part.
TEST(MachOUnwindInfo, DwarfEncoding) {
  constexpr uint32_t X86_64ModeDwarf = 0x04000000;
  EXPECT_TRUE(MachOUnwindInfo::isDwarfEncoding(ModeDwarf, /*IsAArch64=*/true));
  EXPECT_TRUE(MachOUnwindInfo::isDwarfEncoding(ModeDwarf | 0x00123456,
                                               /*IsAArch64=*/true));
  EXPECT_FALSE(MachOUnwindInfo::isDwarfEncoding(ModeFrame, /*IsAArch64=*/true));
  EXPECT_FALSE(
      MachOUnwindInfo::isDwarfEncoding(ModeFrameless, /*IsAArch64=*/true));
  EXPECT_TRUE(
      MachOUnwindInfo::isDwarfEncoding(X86_64ModeDwarf, /*IsAArch64=*/false));
  EXPECT_FALSE(
      MachOUnwindInfo::isDwarfEncoding(ModeDwarf, /*IsAArch64=*/false));
}
