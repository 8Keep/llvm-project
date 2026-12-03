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
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/Twine.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include <algorithm>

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

void LSDATable::noteDefect(const Twine &Message) {
  if (Defect.empty())
    Defect = Message.str();
}

void LSDATable::noteCallSiteDefect(const Twine &Message) {
  if (CallSiteDefect.empty())
    CallSiteDefect = Message.str();
  noteDefect(Message);
}

static Error makeError(const std::string &Defect) {
  if (Defect.empty())
    return Error::success();
  return createStringError(std::errc::invalid_argument, Defect.c_str());
}

Error LSDATable::checkCallSites() const { return makeError(CallSiteDefect); }

Expected<LSDATable> LSDATable::parse(const DWARFDataExtractor &Data,
                                     uint64_t Offset, uint64_t DataAddress,
                                     uint64_t FunctionAddress) {
  LSDATable Table(Data, DataAddress);
  const uint64_t Size = Data.getData().size();

  // The values of the header. A value that is cut off by the end of the data
  // reads as zero.
  auto readU8 = [&]() {
    Error Err = Error::success();
    const uint8_t Value = Data.getU8(&Offset, &Err);
    if (Err) {
      consumeError(std::move(Err));
      Table.noteCallSiteDefect("the data ends in the header");
    }
    return Value;
  };
  auto readULEB128 = [&]() {
    Error Err = Error::success();
    const uint64_t Value = Data.getULEB128(&Offset, &Err);
    if (Err) {
      consumeError(std::move(Err));
      Table.noteCallSiteDefect("the data ends in the header");
    }
    return Value;
  };

  if (!Data.isValidOffset(Offset))
    Table.noteCallSiteDefect("the table is outside of its section");

  Table.LPStartEncoding = readU8();
  Table.LPStart = FunctionAddress;
  if (Table.LPStartEncoding != dwarf::DW_EH_PE_omit) {
    const uint64_t ValueOffset = Offset;
    std::optional<uint64_t> MaybeLPStart = Data.getEncodedPointer(
        &Offset, Table.LPStartEncoding, Offset + DataAddress);
    if (!MaybeLPStart)
      return createStringError(std::errc::not_supported,
                               "unsupported LPStartEncoding: %u",
                               (unsigned)Table.LPStartEncoding);
    if (Offset == ValueOffset)
      Table.noteCallSiteDefect("the data ends in the header");
    Table.LPStart = *MaybeLPStart;
  }

  Table.TTypeEncoding = readU8();
  if (Table.TTypeEncoding != dwarf::DW_EH_PE_omit) {
    Table.TTypeEnd = readULEB128();
    Table.TTypeEntrySize =
        getFixedEncodingSize(Table.TTypeEncoding, Data.getAddressSize());
    // The parts of the encoding that getTypeEntry() reads.
    const uint8_t Format = Table.TTypeEncoding & 0x0f;
    const uint8_t Application = Table.TTypeEncoding & 0x70;
    if (!Table.TTypeEntrySize || Format == dwarf::DW_EH_PE_signed ||
        (Application != dwarf::DW_EH_PE_absptr &&
         Application != dwarf::DW_EH_PE_pcrel))
      Table.noteDefect("unsupported encoding of the types");
    if (Table.TTypeEnd > Size - std::min(Offset, Size))
      Table.noteDefect("the table of types is outside of the section");
  }
  Table.TypeTableStart = Offset + Table.TTypeEnd;

  Table.CallSiteEncoding = readU8();
  const uint64_t Length = readULEB128();
  // The length is a value of 32 bits for BinaryFunction::parseLSDA().
  Table.CallSiteTableLength = static_cast<uint32_t>(Length);
  if (Length > Size - std::min(Offset, Size))
    Table.noteCallSiteDefect("the call site table is outside of the section");
  Table.CallSiteTableStart = Offset;
  Table.ActionTableStart = Offset + Table.CallSiteTableLength;
  if (Table.TTypeEnd && Table.ActionTableStart > Table.TypeTableStart)
    Table.noteDefect("the call site table ends after the table of types");

  Table.readCallSites(Offset);
  return std::move(Table);
}

