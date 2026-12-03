//===- bolt/Rewrite/MachOSkippedFunctions.h ---------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The functions of a Mach-O image that the rewriter skips, and the reasons that
// are reported to the user. A skipped function is not emitted: its original
// code stays at its original address. The function that
// --instrumentation-dump-function names is the exception: its entry is
// redirected to the code that requests the dump.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_REWRITE_MACHO_SKIPPED_FUNCTIONS_H
#define BOLT_REWRITE_MACHO_SKIPPED_FUNCTIONS_H

#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/StringRef.h"
#include <cstdint>

namespace llvm {

class raw_ostream;

namespace bolt {

class BinaryFunction;

/// The reason why a function is skipped.
enum class SkipReason : uint8_t {
  // The user did not select the function.
  Excluded,
  NotInProfileOrExcluded,
  ReplacedByProfileDumpFunction,

  // BOLT moves the code of one segment.
  CodeOutsideOfTextSegment,

  // The image refers to the code of the function, or reads it.
  InteriorPointer,
  LoadOfFirstInstruction,
  DataInCode,
  AddressOfSectionEnd,

  // Nothing shows that the bytes are a function.
  NoUnwindInfo,
  NoUnwindInfoNoSymbol,
  NoUnwindInfoLoadOfBytes,
  NoUnwindInfoNoCall,
  NoUnwindInfoNotInstructions,

  // The unwind information or the exception table of the function cannot be
  // written for code at another address.
  DwarfUnwindInfoWithoutTableEntry,
  DwarfUnwindInfoNotCompact,
  UnwindInfoOfOtherFunction,
  UnsupportedUnwindInfo,
  SeveralUnwindEntries,
  NoRoomInUnwindTable,
  UnsupportedExceptionTable,
  UnknownPersonality,
  TooManyPersonalities,

  // The function has an instruction that does not do the same at another
  // address.
  NoInstructions,
  UnsupportedInstruction,
  PAuthWithInstructionAddress,
  DebuggerTrap,
  InternalCall,
  PCRelativeAddressWithoutDestination,
  PCRelativeLoadWithoutDestination,
  PCRelativeLoadOfVariable,
  PCRelativeLoadInLargeFunction,
  BranchToPadding,
  BranchToNoCode,

  // Not all of the control flow of the function is known.
  CannotDisassemble,
  UnsupportedControlFlow,
  NoEndOfFunction,
  JumpTableNotAnalyzed,

  // A branch between the function and the code that stays in place may need
  // a stub, and the stub changes a register that the code relies on.
  BranchToScratchRegReader,
  CallerReadsScratchReg,
};

/// Return the text that describes \p Reason to the user.
StringRef getSkipReasonText(SkipReason Reason);

/// The functions that are skipped, counted by reason.
class SkippedFunctions {
public:
  /// Number and size of functions.
  struct CodeSize {
    uint64_t NumFunctions{0};
    uint64_t Size{0};
  };

  /// Skip \p Function for \p Reason: the function is ignored from here on.
  void add(BinaryFunction &Function, SkipReason Reason);

  /// Return the functions that are skipped for \p Reason.
  CodeSize get(SkipReason Reason) const { return ByReason.lookup(Reason); }

  /// Return the number of functions that are skipped for any reason.
  uint64_t getNumFunctions() const { return NumFunctions; }

  /// Print a line for each reason, in the order in which the reasons were
  /// first given, with the share that the functions have in \p TotalSize
  /// bytes of code.
  void print(raw_ostream &OS, uint64_t TotalSize) const;

private:
  MapVector<SkipReason, CodeSize> ByReason;
  uint64_t NumFunctions{0};
};

} // namespace bolt
} // namespace llvm

#endif
