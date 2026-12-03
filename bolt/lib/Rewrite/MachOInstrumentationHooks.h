//===- MachOInstrumentationHooks.h - Mach-O startup hook --------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The code that makes an instrumented arm64 Mach-O executable call the
// instrumentation runtime: a stub that becomes the entry of the image
// (LC_MAIN). It calls the setup routine of the runtime, continues with the
// original entry, and calls the exit routine of the runtime when the original
// entry returns.
//
// The stub is position independent, contains no pointers and needs no dyld
// fixups.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_LIB_REWRITE_MACHOINSTRUMENTATIONHOOKS_H
#define BOLT_LIB_REWRITE_MACHOINSTRUMENTATIONHOOKS_H

#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/Error.h"
#include <cstdint>
#include <string>

namespace llvm {
namespace bolt {
namespace macho_hooks {

/// Size of the startup stub in bytes. It does not depend on the addresses, so
/// that the stub can be placed before they are known.
uint64_t getStartupStubSize();

/// Addresses that the startup stub uses. All are unslid addresses of the
/// output image, and code addresses are multiples of 4. An address has to be
/// less than 4 GiB away from the stub: the stub reaches code that is less
/// than 128 MiB away with a direct branch and everything else with adrp.
struct StartupStubAddresses {
  /// The address of the stub: file-backed memory of a segment that is
  /// readable and executable, getStartupStubSize() bytes.
  uint64_t Stub = 0;
  /// The original entry: int main(int, char **, char **, char **).
  uint64_t Main = 0;
  /// void setup(void) of the runtime. Called first, once.
  uint64_t Setup = 0;
  /// void fini(void) of the runtime, the exit routine. Called once, by the
  /// stub when Main returns.
  uint64_t Fini = 0;
};

/// A range of the stub and the compact unwind encoding that describes the
/// state of the stack while the program counter is in it.
struct StubUnwindRange {
  /// Offsets from the start of the stub.
  uint32_t Begin;
  uint32_t End;
  /// UNWIND_ARM64_MODE_FRAME, or UNWIND_ARM64_MODE_FRAMELESS with the size of
  /// the stack.
  uint32_t Encoding;
};

struct StartupStub {
  /// The stub: getStartupStubSize() bytes. The code is followed by brk
  /// instructions up to that size.
  SmallVector<uint8_t, 0> Bytes;
  /// Size of the code at the start of Bytes.
  uint32_t CodeSize = 0;
  /// Unwind states of the code in address order, without gaps.
  /// The frame of the stub is a frame record that x29 points to, with the
  /// saved arguments below it, and the stub changes no callee-saved register.
  /// Therefore a single entry with UNWIND_ARM64_MODE_FRAME for all of the
  /// code describes every call that the stub makes, which is what compilers
  /// emit. The ranges also describe the instructions that create and remove
  /// the frame, for unwinding from any instruction.
  SmallVector<StubUnwindRange, 12> Unwind;
};

/// Compact unwind encoding of the stub while it has its frame.
uint32_t getStartupStubFrameEncoding();

/// Create the startup stub.
///
/// The stub runs as the entry of the image, with the arguments and the return
/// address that dyld passes to main:
///   1. It saves x0-x8 and the return address in a frame of 96 bytes.
///   2. It calls Setup.
///   3. It restores x0-x8, calls Main, calls Fini, and returns the result of
///      Main to dyld.
/// It uses x16 as the only other register, never writes below sp and keeps sp
/// aligned to 16 bytes. v0-v7 and x9-x17 are not preserved.
///
/// Fails if an address is missing, not aligned or out of the range of adrp.
Expected<StartupStub> buildStartupStub(const StartupStubAddresses &Addresses);

} // namespace macho_hooks
} // namespace bolt
} // namespace llvm

#endif
