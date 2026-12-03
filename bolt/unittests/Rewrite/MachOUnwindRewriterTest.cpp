//===- bolt/unittests/Rewrite/MachOUnwindRewriterTest.cpp -----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Tests of what MachOUnwindRewriter decides from the unwind information of an
// image: the personality routines that are known and the ones that the unwind
// table can name, and the functions that the table has room for. The images are
// code and data at chosen addresses, not Mach-O files.
//
//===----------------------------------------------------------------------===//

#include "bolt/Rewrite/MachOUnwindRewriter.h"
#include "AArch64TestImage.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryFunction.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/Support/Error.h"
#include "gtest/gtest.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

using namespace llvm;
using namespace llvm::bolt;

namespace {

constexpr uint64_t ImageBase = 0x100000000;
constexpr uint64_t TextAddress = ImageBase + 0x4000;
constexpr uint64_t TablesAddress = ImageBase + 0x9000;
constexpr uint64_t UnwindInfoAddress = ImageBase + 0xa000;
constexpr uint64_t GotAddress = ImageBase + 0xc000;

/// Compact encodings: a frame record.
constexpr uint32_t ModeFrame = 0x04000000;

/// Add a section of read-only data to \p Image.
void addData(AArch64TestImage &Image, StringRef Name, uint64_t Address,
             StringRef Bytes) {
  Image.addSection(Name, Address, AArch64TestImage::SectionKind::Constants)
      .Bytes = Bytes.str();
}

/// An image with functions of five instructions at TextAddress, 64 bytes
/// apart, exception tables, and pointers to personality routines.
class UnwindImage {
public:
  /// \p Entries is the unwind table of the input, which ends at
  /// \p TableEnd or after the last function, \p Tables the contents of the
  /// section of the exception tables.
  explicit UnwindImage(ArrayRef<CompactUnwindEntry> Entries = {},
                       StringRef Tables = "", unsigned NumFunctions = 8,
                       std::optional<uint64_t> TableEnd = std::nullopt) {
    AArch64TestImage::Section &Text =
        Image.addSection("__TEXT,__text", TextAddress);
    for (unsigned I = 0; I < NumFunctions; ++I) {
      const uint64_t Address = getAddress(I);
      Text.emit({0xa9bf7bfd, 0x910003fd, a64::bl(Address + 8, Address),
                 0xa8c17bfd, a64::ret()});
      while (Text.here() < getAddress(I + 1))
        Text.emit(a64::brk(1));
    }
    addData(Image, "__DATA,__got", GotAddress,
            std::string(8 * std::max(8u, NumFunctions), '\0'));
    if (!Tables.empty())
      addData(Image, "__TEXT,__gcc_except_tab", TablesAddress, Tables);
    if (!Entries.empty()) {
      Expected<std::string> Table = MachOUnwindInfo::build(
          Entries, TableEnd.value_or(getAddress(NumFunctions)), ImageBase);
      EXPECT_TRUE(static_cast<bool>(Table));
      if (Table)
        addData(Image, "__TEXT,__unwind_info", UnwindInfoAddress, *Table);
      else
        consumeError(Table.takeError());
    }
    if (!Image.create())
      return;
    for (unsigned I = 0; I < NumFunctions; ++I) {
      Functions.push_back(
          &Image.addFunction("function" + utostr(I), getAddress(I), 5));
      Functions.back()->setMaxSize(64);
    }
    if (Error E = Unwind.read(Image.getBC(), ImageBase)) {
      ADD_FAILURE() << toString(std::move(E));
      return;
    }
    IsValid = true;
  }

  static uint64_t getAddress(unsigned I) { return TextAddress + 64 * I; }

  /// Give the function \p I an unwind description.
  void setEntry(unsigned I, uint32_t Encoding, uint64_t Personality = 0,
                uint64_t LSDA = 0) {
    Unwind.setFunctionEntry(*Functions[I],
                            {getAddress(I), Encoding, Personality, LSDA});
  }

