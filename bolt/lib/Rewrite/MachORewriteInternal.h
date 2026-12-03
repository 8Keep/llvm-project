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

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Error.h"
#include <cstdint>
#include <optional>
#include <string>
#include <system_error>

namespace opts {

/// The functions without unwind information that the rewriter emits.
enum MachONoUnwindFunctionsType : char {
  NUF_NONE,   /// Functions without unwind information are skipped.
  NUF_CALLED, /// Emit the ones that are called by code that is emitted.
  NUF_ALL     /// Emit all of them.
};

// Options of the rewriter. MachORewriteInstance.cpp and
// MachORewriteSelection.cpp define them.
extern llvm::cl::opt<MachONoUnwindFunctionsType> MachONoUnwindFunctions;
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

/// The bytes that the -headerpad value for a large header has for load
/// commands that another tool adds.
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

} // namespace bolt
} // namespace llvm

#endif
