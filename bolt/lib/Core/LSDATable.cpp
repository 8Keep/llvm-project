//===- bolt/Core/LSDATable.cpp - Exception table reader -------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file implements the LSDATable class.
//
//===----------------------------------------------------------------------===//

#include "bolt/Core/LSDATable.h"
#include "llvm/ADT/Twine.h"
#include "llvm/BinaryFormat/Dwarf.h"

using namespace llvm;
using namespace llvm::bolt;

/// Return the size of a value with \p Encoding, zero if the encoding has no
/// fixed size.
static unsigned getFixedEncodingSize(uint8_t Encoding, unsigned AddressSize) {
  if (Encoding == dwarf::DW_EH_PE_omit)
    return 0;
  switch (Encoding & 0x0f) {
  default:
    return 0;
  case dwarf::DW_EH_PE_absptr:
  case dwarf::DW_EH_PE_signed:
    return AddressSize;
  case dwarf::DW_EH_PE_udata2:
  case dwarf::DW_EH_PE_sdata2:
    return 2;
  case dwarf::DW_EH_PE_udata4:
  case dwarf::DW_EH_PE_sdata4:
    return 4;
  case dwarf::DW_EH_PE_udata8:
  case dwarf::DW_EH_PE_sdata8:
    return 8;
  }
}

Expected<LSDATable> LSDATable::parse(const DWARFDataExtractor &Data,
                                     uint64_t Offset, uint64_t DataAddress,
                                     uint64_t FunctionAddress) {
  LSDATable Table(Data, DataAddress);

  Table.LPStartEncoding = Data.getU8(&Offset);
  Table.LPStart = FunctionAddress;
  if (Table.LPStartEncoding != dwarf::DW_EH_PE_omit) {
    std::optional<uint64_t> MaybeLPStart = Data.getEncodedPointer(
        &Offset, Table.LPStartEncoding, Offset + DataAddress);
    if (!MaybeLPStart)
      return createStringError(std::errc::not_supported,
                               "unsupported LPStartEncoding: %u",
                               (unsigned)Table.LPStartEncoding);
    Table.LPStart = *MaybeLPStart;
  }

  Table.TTypeEncoding = Data.getU8(&Offset);
  if (Table.TTypeEncoding != dwarf::DW_EH_PE_omit) {
    Table.TTypeEnd = Data.getULEB128(&Offset);
    Table.TTypeEntrySize =
        getFixedEncodingSize(Table.TTypeEncoding, Data.getAddressSize());
  }
  Table.TypeTableStart = Offset + Table.TTypeEnd;

  Table.CallSiteEncoding = Data.getU8(&Offset);
  const uint64_t Length = Data.getULEB128(&Offset);
  // The length is a value of 32 bits for BinaryFunction::parseLSDA().
  Table.CallSiteTableLength = static_cast<uint32_t>(Length);
  Table.CallSiteTableStart = Offset;
  Table.ActionTableStart = Offset + Table.CallSiteTableLength;

  Table.readCallSites(Offset);
  return std::move(Table);
}

void LSDATable::readCallSites(uint64_t Offset) {
  const uint64_t End = ActionTableStart;
  while (Offset < End) {
    const uint64_t RecordOffset = Offset;
    auto readValue = [&]() {
      return Data.getEncodedPointer(&Offset, CallSiteEncoding,
                                    Offset + DataAddress);
    };
    const std::optional<uint64_t> Start = readValue();
    const std::optional<uint64_t> Length = readValue();
    const std::optional<uint64_t> LandingPad = readValue();
    if (!Start || !Length || !LandingPad) {
      CallSiteTableError = ("unsupported CallSiteEncoding: " +
                            Twine(static_cast<unsigned>(CallSiteEncoding)))
                               .str();
      return;
    }
    const uint64_t Action = Data.getULEB128(&Offset);
    // No value of the record can be read: neither can a value of a record
    // after it.
    if (Offset == RecordOffset) {
      CallSiteTableError = "the call site table cannot be read to its end";
      return;
    }
    CallSites.push_back(CallSite{*Start, *Length,
                                 *LandingPad ? *LandingPad + LPStart : 0,
                                 Action, Offset - CallSiteTableStart});
  }
}

std::vector<uint64_t> LSDATable::getTypeFilter(int64_t TypeFilter,
                                               uint64_t &EndOffset) const {
  // The value is a negative offset in bytes into the lists with the base 1:
  // -1 is the first byte of the lists.
  std::vector<uint64_t> Indices;
  uint64_t Offset = TypeTableStart - TypeFilter - 1;
  while (uint64_t Index = Data.getULEB128(&Offset))
    Indices.push_back(Index);
  EndOffset = Offset - TypeTableStart;
  return Indices;
}

std::optional<uint64_t> LSDATable::getTypeEntry(uint64_t Index) const {
  if (!TTypeEntrySize)
    return std::nullopt;
  uint64_t Offset = TypeTableStart - Index * TTypeEntrySize;
  const uint64_t EntryAddress = Offset + DataAddress;
  std::optional<uint64_t> Value =
      Data.getEncodedPointer(&Offset, TTypeEncoding, EntryAddress);
  // An entry that refers to itself has the value zero in the file.
  if (Value && (TTypeEncoding & dwarf::DW_EH_PE_pcrel) &&
      *Value == EntryAddress)
    return 0;
  return Value;
}

LSDATable::Action LSDATable::readAction(uint64_t Offset) const {
  const int64_t TypeFilter = Data.getSLEB128(&Offset);
  // The offset is a value of 32 bits for BinaryFunction::parseLSDA().
  const uint32_t NextOffset = Offset;
  const int64_t Next = Data.getSLEB128(&Offset);
  return Action{TypeFilter, Next, static_cast<uint64_t>(NextOffset + Next)};
}