  AArch64TestImage Image;
  std::vector<BinaryFunction *> Functions;
  MachOUnwindRewriter Unwind;
  /// True if the image was created and its unwind information read.
  bool IsValid = false;
};

/// Pointers to personality routines.
constexpr uint64_t P1 = GotAddress, P2 = GotAddress + 8, P3 = GotAddress + 16;

/// An exception table of 16 bytes without types whose call sites are
/// \p Records: start, length, landing pad and action of each one. The table
/// of the call sites ends \p Cut bytes before the end of the last one.
std::string makeTable(std::vector<std::array<uint8_t, 4>> Records,
                      uint8_t LPStartEncoding = dwarf::DW_EH_PE_omit,
                      unsigned Cut = 0) {
  std::string Table;
  Table += char(LPStartEncoding);
  if (LPStartEncoding != dwarf::DW_EH_PE_omit)
    Table.append(4, '\0');
  Table += char(dwarf::DW_EH_PE_omit);
  Table += char(dwarf::DW_EH_PE_uleb128);
  Table += char(4 * Records.size() - Cut);
  for (const std::array<uint8_t, 4> &Record : Records)
    Table.append(reinterpret_cast<const char *>(Record.data()), 4);
  Table.resize(16, '\0');
  return Table;
}

/// An exception table with one call site in \p Encoding, which has 2 or 4
/// bytes, with a landing pad.
std::string makeFixedSizeTable(uint8_t Encoding) {
  const unsigned Size = Encoding == dwarf::DW_EH_PE_udata2 ? 2 : 4;
  std::string Table;
  Table += char(dwarf::DW_EH_PE_omit);
  Table += char(dwarf::DW_EH_PE_omit);
  Table += char(Encoding);
  Table += char(3 * Size + 1);
  for (const uint8_t Value : {8, 4, 16}) {
    Table += char(Value);
    Table.append(Size - 1, '\0');
  }
  Table += '\0';
  Table.resize(32, '\0');
  return Table;
}

DenseSet<uint64_t> setOf(std::initializer_list<uint64_t> Values) {
  return DenseSet<uint64_t>(Values);
}

TEST(MachOUnwindRewriter, KnownPersonalities) {
  enum : uint64_t {
    WithPad = TablesAddress,
    WithoutPad = WithPad + 16,
    AtEnd = WithoutPad + 16,
    AfterInstructions = AtEnd + 16,
    AfterEnd = AfterInstructions + 16,
    TooLong = AfterEnd + 16,
    PadAfterEnd = TooLong + 16,
    Unordered = PadAfterEnd + 16,
    CutOff = Unordered + 16,
    WithBase = CutOff + 16,
    UnreadableBase = WithBase + 16,
    FourBytes = UnreadableBase + 16,
    TwoBytes = FourBytes + 32,
    NoSection = ImageBase + 0x20000,
  };
  const uint8_t Omit = dwarf::DW_EH_PE_omit;
  const std::string Tables =
      makeTable({{8, 4, 16, 0}}) + makeTable({{8, 4, 0, 0}}) +
      makeTable({{8, 4, 16, 0}, {60, 4, 0, 0}}) +
      makeTable({{8, 4, 16, 0}, {24, 4, 0, 0}}) +
      makeTable({{8, 4, 16, 0}, {60, 8, 0, 0}}) + makeTable({{8, 100, 16, 0}}) +
      makeTable({{8, 4, 64, 0}}) + makeTable({{8, 8, 16, 0}, {12, 4, 0, 0}}) +
      makeTable({{8, 4, 16, 0}, {12, 4, 0, 0}}, Omit, /*Cut=*/2) +
      makeTable({{8, 4, 16, 0}}, dwarf::DW_EH_PE_udata4) +
      makeTable({{8, 4, 16, 0}},
                dwarf::DW_EH_PE_textrel | dwarf::DW_EH_PE_udata4) +
      makeFixedSizeTable(dwarf::DW_EH_PE_udata4) +
      makeFixedSizeTable(dwarf::DW_EH_PE_udata2);
  UnwindImage Image({}, Tables);
  ASSERT_TRUE(Image.IsValid);

  // A function without a table does not make its routine one to check.
  Image.setEntry(0, ModeFrame, P1);
  EXPECT_TRUE(Image.Unwind.getPersonalitiesWithTables().empty());
  EXPECT_TRUE(Image.Unwind.findUnknownPersonalities({}).empty());

  // A routine of a language runtime is known by its name, whatever its
  // tables are.
  Image.setEntry(1, ModeFrame, P1, WithBase);
  EXPECT_EQ(Image.Unwind.getPersonalitiesWithTables(), setOf({P1}));
  EXPECT_EQ(Image.Unwind.findUnknownPersonalities({}), setOf({P1}));
  for (const char *Name : {"___gxx_personality_v0", "___objc_personality_v0",
                           "___gcc_personality_v0", "_rust_eh_personality"}) {
    DenseMap<uint64_t, StringRef> Names;
    Names[P1] = Name;
    EXPECT_TRUE(Image.Unwind.findUnknownPersonalities(Names).empty()) << Name;
  }
  DenseMap<uint64_t, StringRef> Names;
  Names[P1] = "_other_personality";
  EXPECT_EQ(Image.Unwind.findUnknownPersonalities(Names), setOf({P1}));
  Names[P1] = "___gxx_personality_v0";

  // Another routine is known if all of its tables have the call sites of
  // the C++ runtime and one of them has a landing pad. A function of the
  // routine that has no table does not change that.
  Image.setEntry(2, ModeFrame, P2, WithoutPad);
  EXPECT_EQ(Image.Unwind.getPersonalitiesWithTables(), setOf({P1, P2}));
  EXPECT_EQ(Image.Unwind.findUnknownPersonalities(Names), setOf({P2}));
  Image.setEntry(3, ModeFrame, P2, WithPad);
  EXPECT_TRUE(Image.Unwind.findUnknownPersonalities(Names).empty());
  Names[P2] = "_other_personality";
  EXPECT_TRUE(Image.Unwind.findUnknownPersonalities(Names).empty());
  Image.setEntry(6, ModeFrame, P2);
  EXPECT_TRUE(Image.Unwind.findUnknownPersonalities(Names).empty());
  // Nor does a table that no routine reads.
  Image.setEntry(7, ModeFrame, 0, WithBase);
  EXPECT_EQ(Image.Unwind.getPersonalitiesWithTables(), setOf({P1, P2}));
  EXPECT_TRUE(Image.Unwind.findUnknownPersonalities(Names).empty());

  // Call sites of the C++ runtime: in the function, to which the bytes up
  // to the next function belong, with values of four bytes or of a variable
  // length.
  for (const uint64_t Table : {AtEnd, AfterInstructions, FourBytes}) {
    Image.setEntry(4, ModeFrame, P2, Table);
    EXPECT_TRUE(Image.Unwind.findUnknownPersonalities(Names).empty())
        << "table at offset " << Table - TablesAddress;
  }
  // Not those of the C++ runtime: a call site or a landing pad after
  // the end of the function, call sites that are not in address
  // order, a table of call sites that ends inside one, a base of the
  // landing pads, also one that cannot be read, values of two bytes, and a
  // table that is not in a section.
  for (const uint64_t Table :
       {AfterEnd, TooLong, PadAfterEnd, Unordered, CutOff, WithBase,
        UnreadableBase, TwoBytes, NoSection}) {
    Image.setEntry(4, ModeFrame, P2, Table);
    EXPECT_EQ(Image.Unwind.findUnknownPersonalities(Names), setOf({P2}))
        << "table at offset " << Table - TablesAddress;
  }

  // The tables of one routine do not count for another one.
  Image.setEntry(5, ModeFrame, P3, WithPad);
  EXPECT_EQ(Image.Unwind.findUnknownPersonalities(Names), setOf({P2}));
  Image.Unwind.forgetFunction(*Image.Functions[4]);
  EXPECT_TRUE(Image.Unwind.findUnknownPersonalities(Names).empty());
}

/// The address of the new code.
constexpr uint64_t NewSegmentAddress = ImageBase + 0x100000;

using TableBudget = MachOUnwindRewriter::TableBudget;
using Indices = std::vector<unsigned>;

/// An image whose functions have their instructions and blocks, as they do
/// when the passes run, and are emitted in the order \p Order.
class BudgetImage : public UnwindImage {
public:
  /// The functions \p WithoutBlocks are not disassembled.
  explicit BudgetImage(ArrayRef<unsigned> Order,
                       ArrayRef<unsigned> WithoutBlocks = {},
                       unsigned NumFunctions = 8,
                       ArrayRef<CompactUnwindEntry> Entries = {})
      : UnwindImage(Entries, "", NumFunctions) {
    if (!IsValid)
      return;
    BinaryFunctionListType Output;
    for (unsigned I = 0; I < Functions.size(); ++I) {
      if (is_contained(WithoutBlocks, I))
        continue;
      cantFail(Functions[I]->disassemble());
      cantFail(Functions[I]->buildCFG(/*AllocatorId=*/0));
    }
    for (const unsigned I : Order)
      Output.push_back(Functions[I]);
    Image.getBC().updateOutputBinaryFunctions(std::move(Output));
  }

