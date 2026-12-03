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

  /// The information that a table budget needs about the input code that no
  /// longer runs. The input code of a function is dead once the function is
  /// emitted and its entry is redirected to the new code with a branch, unless
  /// the code can be entered at another address than its start.
  struct DeadCode {
    /// The functions whose code in the input can be entered at another address
    /// than its start.
    DenseSet<const BinaryFunction *> EnteredInside;

    /// An upper bound of the bytes of the new segment that are before
    /// the new code of the functions.
    uint64_t MaxFrontBytes{0};
  };

  /// The functions whose code the entries of the unwind table of the input
  /// describe.
  struct EntryFunctions {
    /// The functions of all the entries, in address order.
    std::vector<const BinaryFunction *> Functions;

    /// For each entry of the table, the index of its first function and the
    /// index after its last one. The entry has no functions if something else
    /// than the code of functions is in its range.
    std::vector<std::pair<uint32_t, uint32_t>> Ranges;
  };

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
  /// which is in a segment at \p NewSegmentAddress. The code of the input
  /// has the entries of the table of the input, or \p LiveInputEntries if
  /// they are given, see getLiveInputEntries(). The table is then the
  /// smallest one. With \p IsEstimate it is one that is found faster and is
  /// not smaller, for ranges that are not closer together.
  Expected<std::string> buildUnwindInfo(
      std::vector<UnwindRange> Ranges, uint64_t NewSegmentAddress,
      BankRanges Banks = {},
      const std::vector<CompactUnwindEntry> *LiveInputEntries = nullptr,
      bool IsEstimate = false) const;

  /// Return the functions of the entries of the unwind table of the input.
  EntryFunctions getEntryFunctions() const;

  /// Call \p Callback for each landing pad of the exception tables of the
  /// input, with the address of the code that the table is for and the
  /// address of the landing pad. Add the pointers to the personality
  /// routines of the tables to \p Personalities. Return false if a table,
  /// its call sites or the pointer to its routine cannot be read, or if a
  /// table has its landing pads or its call sites in an encoding that
  /// compilers do not use.
  bool forEachInputLandingPad(function_ref<void(uint64_t, uint64_t)> Callback,
                              DenseSet<uint64_t> &Personalities) const;

  /// Return the entries of the unwind table of the input for the code that
  /// can still run. An entry is left out if \p IsDead returns true for all
  /// the \p Functions of the entry: the entry before it then covers
  /// the dead code too, which nothing looks up but a reader that stops a
  /// thread at the branch that replaced the first instruction of a function.
  /// An entry without unwind information stands for dead code that has no
  /// entry before it, or one that names DWARF unwind information,
  /// which is for the addresses of its function only. The entries that are
  /// left are merged the way a linker merges them, whether code is dead or
  /// not: an entry without a personality routine and an exception table is
  /// left out if the preceding entry has neither and the same encoding.
  /// Its code keeps its description, which the preceding entry gives.
  std::vector<CompactUnwindEntry>
  getLiveInputEntries(const EntryFunctions &Functions,
                      function_ref<bool(const BinaryFunction &)> IsDead) const;

  /// Return the size of the unwind table for the input and the new code of
  /// the functions for which \p IsEmitted returns true, before the addresses
  /// of the new code are known. \p Ranges has the new code of all functions
  /// in the order in which it is emitted, with addresses that are estimates.
  /// The table also describes \p NumExitStubs wrappers of exit routines.
  /// If \p LiveInputEntries is given, the code of the input has these
  /// entries. Return UINT64_MAX if there is no table for this code.
  uint64_t estimateUnwindInfoSize(
      ArrayRef<std::pair<const BinaryFunction *, UnwindRange>> Ranges,
      function_ref<bool(const BinaryFunction &)> IsEmitted,
      uint64_t NewSegmentAddress, size_t NumExitStubs,
      const std::vector<CompactUnwindEntry> *LiveInputEntries = nullptr) const;

  /// The maximum number of personality routines in an unwind table.
  static constexpr size_t MaxPersonalities = 3;

  /// Return the addresses of the pointers to the personality routines of
  /// the functions that have an exception table.
  DenseSet<uint64_t> getPersonalitiesWithTables() const;

  /// Return true if the address of the new code of a function has a bound
  /// before the code is emitted: the new code of the functions starts the
  /// new segment, and the bound of its size has no room for the padding of
  /// blocks that are aligned. Without the bound no code of the input counts
  /// as dead.
  static bool canBoundNewCode(const BinaryContext &BC);

  /// Return true if \p Name is the name of a personality routine of a
  /// language runtime that reads exception tables in the format of the C++
  /// runtime.
  static bool isCxxPersonalityName(StringRef Name);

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
    /// If \p Dead is given, the table leaves out the entries of the input for
    /// the code that no longer runs, see getLiveInputEntries().
    TableBudget(const MachOUnwindRewriter &Unwind, uint64_t NewSegmentAddress,
                size_t NumExitStubs, const DeadCode *Dead = nullptr);

    size_t getNumFunctions() const { return Functions.size(); }

    /// The functions, starting with the ones that keep their new code if
    /// the table has no room for all: the ones that execute most. If the
    /// table leaves out entries of the input, the ones that need no room
    /// in the table are before them once fit() has run.
    ArrayRef<const BinaryFunction *> getFunctions() const { return Functions; }

    /// Return the estimated size of the table that describes the new code
    /// of the first \p NumFunctions functions, and of the functions that
    /// have no unwind information, see estimateUnwindInfoSize().
    uint64_t getSize(size_t NumFunctions) const;

    /// Return a number of the functions that a table of \p Capacity bytes
    /// has room for, which is not all of them: getSize(0) <= \p Capacity <
    /// getSize(getNumFunctions()). The order of the functions can change.
    ///
    /// The choice is greedy. The functions are put into an order, and the
    /// result is a number N with getSize(N) <= \p Capacity that a binary
    /// search finds in that order. It is the largest such number only where
    /// the sizes grow with the number of functions. The sizes of a table
    /// that leaves out entries of the input do not: a larger number of
    /// functions of the same order can fit as well, and the first N
    /// functions are not the largest set of functions that fits.
    ///
    /// A table that leaves out entries of the input can be larger for no
    /// function than for some: then getSize(0) can be larger than
    /// \p Capacity, and so is the size for the result if that is 0.
    size_t fit(uint64_t Capacity);

    /// Return the number of functions whose entry of the table of the input
    /// the table for the first \p NumFunctions functions leaves out. 0 if
    /// the table keeps all the entries of the input.
    size_t getNumReused(size_t NumFunctions) const;

    /// The functions whose code in the input the sizes assume to be dead if
    /// they are emitted.
    const DenseSet<const BinaryFunction *> &getDeadIfEmitted() const {
      return DeadIfEmitted;
    }

    /// Return the gain of new code for the first \p NumFunctions functions: the
    /// sum of their execution counts, then the size of their code.
    std::pair<uint64_t, uint64_t> getGain(size_t NumFunctions) const;

  private:
    /// Return a number N of functions with \p Fit <= N < \p TooMany and
    /// getSize(N) <= \p Capacity: the largest one if the sizes grow with
    /// the number of functions. getSize(\p Fit) <= \p Capacity.
    size_t getNumFit(uint64_t Capacity, size_t Fit, size_t TooMany) const;

    /// Order the functions for a table that leaves out entries of the
    /// input: the functions whose new code needs no room in the table come
    /// first, then the others; the ones that execute most are the first
    /// ones of both groups. Return the number of functions of the first
    /// group. New code of several functions can share an entry that no dead
    /// code makes room for: with \p SharedEntriesNeedRoom these functions
    /// are in the second group.
    size_t orderForReuse(bool SharedEntriesNeedRoom);

    const MachOUnwindRewriter &Unwind;
    /// The address at which the sizes assume that the new code starts.
    uint64_t NewCodeAddress;
    size_t NumExitStubs;
    std::vector<const BinaryFunction *> Functions;
    DenseMap<const BinaryFunction *, size_t> Ranks;
    std::vector<std::pair<const BinaryFunction *, UnwindRange>> Ranges;

    /// For a table that leaves out entries of the input: the functions of
    /// the entries, and the functions whose code in the input is dead once
    /// they are emitted.
    bool ReusesEntries{false};
    EntryFunctions InputFunctions;
    DenseSet<const BinaryFunction *> DeadIfEmitted;
  };

  /// Leave out the entries of the input for the code that no longer runs when
  /// the table of the output is built, see getLiveInputEntries(): the code of
  /// the functions of \p DeadIfEmitted that are emitted and whose entry a
  /// branch redirects.
  void reuseDeadEntries(DenseSet<const BinaryFunction *> DeadIfEmitted) {
    ReusedDeadCode = std::move(DeadIfEmitted);
  }

  /// Return true if the table of the output leaves out entries of the input.
  bool reusesDeadEntries() const { return ReusedDeadCode.has_value(); }

  /// Return true if the table of the output leaves out the entry of the code
  /// of the input of \p Function, which was emitted.
  bool isInputCodeDead(const BinaryFunction &Function) const;

  /// Return the number of functions whose entry of the input the table
  /// was planned to leave out, see reuseDeadEntries(), and whose new code
  /// no direct branch reaches from their entry: the new code is farther
  /// than the bound of its address that the plan had. Only the direct
  /// branch is tested. A branch island can still redirect such an entry;
  /// without a redirect the original code still runs. The table has to
  /// keep the entry in both cases. An entry that functions share is only
  /// left out if the code of all of them is dead.
  uint64_t countLiveCodeWithoutEntry() const;

  /// Return the unwind table for the input, for the new code of the
  /// functions that were emitted, whose exception tables \p Linker placed,
  /// and for the new code in \p Hooks.
  Expected<std::string> buildLinkedUnwindInfo(const BOLTLinker &Linker,
                                              ArrayRef<UnwindRange> Hooks,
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

  /// Set if the table of the output leaves out entries of the input: the
  /// functions whose code in the input is dead if they are emitted.
  std::optional<DenseSet<const BinaryFunction *>> ReusedDeadCode;
};

} // namespace bolt
} // namespace llvm

#endif
