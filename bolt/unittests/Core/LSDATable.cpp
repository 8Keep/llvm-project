//===- bolt/unittests/Core/LSDATable.cpp ----------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "bolt/Core/LSDATable.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace llvm::bolt;

namespace {

constexpr uint64_t SectionAddress = 0x1000;
constexpr uint64_t FunctionAddress = 0x400000;

/// The table starts at this offset of the section.
constexpr uint64_t TableOffset = 4;

/// Read the table in \p Bytes, which the table refers to: they have to
/// outlive it.
Expected<LSDATable> parse(const std::vector<uint8_t> &Bytes,
                          uint64_t Offset = TableOffset) {
  DWARFDataExtractor Data(ArrayRef<uint8_t>(Bytes), /*IsLittleEndian=*/true,
                          /*AddressSize=*/8);
  return LSDATable::parse(Data, Offset, SectionAddress, FunctionAddress);
}

Expected<LSDATable> parse(std::vector<uint8_t> &&Bytes,
                          uint64_t Offset = TableOffset) = delete;

/// A table with three call sites, two lists of actions, two types that are
/// relative to their entries, and one list of type indices.
std::vector<uint8_t> getTable() {
  // clang-format off
  return {
      0xcc, 0xcc, 0xcc, 0xcc, // Not a part of the table.
      0xff,                   // 4: landing pads are relative to the function.
      0x9b,                   // 5: types: indirect, relative, 4 bytes.
      31,                     // 6: the types end 31 bytes after offset 7.
      0x01,                   // 7: call sites: ULEB128.
      13,                     // 8: size of the call site table.
      0x10, 0x08, 0x40, 1,    // 9: [0x10, 0x18), pad 0x40, action at 22.
      0x20, 0x04, 0x00, 0,    // 13: [0x20, 0x24), no pad, no action.
      0x30, 0x90, 0x01, 0x50, 5, // 17: [0x30, 0xc0), pad 0x50, action at 26.
      1, 1,                      // 22: catch type 1, then the record at 24.
      2, 0,                      // 24: catch type 2.
      0x7f, 1,                   // 26: types of the list at 38, then 28.
      0, 0,                      // 28: cleanup.
      0, 0, 0, 0,                // 30: type 2 matches every type.
      0xde, 0x0f, 0, 0,          // 34: type 1 is at 0x1022 + 0xfde.
      1, 2, 0,                   // 38: the list of the types 1 and 2.
  };
  // clang-format on
}

TEST(LSDATable, WellFormed) {
  const std::vector<uint8_t> Bytes = getTable();
  Expected<LSDATable> TableOrErr = parse(Bytes);
  ASSERT_TRUE(static_cast<bool>(TableOrErr));
  const LSDATable &Table = *TableOrErr;
  EXPECT_EQ(Table.getLPStartEncoding(), dwarf::DW_EH_PE_omit);
  EXPECT_EQ(Table.getLPStart(), FunctionAddress);
  EXPECT_EQ(Table.getTTypeEncoding(), 0x9b);
  EXPECT_EQ(Table.getTTypeEnd(), 31u);
  EXPECT_EQ(Table.getCallSiteEncoding(), dwarf::DW_EH_PE_uleb128);
  EXPECT_EQ(Table.getCallSiteTableLength(), 13u);
  EXPECT_EQ(Table.getActionTableOffset(), 22u);
  EXPECT_EQ(Table.getTypeTableOffset(), 38u);
  EXPECT_TRUE(Table.getCallSiteTableError().empty());

  ArrayRef<LSDATable::CallSite> CallSites = Table.getCallSites();
  ASSERT_EQ(CallSites.size(), 3u);
  EXPECT_EQ(CallSites[0].Start, 0x10u);
  EXPECT_EQ(CallSites[0].Length, 0x8u);
  EXPECT_EQ(CallSites[0].LandingPad, FunctionAddress + 0x40);
  EXPECT_EQ(CallSites[0].Action, 1u);
  EXPECT_EQ(CallSites[0].EndOffset, 4u);
  EXPECT_EQ(CallSites[1].Start, 0x20u);
  EXPECT_EQ(CallSites[1].Length, 0x4u);
  EXPECT_EQ(CallSites[1].LandingPad, 0u);
  EXPECT_EQ(CallSites[1].Action, 0u);
  EXPECT_EQ(CallSites[1].EndOffset, 8u);
  EXPECT_EQ(CallSites[2].Start, 0x30u);
  EXPECT_EQ(CallSites[2].Length, 0x90u);
  EXPECT_EQ(CallSites[2].LandingPad, FunctionAddress + 0x50);
  EXPECT_EQ(CallSites[2].Action, 5u);
  EXPECT_EQ(CallSites[2].EndOffset, 13u);

  // The first list: catch type 1, catch type 2.
  EXPECT_EQ(Table.getFirstActionOffset(CallSites[0]), 22u);
  LSDATable::Action Action = Table.readAction(22);
  EXPECT_EQ(Action.TypeFilter, 1);
  EXPECT_EQ(Action.Next, 1);
  EXPECT_EQ(Action.NextOffset, 24u);
  Action = Table.readAction(24);
  EXPECT_EQ(Action.TypeFilter, 2);
  EXPECT_EQ(Action.Next, 0);

  // The second list: an exception specification, a cleanup.
  EXPECT_EQ(Table.getFirstActionOffset(CallSites[2]), 26u);
  Action = Table.readAction(26);
  EXPECT_EQ(Action.TypeFilter, -1);
  EXPECT_EQ(Action.NextOffset, 28u);
  uint64_t ListEnd = 0;
  EXPECT_EQ(Table.getTypeFilter(Action.TypeFilter, ListEnd),
            std::vector<uint64_t>({1, 2}));
  EXPECT_EQ(ListEnd, 3u);
  Action = Table.readAction(28);
  EXPECT_EQ(Action.TypeFilter, 0);
  EXPECT_EQ(Action.Next, 0);

  EXPECT_EQ(Table.getTypeEntry(1), std::optional<uint64_t>(0x2000));
  EXPECT_EQ(Table.getTypeEntry(2), std::optional<uint64_t>(0));
}

TEST(LSDATable, LandingPadBaseAndFixedSizeCallSites) {
  // clang-format off
  const std::vector<uint8_t> Bytes = {
      0xcc, 0xcc, 0xcc, 0xcc,
      0x03,                   // 4: the base of the landing pads has 4 bytes.
      0x00, 0x00, 0x50, 0x00, // 5: the base is 0x500000.
      0xff,                   // 9: no types.
      0x03,                   // 10: call sites: 4 bytes.
      26,                     // 11: size of the call site table.
      0x10, 0, 0, 0, 0x08, 0, 0, 0, 0x40, 0x01, 0, 0, 0, // 12
      0x20, 0, 0, 0, 0x04, 0, 0, 0, 0x00, 0x00, 0, 0, 0, // 25
  };
  // clang-format on
  Expected<LSDATable> TableOrErr = parse(Bytes);
  ASSERT_TRUE(static_cast<bool>(TableOrErr));
  const LSDATable &Table = *TableOrErr;
  EXPECT_EQ(Table.getLPStart(), 0x500000u);
  EXPECT_EQ(Table.getTTypeEncoding(), dwarf::DW_EH_PE_omit);
  ArrayRef<LSDATable::CallSite> CallSites = Table.getCallSites();
  ASSERT_EQ(CallSites.size(), 2u);
  EXPECT_EQ(CallSites[0].Start, 0x10u);
  EXPECT_EQ(CallSites[0].LandingPad, 0x500140u);
  EXPECT_EQ(CallSites[0].EndOffset, 13u);
  EXPECT_EQ(CallSites[1].LandingPad, 0u);
  EXPECT_EQ(CallSites[1].EndOffset, 26u);
  EXPECT_EQ(Table.getTypeEntry(1), std::nullopt);
}

TEST(LSDATable, UnsupportedLandingPadBase) {
  std::vector<uint8_t> Bytes = getTable();
  Bytes[4] = dwarf::DW_EH_PE_aligned;
  Expected<LSDATable> Table = parse(Bytes);
  ASSERT_FALSE(static_cast<bool>(Table));
  EXPECT_EQ(toString(Table.takeError()), "unsupported LPStartEncoding: 80");
}

TEST(LSDATable, CutOff) {
  std::vector<uint8_t> Bytes = getTable();
  // The data ends in the second call site.
  Bytes.resize(15);
  Expected<LSDATable> Table = parse(Bytes);
  ASSERT_TRUE(static_cast<bool>(Table));
  EXPECT_EQ(Table->getCallSites().size(), 2u);
  EXPECT_EQ(Table->getCallSiteTableError(),
            "the call site table cannot be read to its end");
}

TEST(LSDATable, CallSiteDefects) {
  std::vector<uint8_t> Bytes = getTable();
  Bytes[7] = 0x05;
  Expected<LSDATable> Table = parse(Bytes);
  ASSERT_TRUE(static_cast<bool>(Table));
  EXPECT_TRUE(Table->getCallSites().empty());
  EXPECT_EQ(Table->getCallSiteTableError(), "unsupported CallSiteEncoding: 5");
}

} // namespace
