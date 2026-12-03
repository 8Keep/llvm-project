//===- bolt/Rewrite/MachOUnwindInfo.h - Compact unwind tables ---*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Reader and writer for the __TEXT,__unwind_info section of a linked Mach-O
// image: the table the unwinder uses to find, for a program counter, the
// compact unwind encoding, the personality routine and the LSDA.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_REWRITE_MACHO_UNWIND_INFO_H
#define BOLT_REWRITE_MACHO_UNWIND_INFO_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"
#include <cstdint>
#include <string>
#include <vector>

namespace llvm {
namespace bolt {

/// A range of code that shares one unwind description. The range ends where
/// the next entry of the table starts.
struct CompactUnwindEntry {
  /// Start address of the range.
  uint64_t Address{0};

  /// Compact encoding without the personality index and without the
  /// "has LSDA" bit; both are derived from the fields below when writing.
  uint32_t Encoding{0};

  /// Address of the pointer to the personality routine (a GOT slot), or 0.
  uint64_t Personality{0};

  /// Address of the language-specific data area, or 0.
  uint64_t LSDA{0};

  bool operator<(const CompactUnwindEntry &RHS) const {
    return Address < RHS.Address;
  }
};

/// The contents of an __unwind_info section.
class MachOUnwindInfo {
  std::vector<CompactUnwindEntry> Entries;

  /// Address where the last range ends.
  uint64_t EndAddress{0};

public:
  /// Decode the section \p Contents. Addresses in the table are relative to
  /// \p ImageBase, the address of the Mach-O header.
  ///
  /// Every count and offset of the table is checked against \p Contents
  /// before it is used. The caller has to make sure that \p Contents is
  /// smaller than 4 GiB and that \p ImageBase is at most 2^64 - 2^32, as the
  /// 32-bit offsets of the table are added to each other and to
  /// \p ImageBase without a check for overflow. The number of entries is
  /// limited by the counts in the table and not by the size of the section:
  /// entries of the index can name the same compressed page.
  Error parse(StringRef Contents, uint64_t ImageBase);

  /// Entries sorted by address.
  ArrayRef<CompactUnwindEntry> entries() const { return Entries; }

  uint64_t getEndAddress() const { return EndAddress; }

  /// Return the entry that describes the code at \p Address, if any.
  const CompactUnwindEntry *getEntryFor(uint64_t Address) const;

  /// The way in which the entries of a table are divided into second-level
  /// pages.
  enum class PageChoice {
    /// A regular page wherever it holds more entries than a compressed one.
    MostEntries,
    /// The pages of the smallest table for the fixed common dictionary. The
    /// encodings that all pages share are chosen first, the most frequent
    /// ones, as for the other choices; the division of the entries into
    /// pages is the one with the fewest bytes for them. A table with other
    /// common encodings can be smaller.
    FewestBytes,
    /// The pages of the smallest table, for the same common dictionary, in
    /// which every compressed page has as many entries as it has room for.
    /// Only compressed pages have to be full: a regular page can have any
    /// number of entries. The table is not larger than that of
    /// MostEntries and not smaller than that of FewestBytes. Its pages
    /// are found in one pass over the entries, once the common encodings
    /// are sorted: this is for sizes that are computed often.
    FewestBytesOfFullPages,
  };

  /// Serialize \p Entries (sorted by address, the last range ends at
  /// \p EndAddress) for an image loaded at \p ImageBase, and return the
  /// contents of the __unwind_info section.
  ///
  /// Every address has to be at or after \p ImageBase and less than 4 GiB
  /// after it, and a personality routine less than 2 GiB after it: the
  /// format has a signed offset for it, of which this writes the positive
  /// half. At most 3 personality routines can be named.
  static Expected<std::string>
  build(ArrayRef<CompactUnwindEntry> Entries, uint64_t EndAddress,
        uint64_t ImageBase, PageChoice Pages = PageChoice::MostEntries);

  /// Return an upper bound of the size of the table that build() makes for
  /// \p NumEntries entries, of which \p NumExceptionTables have an
  /// exception table, whatever their encodings and addresses are and
  /// however the pages are chosen.
  static uint64_t getMaxSize(uint64_t NumEntries, uint64_t NumExceptionTables);

  /// Return true if \p Encoding directs the unwinder to use DWARF CFI from
  /// __eh_frame for the range.
  static bool isDwarfEncoding(uint32_t Encoding, bool IsAArch64);
};

} // namespace bolt
} // namespace llvm

#endif
