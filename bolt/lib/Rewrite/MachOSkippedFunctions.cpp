//===- bolt/Rewrite/MachOSkippedFunctions.cpp -----------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "bolt/Rewrite/MachOSkippedFunctions.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Utils/CommandLineOpts.h"
#include "llvm/Support/Format.h"

namespace llvm {
namespace bolt {

StringRef getSkipReasonText(SkipReason Reason) {
  switch (Reason) {
  case SkipReason::Excluded:
    return "excluded";
  case SkipReason::NotInProfileOrExcluded:
    return "not in the profile or excluded";
  case SkipReason::ReplacedByProfileDumpFunction:
    return "replaced by the requested profile dump function";
  case SkipReason::CodeOutsideOfTextSegment:
    return "code outside the __TEXT segment";
  case SkipReason::InteriorPointer:
    return "pointer in data to an address inside the function";
  case SkipReason::LoadOfFirstInstruction:
    return "a load of its first instruction";
  case SkipReason::DataInCode:
    return "data in code";
  case SkipReason::AddressOfSectionEnd:
    return "code or data with the address of the end of its section";
  case SkipReason::NoUnwindInfo:
    return "no unwind information";
  case SkipReason::NoUnwindInfoNoSymbol:
    return "no unwind information and no symbol";
  case SkipReason::NoUnwindInfoLoadOfBytes:
    return "no unwind information and a load of its bytes";
  case SkipReason::NoUnwindInfoNoCall:
    return "no unwind information and no call to it";
  case SkipReason::NoUnwindInfoNotInstructions:
    return "no unwind information and bytes that are not instructions";
  case SkipReason::DwarfUnwindInfoWithoutTableEntry:
    return "DWARF unwind information without an entry of the unwind table";
  case SkipReason::DwarfUnwindInfoNotCompact:
    return "DWARF unwind information that has no compact encoding";
  case SkipReason::UnwindInfoOfOtherFunction:
    return "unwind information of another function";
  case SkipReason::UnsupportedUnwindInfo:
    return "unsupported unwind information";
  case SkipReason::SeveralUnwindEntries:
    return "several unwind entries";
  case SkipReason::NoRoomInUnwindTable:
    return "no room in the unwind table";
  case SkipReason::UnsupportedExceptionTable:
    return "unsupported exception table";
  case SkipReason::UnknownPersonality:
    return "exception table for an unknown personality routine";
  case SkipReason::TooManyPersonalities:
    return "too many personality routines";
  case SkipReason::NoInstructions:
    return "no instructions";
  case SkipReason::UnsupportedInstruction:
    return "unsupported instruction";
  case SkipReason::PAuthWithInstructionAddress:
    return "a pac-ret+pc instruction or a pacm hint";
  case SkipReason::DebuggerTrap:
    return "debugger trap (brk #0xf000)";
  case SkipReason::InternalCall:
    return "internal call to a non-entry address in the same function";
  case SkipReason::PCRelativeAddressWithoutDestination:
    return "PC-relative address with the zero register as destination";
  case SkipReason::PCRelativeLoadWithoutDestination:
    return "PC-relative load with the zero register as destination";
  case SkipReason::PCRelativeLoadOfVariable:
    return "PC-relative load of a variable";
  case SkipReason::PCRelativeLoadInLargeFunction:
    return "PC-relative load of a constant in a large function";
  case SkipReason::BranchToPadding:
    return "branch to the padding that follows it";
  case SkipReason::BranchToNoCode:
    return "branch to an address without code";
  case SkipReason::CannotDisassemble:
    return "cannot be disassembled";
  case SkipReason::UnsupportedControlFlow:
    return "unsupported control flow";
  case SkipReason::NoEndOfFunction:
    return "no instruction that ends the function";
  case SkipReason::JumpTableNotAnalyzed:
    return "jump table that could not be analyzed";
  case SkipReason::BranchToScratchRegReader:
    return "branch to code that can read x16, which a long-jump stub changes";
  case SkipReason::CallerReadsScratchReg:
    return "a caller can read x16 after the call, and a long-jump stub changes "
           "x16";
  }
  llvm_unreachable("unknown reason");
}

void SkippedFunctions::add(BinaryFunction &Function, SkipReason Reason) {
  if (opts::Verbosity >= 2)
    Function.getBinaryContext().outs()
        << "BOLT-INFO: " << Function
        << " is skipped: " << getSkipReasonText(Reason) << '\n';
  CodeSize &Code = ByReason[Reason];
  ++Code.NumFunctions;
  Code.Size += Function.getSize();
  ++NumFunctions;
  if (!Function.isIgnored())
    Function.setIgnored();
}

void SkippedFunctions::print(raw_ostream &OS, uint64_t TotalSize) const {
  for (const auto &[Reason, Code] : ByReason)
    OS << "BOLT-INFO:   " << Code.NumFunctions << " functions ("
       << format("%.1f", 100.0 * Code.Size / std::max<uint64_t>(TotalSize, 1))
       << "% of the code) are skipped: " << getSkipReasonText(Reason) << '\n';
}

} // namespace bolt
} // namespace llvm
