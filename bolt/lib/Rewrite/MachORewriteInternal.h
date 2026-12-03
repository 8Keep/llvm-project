//===- MachORewriteInternal.h - Shared by the MachO rewriter ----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Declarations that the source files of MachORewriteInstance share and that are
// not members of the class: command line options, constants, and helper
// functions.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_LIB_REWRITE_MACHOREWRITEINTERNAL_H
#define BOLT_LIB_REWRITE_MACHOREWRITEINTERNAL_H

#include "bolt/Passes/EntryRedirect.h"
#include "bolt/Rewrite/MachOWriter.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Error.h"
#include <cstdint>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

namespace opts {

// Options of other parts of BOLT.
extern llvm::cl::opt<bool> Instrument;
extern llvm::cl::opt<bool> InstrumentCalls;

/// The functions without unwind information that the rewriter emits.
enum MachONoUnwindFunctionsType : char {
  NUF_NONE,   /// Functions without unwind information are skipped.
  NUF_CALLED, /// Emit the ones that are called by code that is emitted.
  NUF_ALL     /// Emit all of them.
};

// Options of the rewriter. MachORewriteInstance.cpp,
// MachORewriteInstrumentation.cpp and MachORewriteSelection.cpp define them.
extern llvm::cl::opt<bool> MachOAllowSectionless;
extern llvm::cl::opt<std::string> MachOInstrumentationDumpFunction;
extern llvm::cl::opt<bool> MachOInstrumentPartial;
extern llvm::cl::opt<bool> MachOInstrumentPosixExit;
extern llvm::cl::opt<MachONoUnwindFunctionsType> MachONoUnwindFunctions;
extern llvm::cl::opt<bool> MachOReuseUnwindEntries;

} // namespace opts

namespace llvm {
namespace bolt {

// Compact unwind encodings, see <mach-o/compact_unwind_encoding.h>.
enum : uint32_t {
  UnwindARM64ModeMask = 0x0F000000,
  UnwindARM64ModeFrameless = 0x02000000,
  UnwindARM64ModeDwarf = 0x03000000,
  UnwindARM64ModeFrame = 0x04000000,
  UnwindARM64DwarfSectionOffset = 0x00FFFFFF,
};

/// The bytes after the load commands that the branch islands of a large header
/// leave free.
constexpr uint64_t HeaderReserve = 256;

/// The address space that the segments of an image can take. The new code
/// refers to the code and the data of the image with fields of 32 bits: the
/// exception tables to the type information relative to themselves, the
/// unwind table to the code relative to the image.
constexpr uint64_t MaxImageSize = 0x70000000;

/// The rejection of the input or of the options by a step of
/// MachORewriteInstance::run(). run() prints "BOLT-ERROR: " and the message to
/// BOLT's output, which can be the file that --log-file names, and terminates
/// llvm-bolt. run() also terminates llvm-bolt for a fatal error of BOLT, and
/// returns every other error to its caller.
class RejectionError : public ErrorInfo<RejectionError> {
public:
  static char ID;

  explicit RejectionError(const Twine &Message) : Message(Message.str()) {}
  void log(raw_ostream &OS) const override;
  std::error_code convertToErrorCode() const override;

private:
  std::string Message;
};

// Defined in MachORewriteInstance.cpp.
Error createRejection(const Twine &Message);
/// Return the rejection for the error \p E of the step \p Step.
Error createRejection(StringRef Step, Error E);

/// An option, or a value of an option, that the rewriter does not support. \p
/// Requested says whether the command line requests it.
struct UnsupportedOption {
  StringRef Name;
  StringRef Reason;
  bool Requested;
};

/// Return the rejection for the first of \p Rules that the command line
/// requests: "-<name> <reason>", or the reason alone for a rule without a name.
Error rejectUnsupportedOptions(ArrayRef<UnsupportedOption> Rules);

/// Return \p E if it is a success or a rejection. Every other error is the
/// failure of a link: return the rejection for it.
Error rejectFailedLink(Error E);
std::string headerPadOption(const MachOWriter::LayoutPlan &Plan);

/// Return the linker option for \p Pad bytes of room after the load
/// commands.
std::string headerPadOption(uint64_t Pad);

/// Return a bound of the number of entries of the unwind table of an output:
/// the \p NumInputEntries entries of the table of the input, for each of
/// \p NumFragments fragments of new code an entry and one for a gap before
/// it, and eight for each of \p NumHooks pieces of code that the
/// rewriter adds, like the code that calls the instrumentation runtime and
/// a bank of branch islands, and for the ends of the table.
uint64_t getMaxUnwindEntries(uint64_t NumInputEntries, uint64_t NumFragments,
                             uint64_t NumHooks);

/// Return a bound of how far a link of the same objects with other room
/// after the load commands moves a section, apart from that room: less
/// than a page of \p PageSize bytes for each of \p NumSegments segments
/// and for a new one, and less than its alignment for each of the sections
/// with \p Alignments from the start of the image up to the section.
uint64_t getMaxRelinkShift(uint64_t PageSize, uint64_t NumSegments,
                           ArrayRef<uint64_t> Alignments);

/// Return the size in bytes of the bank of landings that the rewriter
/// reserves at the start of the new segment, before the copies; 0 if it
/// reserves none. \p NumFunctions functions with \p CodeSize bytes of
/// original code get a copy, and the header padding has room for
/// \p IslandRoom bytes of branch islands. The copies of that many functions
/// or of that much code can be larger than the reach of a branch, and a
/// landing after them is then out of reach of a branch to the first ones:
/// the bank is reserved for at least half of the reach of a branch in bytes
/// of code, or for one function for each 1024 bytes of that reach. It has a
/// landing for each function, and not more than there is room for islands.
uint64_t getLeadingLandingsSize(uint64_t NumFunctions, uint64_t CodeSize,
                                uint64_t IslandRoom,
                                const RawCodeHandler &RawCode);

/// Return the banks of landings for \p LandingAreas, the address and the
/// size of each. The copies start at \p LayoutStartAddress. The slots of the
/// bank that ends there are used from its high end, next to the copies; the
/// slots of a bank after the copies are used from its low end.
SmallVector<EntryRedirect::Bank, 2>
getLandingBanks(ArrayRef<std::pair<uint64_t, uint64_t>> LandingAreas,
                uint64_t LayoutStartAddress);

} // namespace bolt
} // namespace llvm

#endif