  Indices getIndices(ArrayRef<const BinaryFunction *> List) {
    Indices Result;
    for (const BinaryFunction *Function : List)
      Result.push_back(llvm::find(Functions, Function) - Functions.begin());
    return Result;
  }

  /// Return the size that a budget for new code at \p Segment has for the
  /// functions \p Emitted: the size of the unwind table for code of the
  /// sizes of the functions, one after the other after the code of the
  /// input, and 16 bytes for every 16 MB of code.
  uint64_t getExpectedSize(ArrayRef<unsigned> Emitted,
                           uint64_t Segment = NewSegmentAddress) {
    const uint64_t Start =
        std::max(Segment, Unwind.getInputTable().getEndAddress());
    std::vector<MachOUnwindRewriter::UnwindRange> Ranges;
    uint64_t Address = Start;
    for (const unsigned I : Emitted) {
      CompactUnwindEntry Entry =
          Unwind.getFunctionEntries().lookup(Functions[I]);
      if (Entry.LSDA)
        Entry.LSDA = Address;
      const uint64_t End = Address + Functions[I]->getSize();
      Ranges.push_back({Address, End, Entry});
      Address = End;
    }
    Expected<std::string> Table = Unwind.buildUnwindInfo(std::move(Ranges));
    if (!Table) {
      ADD_FAILURE() << toString(Table.takeError());
      return 0;
    }
    return Table->size() + 16 * ((Address - Start) >> 24);
  }
};

TEST(MachOUnwindRewriter, BudgetCandidates) {
  // A candidate is emitted and has unwind information. The ones that
  // execute most come first, in the order of the output for the same count.
  BudgetImage Image({0, 1, 2, 3, 4, 5});
  ASSERT_TRUE(Image.IsValid);
  Image.setEntry(0, ModeFrame);
  Image.setEntry(1, 0);
  Image.setEntry(2, ModeFrame | 1);
  Image.setEntry(3, ModeFrame | 2);
  Image.setEntry(4, ModeFrame | 3);
  Image.setEntry(6, ModeFrame | 4);
  Image.Functions[0]->setExecutionCount(5);
  Image.Functions[2]->setExecutionCount(9);
  Image.Functions[3]->setExecutionCount(5);
  Image.Functions[4]->setExecutionCount(20);
  Image.Functions[4]->setIgnored();
  Image.Functions[6]->setExecutionCount(30);
  TableBudget Budget(Image.Unwind, NewSegmentAddress);
  EXPECT_EQ(Budget.getNumFunctions(), 3u);
  EXPECT_EQ(Image.getIndices(Budget.getFunctions()), Indices({2, 0, 3}));
}

TEST(MachOUnwindRewriter, BudgetCandidatesOfManyFunctions) {
  // Forty functions that execute equally often stay in the order of the
  // output.
  Indices Order;
  for (unsigned I = 0; I < 40; ++I)
    Order.push_back(I * 7 % 40);
  BudgetImage Image(Order, {}, 40);
  ASSERT_TRUE(Image.IsValid);
  for (unsigned I = 0; I < 40; ++I)
    Image.setEntry(I, ModeFrame | 1);
  TableBudget Budget(Image.Unwind, NewSegmentAddress);
  EXPECT_EQ(Image.getIndices(Budget.getFunctions()), Order);
}

TEST(MachOUnwindRewriter, BudgetSizes) {
  BudgetImage Image({0, 1, 2, 3, 4, 5, 6, 7});
  ASSERT_TRUE(Image.IsValid);
  // Every function is unwound in its own way, so that every one of them
  // needs an entry. The function 7 has no unwind information: its new code
  // is emitted whichever functions the table has room for.
  for (unsigned I = 0; I < 7; ++I) {
    Image.setEntry(I, ModeFrame | (I + 1));
    Image.Functions[I]->setExecutionCount(100 - I);
  }
  Image.setEntry(7, 0);
  TableBudget Budget(Image.Unwind, NewSegmentAddress);
  ASSERT_EQ(Budget.getNumFunctions(), 7u);
  std::vector<uint64_t> Sizes;
  for (unsigned N = 0; N <= 7; ++N) {
    Indices Emitted;
    for (unsigned I = 0; I < N; ++I)
      Emitted.push_back(I);
    Emitted.push_back(7);
    Sizes.push_back(Budget.getSize(N));
    EXPECT_EQ(Sizes[N], Image.getExpectedSize(Emitted)) << N;
  }
  for (unsigned N = 0; N < 7; ++N)
    EXPECT_LT(Sizes[N], Sizes[N + 1]) << N;

  // As many functions as have room, starting with the ones that execute
  // most. The table has no room for all of them.
  for (unsigned N = 0; N < 7; ++N) {
    EXPECT_EQ(Budget.fit(Sizes[N]), N);
    EXPECT_EQ(Budget.fit(Sizes[N + 1] - 1), N);
  }
  EXPECT_EQ(Image.getIndices(Budget.getFunctions()),
            Indices({0, 1, 2, 3, 4, 5, 6}));
}

TEST(MachOUnwindRewriter, BudgetOfOtherCode) {
  // Functions that are not emitted (3 is not simple and has its blocks, 4
  // is ignored), a function without blocks (5) and one without an unwind
  // description (6) add nothing.
  {
    BudgetImage Image({0, 1, 2, 3, 4, 5, 6, 7}, {5});
    ASSERT_TRUE(Image.IsValid);
    for (unsigned I = 0; I < 7; ++I) {
      Image.setEntry(I, ModeFrame | (I + 1));
      Image.Functions[I]->setExecutionCount(100 - I);
    }
    Image.Functions[3]->setSimple(false);
    Image.Functions[4]->setIgnored();
    Image.Unwind.forgetFunction(*Image.Functions[6]);
    Image.setEntry(7, 0);
    TableBudget Budget(Image.Unwind, NewSegmentAddress);
    EXPECT_EQ(Image.getIndices(Budget.getFunctions()), Indices({0, 1, 2, 5}));
    EXPECT_EQ(Budget.getSize(0), Image.getExpectedSize({7}));
    EXPECT_EQ(Budget.getSize(3), Image.getExpectedSize({0, 1, 2, 7}));
    EXPECT_EQ(Budget.getSize(4), Image.getExpectedSize({0, 1, 2, 7}));
  }

  // New code with an exception table needs an entry for the table.
  {
    BudgetImage Image({0, 1, 7});
    ASSERT_TRUE(Image.IsValid);
    Image.setEntry(0, ModeFrame | 1, P1, TablesAddress);
    Image.setEntry(1, ModeFrame | 2, P1);
    Image.setEntry(7, 0);
    const uint64_t WithTable =
        TableBudget(Image.Unwind, NewSegmentAddress).getSize(2);
    EXPECT_EQ(WithTable, Image.getExpectedSize({0, 1, 7}));
    Image.setEntry(0, ModeFrame | 1, P1);
    EXPECT_GT(WithTable,
              TableBudget(Image.Unwind, NewSegmentAddress).getSize(2));
  }

  // No table names four personality routines: there is no size for it.
  {
    BudgetImage Image({0, 1, 2, 3});
    ASSERT_TRUE(Image.IsValid);
    for (unsigned I = 0; I < 4; ++I)
      Image.setEntry(I, ModeFrame, GotAddress + 8 * I);
    TableBudget Budget(Image.Unwind, NewSegmentAddress);
    EXPECT_EQ(Budget.getSize(3), Image.getExpectedSize({0, 1, 2}));
    EXPECT_EQ(Budget.getSize(4), UINT64_MAX);
  }

  // 16 bytes more for every 16 MB of new code. The image does not have that
  // much code: the function is given the size.
  {
    BudgetImage Image({0, 7});
    ASSERT_TRUE(Image.IsValid);
    Image.setEntry(0, ModeFrame | 1);
    Image.setEntry(7, 0);
    TableBudget Small(Image.Unwind, NewSegmentAddress);
    Image.Functions[0]->setSize(uint64_t(1) << 24);
    TableBudget Large(Image.Unwind, NewSegmentAddress);
    EXPECT_EQ(Large.getSize(1), Image.getExpectedSize({0, 7}));
    EXPECT_GE(Large.getSize(1), Small.getSize(1) + 16);
  }

  // The new code is after all code that the unwind table of the input
  // describes.
  {
    BudgetImage Image({0, 7}, {}, 8,
                      {{UnwindImage::getAddress(0), ModeFrame, 0, 0}});
    ASSERT_TRUE(Image.IsValid);
    Image.setEntry(0, ModeFrame | 1);
    Image.setEntry(7, 0);
    TableBudget Budget(Image.Unwind, TextAddress);
    EXPECT_EQ(Budget.getSize(1), Image.getExpectedSize({0, 7}, TextAddress));
    EXPECT_LT(Budget.getSize(1), UINT32_MAX);
  }
}

TEST(MachOUnwindRewriter, BudgetOrder) {
  // The functions are emitted in the order 0, 4, 1, 5, 2, 6: alternately
  // one with each of two encodings. New code that is unwound the same way
  // shares an entry if it is consecutive, so the first three by address
  // need one entry and the first three of the output need three.
  BudgetImage Image({0, 4, 1, 5, 2, 6});
  ASSERT_TRUE(Image.IsValid);
  for (unsigned I = 0; I < 3; ++I) {
    Image.setEntry(I, ModeFrame | 1);
    Image.setEntry(4 + I, ModeFrame | 2);
  }
  TableBudget Budget(Image.Unwind, NewSegmentAddress);
  ASSERT_EQ(Budget.getNumFunctions(), 6u);
  EXPECT_EQ(Image.getIndices(Budget.getFunctions()),
            Indices({0, 4, 1, 5, 2, 6}));
  const uint64_t OneEntry = Budget.getSize(1);
  ASSERT_LT(OneEntry, Budget.getSize(2));
  EXPECT_EQ(Budget.fit(OneEntry), 3u);
  EXPECT_EQ(Image.getIndices(Budget.getFunctions()),
            Indices({0, 1, 2, 4, 5, 6}));
  // The sizes are those of the new order.
  EXPECT_EQ(Budget.getSize(3), OneEntry);
  EXPECT_EQ(Budget.getSize(4), Image.getExpectedSize({0, 4, 1, 2}));

  // The order of the addresses is used if it has room for more functions.
  // Otherwise the order and the sizes stay.
  TableBudget SameFit(Image.Unwind, NewSegmentAddress);
  std::vector<uint64_t> Sizes;
  for (unsigned N = 0; N <= 6; ++N)
    Sizes.push_back(SameFit.getSize(N));
  EXPECT_EQ(SameFit.fit(Sizes[4]), 4u);
  EXPECT_EQ(Image.getIndices(SameFit.getFunctions()),
            Indices({0, 4, 1, 5, 2, 6}));
  for (unsigned N = 0; N <= 6; ++N)
    EXPECT_EQ(SameFit.getSize(N), Sizes[N]) << N;

  // It is the order of functions that execute equally often.
  Image.Functions[4]->setExecutionCount(7);
  TableBudget ByCount(Image.Unwind, NewSegmentAddress);
  EXPECT_EQ(Image.getIndices(ByCount.getFunctions()),
            Indices({4, 0, 1, 5, 2, 6}));
  EXPECT_EQ(ByCount.fit(OneEntry), 1u);
  EXPECT_EQ(Image.getIndices(ByCount.getFunctions()),
            Indices({4, 0, 1, 5, 2, 6}));
}

} // namespace
