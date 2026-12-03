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

std::string defectOf(const std::vector<uint8_t> &Bytes) {
  Expected<LSDATable> Table = parse(Bytes);
  if (!Table)
    return "parse: " + toString(Table.takeError());
  return toString(Table->checkWellFormed());
}

std::string callSiteDefectOf(const std::vector<uint8_t> &Bytes) {
  Expected<LSDATable> Table = parse(Bytes);
  if (!Table)
    return "parse: " + toString(Table.takeError());
  return toString(Table->checkCallSites());
}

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
  EXPECT_EQ(toString(Table.checkCallSites()), "");
  uint64_t MaxTypeIndex = 0;
  EXPECT_EQ(toString(Table.checkWellFormed(&MaxTypeIndex)), "");
  EXPECT_EQ(MaxTypeIndex, 2u);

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
  uint64_t MaxTypeIndex = 7;
  EXPECT_EQ(toString(Table.checkWellFormed(&MaxTypeIndex)), "");
  EXPECT_EQ(MaxTypeIndex, 0u);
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
  EXPECT_EQ(defectOf(Bytes), "parse: unsupported LPStartEncoding: 80");
}

TEST(LSDATable, CutOff) {
  std::vector<uint8_t> Bytes = getTable();
  EXPECT_EQ(defectOf({0xcc, 0xcc, 0xcc, 0xcc, 0xff, 0xff}),
            "the data ends in the header");
  Expected<LSDATable> Table = parse(Bytes, Bytes.size());
  ASSERT_TRUE(static_cast<bool>(Table));
  EXPECT_EQ(toString(Table->checkWellFormed()),
            "the table is outside of its section");

  // The data ends in the second call site.
  Bytes.resize(15);
  Table = parse(Bytes);
  ASSERT_TRUE(static_cast<bool>(Table));
  EXPECT_EQ(toString(Table->checkWellFormed()),
            "the table of types is outside of the section");
  EXPECT_EQ(Table->getCallSites().size(), 2u);
  EXPECT_EQ(Table->getCallSiteTableError(),
            "the call site table cannot be read to its end");
}

TEST(LSDATable, CallSiteDefects) {
  std::vector<uint8_t> Bytes = getTable();
  Bytes[13] = 0x08; // The second range starts in the first one.
  EXPECT_EQ(defectOf(Bytes), "the call sites overlap or are out of order");
  EXPECT_EQ(callSiteDefectOf(Bytes),
            "the call sites overlap or are out of order");

  Bytes = getTable();
  Bytes[8] = 12; // The table ends in the last record.
  EXPECT_EQ(defectOf(Bytes),
            "a call site crosses the end of the call site table");

  Bytes = getTable();
  Bytes[8] = 60;
  EXPECT_EQ(defectOf(Bytes), "the call site table is outside of the section");

  Bytes = getTable();
  Bytes[7] = 0x05;
  Expected<LSDATable> Table = parse(Bytes);
  ASSERT_TRUE(static_cast<bool>(Table));
  EXPECT_TRUE(Table->getCallSites().empty());
  EXPECT_EQ(Table->getCallSiteTableError(), "unsupported CallSiteEncoding: 5");
  EXPECT_EQ(toString(Table->checkWellFormed()),
            "unsupported CallSiteEncoding: 5");
}

TEST(LSDATable, ActionDefects) {
  std::vector<uint8_t> Bytes = getTable();
  Bytes[12] = 17; // The first call site refers to the table of types.
  EXPECT_EQ(defectOf(Bytes),
            "a call site refers to an action outside of the action table");
  EXPECT_EQ(callSiteDefectOf(Bytes), "");

  Bytes = getTable();
  Bytes[25] = 0x7e; // The record at 24 is followed by the one at 23.
  EXPECT_EQ(defectOf(Bytes), "");
  Bytes[25] = 0x7f; // The record at 24 is followed by itself.
  EXPECT_EQ(defectOf(Bytes), "a list of actions has no end");

  // Two call sites can have the same list of actions, or the end of it.
  Bytes = getTable();
  Bytes[21] = 1; // The third call site has the list of the first one.
  EXPECT_EQ(defectOf(Bytes), "");
  Bytes[21] = 3; // The third call site has the record at 24.
  EXPECT_EQ(defectOf(Bytes), "");

  // The largest type index is stored only for a table that is well-formed: a
  // failure leaves the value of the caller as it was.
  Bytes = getTable();
  Bytes[25] = 0x7f;
  Expected<LSDATable> Table = parse(Bytes);
  ASSERT_TRUE(static_cast<bool>(Table));
  uint64_t MaxTypeIndex = 7;
  EXPECT_EQ(toString(Table->checkWellFormed(&MaxTypeIndex)),
            "a list of actions has no end");
  EXPECT_EQ(MaxTypeIndex, 7u);

  Bytes = getTable();
  Bytes[5] = dwarf::DW_EH_PE_omit;
  Bytes.erase(Bytes.begin() + 6);
  EXPECT_EQ(defectOf(Bytes), "an action without a table of types");
}

TEST(LSDATable, TypeDefects) {
  std::vector<uint8_t> Bytes = getTable();
  Bytes[24] = 3; // Two entries fit between the actions and the end.
  EXPECT_EQ(defectOf(Bytes),
            "a type index refers to an entry outside of the table of types");
  EXPECT_EQ(callSiteDefectOf(Bytes), "");

  // The defects of the types do not hide those of the call sites.
  Bytes[5] = dwarf::DW_EH_PE_uleb128;
  Bytes[8] = 12;
  EXPECT_EQ(defectOf(Bytes), "unsupported encoding of the types");
  EXPECT_EQ(callSiteDefectOf(Bytes),
            "a call site crosses the end of the call site table");

  Bytes = getTable();
  Bytes[39] = 9;
  EXPECT_EQ(defectOf(Bytes),
            "a type index refers to an entry outside of the table of types");

  Bytes = getTable();
  Bytes[40] = 1; // The list of type indices has no end.
  EXPECT_EQ(defectOf(Bytes), "a list of type indices has no end");

  Bytes = getTable();
  Bytes[26] = 0x7b; // The list starts after the data.
  EXPECT_EQ(defectOf(Bytes),
            "a list of type indices is outside of the section");

  Bytes = getTable();
  Bytes[5] = dwarf::DW_EH_PE_uleb128;
  Expected<LSDATable> Table = parse(Bytes);
  ASSERT_TRUE(static_cast<bool>(Table));
  EXPECT_EQ(toString(Table->checkWellFormed()),
            "unsupported encoding of the types");
  EXPECT_EQ(Table->getTypeEntry(1), std::nullopt);

  Bytes = getTable();
  Bytes[5] = dwarf::DW_EH_PE_datarel | dwarf::DW_EH_PE_sdata4;
  Table = parse(Bytes);
  ASSERT_TRUE(static_cast<bool>(Table));
  EXPECT_EQ(toString(Table->checkWellFormed()),
            "unsupported encoding of the types");
  EXPECT_EQ(Table->getTypeEntry(1), std::nullopt);
}

} // namespace
