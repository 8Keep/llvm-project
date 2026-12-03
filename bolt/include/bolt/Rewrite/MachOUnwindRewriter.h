//===- bolt/Rewrite/MachOUnwindRewriter.h - MachO unwind info ---*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file contains the declaration of the MachOUnwindRewriter class, which
// handles the unwind information of an arm64 Mach-O image: the unwind table and
// the DWARF CFI of the input, the description that the new code of a function
// gets, the checks of exception tables, and the unwind table of the output.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_REWRITE_MACHO_UNWIND_REWRITER_H
#define BOLT_REWRITE_MACHO_UNWIND_REWRITER_H

#include "bolt/Rewrite/MachOUnwindInfo.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/Error.h"
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace llvm {
class DWARFDebugFrame;
namespace dwarf {
class FDE;
} // namespace dwarf

namespace bolt {

class BinaryContext;
class BinaryFunction;
class BOLTLinker;

class MachOUnwindRewriter {
public:
  /// A range of new code that the unwind table describes with one entry.
  struct UnwindRange {
    uint64_t Address;
    uint64_t EndAddress;
    CompactUnwindEntry Entry;
    bool IsBank = false;
  };

  using BankRanges = ArrayRef<std::pair<uint64_t, uint64_t>>;

  MachOUnwindRewriter();
  ~MachOUnwindRewriter();

  /// Read the unwind table and the DWARF CFI of the image of \p BC, whose
  /// Mach-O header is at \p ImageBase, and set in \p BC the requirements of the
  /// personality routines of the image on the exception tables that BOLT
  /// writes. Fail if the unwind table or the DWARF CFI cannot be read, or if
  /// the table does not cover code that has DWARF CFI.
  Error read(BinaryContext &BC, uint64_t ImageBase);

  /// Return true if the input has an unwind table.
  bool hasInputTable() const { return HasUnwindInfoSection; }

  /// The unwind table of the input.
  const MachOUnwindInfo &getInputTable() const { return UnwindInfo; }

  /// The start and the end of the code that the FDEs of the input describe,
  /// see readFDEs().
  const std::map<uint64_t, uint64_t> &getFDERanges() const { return FDERanges; }

  /// Set the unwind description of \p Function, which can be emitted.
  void setFunctionEntry(const BinaryFunction &Function,
                        const CompactUnwindEntry &Entry) {
    FunctionUnwindInfo[&Function] = Entry;
  }

  /// Drop the unwind description of \p Function, which is not emitted.
  void forgetFunction(const BinaryFunction &Function) {
    FunctionUnwindInfo.erase(&Function);
  }

  /// The unwind description of the functions that can be emitted.
  const DenseMap<const BinaryFunction *, CompactUnwindEntry> &
  getFunctionEntries() const {
    return FunctionUnwindInfo;
  }

  /// Return a compact description of how to unwind from the calls of
  /// \p Function, which the input describes with DWARF CFI, if there is one.
  /// \p InputEncoding is the encoding that the unwind table of the input has
  /// for the function: it names the FDE that the unwinder reads.
  std::optional<CompactUnwindEntry>
  convertDwarfUnwindInfo(const BinaryFunction &Function,
                         uint32_t InputEncoding) const;

  /// Return true if the bytes at \p Address are an exception table in the
  /// format of the C++ runtime for a function of \p FunctionSize bytes. Set
  /// \p HasLandingPad if it has a landing pad.
  bool isCxxExceptionTable(uint64_t Address, uint64_t FunctionSize,
                           bool &HasLandingPad) const;

  /// Check that the exception table of \p Function is one that BOLT can read
  /// and write again: well-formed, in the encodings of a linked image, and
  /// with references to the code of the function only. Add the offsets of
  /// the code that the table refers to, which have to be instructions, to
  /// \p CodeOffsets.
  bool isLSDASupported(const BinaryFunction &Function,
                       SmallVectorImpl<uint64_t> &CodeOffsets) const;

  /// Return the unwind table for the input and the new code in \p Ranges,
  /// which is in a segment at \p NewSegmentAddress.
  Expected<std::string> buildUnwindInfo(std::vector<UnwindRange> Ranges,
                                        uint64_t NewSegmentAddress,
                                        BankRanges Banks = {}) const;

  /// Return the size of the unwind table for the input and the new code of
  /// the functions for which \p IsEmitted returns true, before the addresses
  /// of the new code are known. \p Ranges has the new code of all functions
  /// in the order in which it is emitted, with addresses that are estimates.
  /// Return UINT64_MAX if there is no table for this code.
  uint64_t estimateUnwindInfoSize(
      ArrayRef<std::pair<const BinaryFunction *, UnwindRange>> Ranges,
      function_ref<bool(const BinaryFunction &)> IsEmitted,
      uint64_t NewSegmentAddress) const;

  /// The maximum number of personality routines in an unwind table.
  static constexpr size_t MaxPersonalities = 3;

  /// Return the addresses of the pointers to the personality routines of
  /// the functions that have an exception table.
  DenseSet<uint64_t> getPersonalitiesWithTables() const;

  /// Return those of getPersonalitiesWithTables() whose routine is not
  /// known to read exception tables in the format that BOLT writes. \p Names
  /// has the names of the symbols of other images that the image binds the
  /// pointers to.
  DenseSet<uint64_t>
  findUnknownPersonalities(const DenseMap<uint64_t, StringRef> &Names) const;

  /// Return the pointers to the personality routines that the unwind table
  /// of the output names: those of the table of the input, and as many
  /// of the others as the table has room for, those of the most functions
  /// first.
  SmallVector<uint64_t, MaxPersonalities> selectPersonalities() const;

  /// The functions that are emitted and need an entry of the unwind table
  /// for their new code, and the size of the table for some of them.
  class TableBudget {
  public:
    TableBudget(const MachOUnwindRewriter &Unwind, uint64_t NewSegmentAddress);

    size_t getNumFunctions() const { return Functions.size(); }

    /// The functions, starting with the ones that keep their new code if
    /// the table has no room for all: the ones that execute most.
    ArrayRef<const BinaryFunction *> getFunctions() const { return Functions; }

    /// Return the estimated size of the table that describes the new code
    /// of the first \p NumFunctions functions, and of the functions that
    /// have no unwind information, see estimateUnwindInfoSize().
    uint64_t getSize(size_t NumFunctions) const;

    /// Return how many of the functions a table of \p Capacity bytes has
    /// room for, which is not all of them: getSize(0) <= \p Capacity <
    /// getSize(getNumFunctions()). The order of the functions can change.
    size_t fit(uint64_t Capacity);

  private:
    const MachOUnwindRewriter &Unwind;
    uint64_t NewSegmentAddress;
    std::vector<const BinaryFunction *> Functions;
    DenseMap<const BinaryFunction *, size_t> Ranks;
    std::vector<std::pair<const BinaryFunction *, UnwindRange>> Ranges;
  };

  /// Return the unwind table for the input and for the new code of the
  /// functions that were emitted, whose exception tables \p Linker placed.
  Expected<std::string> buildLinkedUnwindInfo(const BOLTLinker &Linker,
                                              uint64_t NewSegmentAddress,
                                              BankRanges Banks = {}) const;

  /// Collect what the FDEs of \p EHFrame describe: in \p Ranges the start
  /// and the end of the code, with ranges that overlap joined, because the
  /// unwinder uses one of their FDEs; in \p FDEs the FDE for each start,
  /// null where several FDEs have one start. Return false if the unwinder
  /// does not read a CIE of the section, which it does for the versions 1
  /// and 3, or if the address of the code of an FDE has an encoding that is
  /// not read: through a pointer, or relative to something else than the FDE.
  static bool readFDEs(const DWARFDebugFrame &EHFrame,
                       std::map<uint64_t, uint64_t> &Ranges,
                       DenseMap<uint64_t, const dwarf::FDE *> &FDEs);

private:
  BinaryContext *BC{nullptr};

  /// Address of the Mach-O header.
  uint64_t ImageBase{0};

  /// The unwind table of the input.
  MachOUnwindInfo UnwindInfo;

  /// DWARF CFI of the input, see readFDEs().
  std::unique_ptr<DWARFDebugFrame> EHFrame;
  DenseMap<uint64_t, const dwarf::FDE *> FDEs;
  std::map<uint64_t, uint64_t> FDERanges;

  /// Unwind description of the functions that can be emitted.
  DenseMap<const BinaryFunction *, CompactUnwindEntry> FunctionUnwindInfo;

  /// True if the input has an unwind table.
  bool HasUnwindInfoSection{false};
};

} // namespace bolt
} // namespace llvm

#endif
