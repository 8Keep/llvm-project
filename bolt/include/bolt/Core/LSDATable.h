//===- bolt/Core/LSDATable.h - Exception table reader -----------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file contains the declaration of the LSDATable class, which reads an
// exception table (language-specific data area, LSDA) in the format that the
// personality routines of the Itanium C++ ABI use.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_CORE_LSDA_TABLE_H
#define BOLT_CORE_LSDA_TABLE_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/DebugInfo/DWARF/DWARFDataExtractor.h"
#include "llvm/Support/Error.h"
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace llvm {
namespace bolt {

/// An exception table as it is in the input.
///
/// The table has a header, a table of call sites, a table of actions, a
/// table of types that is read from its end to lower addresses, and lists of
/// type indices after the table of types. Only the header and the call sites
/// have a size in the table. The size of the other parts follows from what
/// the call sites refer to.
///
/// parse() reads the header and the call sites. A table that is not
/// well-formed is still read as far as its bytes can be read: a value that
/// is cut off by the end of the data reads as zero. The actions are read by
/// the user of the table, one record at a time with readAction(), or all of
/// them with their checks by checkWellFormed().
///
/// The table does not copy the data that it is read from. readAction(),
/// getTypeFilter(), getTypeEntry() and checkWellFormed() read it, so it has
/// to outlive the table.
class LSDATable {
public:
  struct CallSite {
    /// Offset of the first byte of the range from the start of the function.
    uint64_t Start;
    /// Size of the range in bytes.
    uint64_t Length;
    /// Address of the landing pad, zero if there is none.
    uint64_t LandingPad;
    /// Zero if there is no action. Otherwise the offset of the first record
    /// of the list of actions from the start of the action table, plus one.
    uint64_t Action;
    /// Offset of the end of the record from the start of the call site table.
    uint64_t EndOffset;
  };

  struct Action {
    /// Positive: index of a type to catch. Zero: cleanup. Negative: the
    /// offset of a list of type indices (an exception specification) from
    /// the end of the table of types, negated, minus one.
    int64_t TypeFilter;
    /// Displacement of the next record of the list from the location of this
    /// value. Zero for the last record.
    int64_t Next;
    /// Offset of the next record in the data, if there is one.
    uint64_t NextOffset;
  };

  /// Read the table at \p Offset of \p Data, which is the contents of a
  /// section at \p DataAddress, for a function at \p FunctionAddress. The
  /// table keeps referring to the bytes of \p Data.
  ///
  /// Fail if the base of the landing pads has an encoding that cannot be read.
  /// The other defects of a table are reported by checkCallSites(),
  /// checkWellFormed(), getCallSiteTableError() and getTypeEntry().
  static Expected<LSDATable> parse(const DWARFDataExtractor &Data,
                                   uint64_t Offset, uint64_t DataAddress,
                                   uint64_t FunctionAddress);

  uint8_t getLPStartEncoding() const { return LPStartEncoding; }

  /// Address that the landing pads are relative to.
  uint64_t getLPStart() const { return LPStart; }

  uint8_t getTTypeEncoding() const { return TTypeEncoding; }

  /// Distance from the end of its own encoding to the end of the table of
  /// types. Zero if the table has no types.
  uint64_t getTTypeEnd() const { return TTypeEnd; }

  uint8_t getCallSiteEncoding() const { return CallSiteEncoding; }

  uint64_t getCallSiteTableLength() const { return CallSiteTableLength; }

  /// The call sites in the order of the table. If the call site table cannot
  /// be read to its end, the ones before the first record that cannot
  /// be read.
  ArrayRef<CallSite> getCallSites() const { return CallSites; }

  /// Return why the call site table cannot be read to its end, or an empty
  /// string if it can.
  StringRef getCallSiteTableError() const { return CallSiteTableError; }

  /// Offset of the action table in the data. The table starts where the call
  /// site table ends.
  uint64_t getActionTableOffset() const { return ActionTableStart; }

  /// Offset in the data of the end of the table of types, which is where the
  /// lists of type indices start.
  uint64_t getTypeTableOffset() const { return TypeTableStart; }

  /// Offset in the data of the first record of the list of actions of
  /// \p CS, which has an action.
  uint64_t getFirstActionOffset(const CallSite &CS) const {
    return ActionTableStart + CS.Action - 1;
  }

  /// Read the record of an action at \p Offset of the data, which is not
  /// after the end of the data. The reader of a list has to stop at a
  /// record that it has read before: a list can lead back to itself.
  Action readAction(uint64_t Offset) const;

  /// Return the type indices of the list that \p TypeFilter, a negative
  /// value of an action, refers to, and set \p EndOffset to the offset of
  /// the end of the list from the end of the table of types. The list is
  /// not after the end of the data.
  std::vector<uint64_t> getTypeFilter(int64_t TypeFilter,
                                      uint64_t &EndOffset) const;

  /// Return the value of the entry \p Index of the table of types, where
  /// the last entry of the table has the index 1: the address that the entry
  /// refers to, or zero for an entry that matches every type. Return
  /// std::nullopt if the encoding of the types cannot be read.
  std::optional<uint64_t> getTypeEntry(uint64_t Index) const;

  /// Return success if the header and the call sites can be read: they are
  /// inside the data, no call site record crosses the end of the call site
  /// table, and the call sites are in address order and do not overlap.
  /// Otherwise return the first defect. The actions and the types are not
  /// checked.
  Error checkCallSites() const;

  /// Follow the lists of actions of all call sites. Return success if
  /// checkCallSites() does and the other parts of the table are inside the data
  /// and consistent: every list of actions is in the action table and has an
  /// end, and every type index refers to an entry between the action table and
  /// the end of the table of types. Otherwise return the first defect. On
  /// success set \p MaxTypeIndex, if it is given, to the largest type index
  /// that an action or a list of type indices has.
  Error checkWellFormed(uint64_t *MaxTypeIndex = nullptr) const;

private:
  LSDATable(const DWARFDataExtractor &Data, uint64_t DataAddress)
      : Data(Data), DataAddress(DataAddress) {}

  void noteDefect(const Twine &Message);
  void noteCallSiteDefect(const Twine &Message);
  void readCallSites(uint64_t Offset);

  DWARFDataExtractor Data;
  uint64_t DataAddress;

  uint8_t LPStartEncoding{0};
  uint8_t TTypeEncoding{0};
  uint8_t CallSiteEncoding{0};
  uint64_t LPStart{0};
  uint64_t TTypeEnd{0};
  unsigned TTypeEntrySize{0};
  uint64_t CallSiteTableLength{0};
  uint64_t CallSiteTableStart{0};
  uint64_t ActionTableStart{0};
  uint64_t TypeTableStart{0};
  std::vector<CallSite> CallSites;
  std::string CallSiteTableError;
  std::string CallSiteDefect;
  std::string Defect;
};

} // namespace bolt
} // namespace llvm

#endif