void LSDATable::readCallSites(uint64_t Offset) {
  const uint64_t End = ActionTableStart;
  uint64_t LastEnd = 0;
  while (Offset < End) {
    const uint64_t RecordOffset = Offset;
    bool IsCutOff = false;
    auto readValue = [&]() -> std::optional<uint64_t> {
      const uint64_t ValueOffset = Offset;
      std::optional<uint64_t> Value = Data.getEncodedPointer(
          &Offset, CallSiteEncoding, Offset + DataAddress);
      IsCutOff |= Offset == ValueOffset;
      return Value;
    };
    const std::optional<uint64_t> Start = readValue();
    const std::optional<uint64_t> Length = readValue();
    const std::optional<uint64_t> LandingPad = readValue();
    if (!Start || !Length || !LandingPad) {
      CallSiteTableError = ("unsupported CallSiteEncoding: " +
                            Twine(static_cast<unsigned>(CallSiteEncoding)))
                               .str();
      noteCallSiteDefect(CallSiteTableError);
      return;
    }
    const uint64_t ActionOffset = Offset;
    const uint64_t Action = Data.getULEB128(&Offset);
    IsCutOff |= Offset == ActionOffset;
    // No value of the record can be read: neither can a value of a record
    // after it.
    if (Offset == RecordOffset) {
      CallSiteTableError = "the call site table cannot be read to its end";
      noteCallSiteDefect(CallSiteTableError);
      return;
    }
    if (IsCutOff)
      noteCallSiteDefect("a call site cannot be read");
    if (Offset > End)
      noteCallSiteDefect("a call site crosses the end of the call site table");
    if (*Start < LastEnd)
      noteCallSiteDefect("the call sites overlap or are out of order");
    LastEnd = *Start + *Length;
    if (LastEnd < *Start)
      noteCallSiteDefect("a call site is larger than the address space");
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

Error LSDATable::checkWellFormed(uint64_t *MaxTypeIndex) const {
  if (!Defect.empty())
    return makeError(Defect);

  // The first defect of the actions and of what they refer to.
  std::string ActionDefect;
  auto note = [&](const Twine &Message) {
    if (ActionDefect.empty())
      ActionDefect = Message.str();
  };
  const uint64_t Size = Data.getData().size();
  // The number of entries that fit between the action table and the end of
  // the table of types.
  const uint64_t NumTypes =
      TTypeEnd && TTypeEntrySize && TypeTableStart >= ActionTableStart
          ? (TypeTableStart - ActionTableStart) / TTypeEntrySize
          : 0;
  uint64_t ActionTableEnd = ActionTableStart;
  uint64_t MaxIndex = 0;
  DenseSet<uint64_t> Records;
  for (const CallSite &CS : CallSites) {
    if (!CS.Action)
      continue;
    if (!TTypeEnd)
      note("an action without a table of types");
    else if (TypeTableStart < ActionTableStart ||
             CS.Action > TypeTableStart - ActionTableStart)
      note("a call site refers to an action outside of the action table");

    SmallDenseSet<uint64_t, 8> List;
    uint64_t Offset = getFirstActionOffset(CS);
    while (!Records.count(Offset)) {
      if (!List.insert(Offset).second) {
        note("a list of actions has no end");
        break;
      }
      if (Offset < ActionTableStart || Offset >= TypeTableStart)
        note("an action is outside of the action table");
      if (Offset > Size) {
        note("an action is outside of the section");
        break;
      }
      Error Err = Error::success();
      uint64_t Ptr = Offset;
      const int64_t TypeFilter = Data.getSLEB128(&Ptr, &Err);
      const uint32_t NextOffset = Ptr;
      const int64_t Next = Err ? 0 : Data.getSLEB128(&Ptr, &Err);
      if (Err) {
        consumeError(std::move(Err));
        note("an action cannot be read");
      } else if (Ptr > TypeTableStart) {
        note("an action crosses the end of the action table");
      }
      ActionTableEnd = std::max(ActionTableEnd, Ptr);
      if (TypeFilter > 0) {
        MaxIndex = std::max<uint64_t>(MaxIndex, TypeFilter);
      } else if (TypeFilter < 0) {
        uint64_t ListPtr = TypeTableStart - TypeFilter - 1;
        if (ListPtr < TypeTableStart || ListPtr >= Size)
          note("a list of type indices is outside of the section");
        if (ListPtr <= Size) {
          Error ListErr = Error::success();
          while (uint64_t Index = Data.getULEB128(&ListPtr, &ListErr))
            MaxIndex = std::max(MaxIndex, Index);
          if (ListErr) {
            consumeError(std::move(ListErr));
            note("a list of type indices has no end");
          }
        }
      }
      if (!Next)
        break;
      Offset = NextOffset + Next;
    }
    Records.insert(List.begin(), List.end());
  }

  if (MaxIndex > NumTypes ||
      MaxIndex * TTypeEntrySize > TypeTableStart - ActionTableEnd)
    note("a type index refers to an entry outside of the table of types");
  for (uint64_t Index = 1; ActionDefect.empty() && Index <= MaxIndex; ++Index)
    if (!Data.isValidOffsetForDataOfSize(
            TypeTableStart - Index * TTypeEntrySize, TTypeEntrySize))
      note("the table of types is outside of the section");
  if (!ActionDefect.empty())
    return makeError(ActionDefect);
  if (MaxTypeIndex)
    *MaxTypeIndex = MaxIndex;
  return Error::success();
}
