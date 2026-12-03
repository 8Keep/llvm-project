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
// (LC_MAIN). It calls the setup routine of the runtime, makes the exit routine
// of the runtime run when the process exits, and continues with the original
// entry.
//
// The stub is position independent, contains no pointers and needs no dyld
// fixups. To register the exit routine it calls atexit or __cxa_atexit through
// an import that the image already has. Without such an import the exit
// routine only runs when the original entry returns.
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_LIB_REWRITE_MACHOINSTRUMENTATIONHOOKS_H
#define BOLT_LIB_REWRITE_MACHOINSTRUMENTATIONHOOKS_H

#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/Error.h"
#include <cstdint>
#include <string>
#include <vector>

namespace llvm {
namespace object {
class MachOObjectFile;
} // namespace object

namespace bolt {
namespace macho_hooks {

/// A function of libSystem that registers a routine to run at exit().
enum class ExitFunction : uint8_t {
  None,
  /// int atexit(void (*)(void))
  AtExit,
  /// int __cxa_atexit(void (*)(void *), void *, void *)
  CxaAtExit,
};

/// The way in which code of the image reaches an imported function.
enum class ImportAccess : uint8_t {
  None,
  /// A stub of a S_SYMBOL_STUBS section: call it.
  Stub,
  /// A pointer of a S_NON_LAZY_SYMBOL_POINTERS section that dyld binds when
  /// it loads the image: load it and call the result.
  NonLazyPointer,
};

/// An import of the image that the startup stub can use to register the exit
/// routine.
struct ExitImport {
  ExitFunction Function = ExitFunction::None;
  ImportAccess Access = ImportAccess::None;
  /// Unslid address of the stub or of the pointer.
  uint64_t Address = 0;
  /// Name of the imported symbol, as in the symbol table.
  std::string Symbol;
  /// Install name of the library that the symbol is bound to.
  std::string Library;
  /// "segment,section" that contains Address.
  std::string Section;
  /// The reason why the image has no usable import, and the imports that were
  /// found but not used. For messages to the user.
  std::vector<std::string> Notes;

  /// Return false if the image has no import through which the exit routine can
  /// be registered: the startup stub then only runs the routine when the
  /// original entry returns. The plan can still have wrappers of exit() and
  /// _exit() that run it.
  bool isUsable() const { return Access != ImportAccess::None; }

  /// One line that says what the startup stub does about the exit routine.
  std::string describe() const;
};

/// Find the import of atexit or __cxa_atexit that the startup stub of \p Obj
/// can use. The result is not usable if there is none.
///
/// An import is only used if all of this holds:
///  - the symbol table has an undefined external symbol _atexit or
///    ___cxa_atexit with a two-level library ordinal of
///    /usr/lib/libSystem.B.dylib (or of the library that implements it,
///    /usr/lib/system/libsystem_c.dylib),
///  - the indirect symbol table assigns that symbol to an entry of a stubs
///    section or of a section with non-lazy pointers,
///  - for a stub: it has the code that linkers emit (adrp x16; ldr x16; br
///    x16) and loads a pointer that the indirect symbol table assigns to the
///    same symbol,
///  - the bind information that dyld uses (chained fixups or bind opcodes)
///    binds the pointer to that symbol of that library, with no addend. No
///    other fixup overlaps the pointer, except for a single classic rebase
///    of a lazy pointer to its verified stub-helper entry.
/// So a function of the image or of another library that only has the name is
/// never called. A lazy pointer is never read: only its stub knows how to use
/// it. A stub is preferred to a non-lazy pointer and atexit to __cxa_atexit.
/// A stub of a weak import is not used, as it cannot be called when the symbol
/// is missing; the stub checks a pointer that it loads.
///
/// \p Obj is not const because LLVM builds the tables that describe the bind
/// information when they are used.
ExitImport findExitImport(object::MachOObjectFile &Obj);

/// Size of the startup stub in bytes. It depends neither on the import nor on
/// the addresses, so that the stub can be placed before either is known.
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
  /// void fini(void) of the runtime, the exit routine. Called once: by exit()
  /// if it was registered, otherwise by the stub when Main returns.
  uint64_t Fini = 0;
  /// Address of the Mach-O header of the image. Only used as the last argument
  /// of __cxa_atexit, which is a null pointer if this is 0.
  uint64_t DsoHandle = 0;
  /// Optional void helper(void) of the runtime that reports to the user that
  /// the exit routine could not be registered when the process started, and
  /// that the stub only runs it if Main returns. Called once in that case,
  /// after Setup and before Main, and has to return. The stub makes no system
  /// calls, so without the helper nothing reports this.
  uint64_t RegistrationFailed = 0;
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
  /// True if the stub registers Fini with the import. It then continues with
  /// a tail call to Main, so that it is not on the stack while Main runs.
  /// False if it calls Main, and Fini after Main returned.
  bool RegistersExitRoutine = false;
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

/// Create the startup stub for an image with the import \p Import, which is
/// the result of findExitImport() or a default-constructed ExitImport for a
/// stub that does not register the exit routine.
///
/// The stub runs as the entry of the image, with the arguments and the return
/// address that dyld passes to main:
///   1. It saves x0-x8 and the return address in a frame of 96 bytes.
///   2. It calls Setup.
///   3. With a usable import it calls atexit(Fini) or
///      __cxa_atexit(Fini, nullptr, DsoHandle). If that returns 0, it restores
///      x0-x8, x29, x30 and sp and branches to Main (a tail call). If it does
///      not return 0, or if the pointer of a missing weak import is null, it
///      calls RegistrationFailed (if not 0) and continues with 4.
///   4. It restores x0-x8, calls Main, calls Fini, and returns the result of
///      Main to dyld.
/// It uses x16 as the only other register, never writes below sp and keeps sp
/// aligned to 16 bytes. v0-v7 and x9-x17 are not preserved.
///
/// Fails if an address is missing, not aligned or out of the range of adrp.
Expected<StartupStub> buildStartupStub(const ExitImport &Import,
                                       const StartupStubAddresses &Addresses);

/// The mechanism that makes the exit routine of the runtime run when the
/// process exits.
enum class ExitHookMode : uint8_t {
  /// Nothing. The startup stub calls the exit routine when the original entry
  /// returns; a call to exit() does not run it.
  ReturnFromMain,
  /// The startup stub registers the exit routine with atexit or __cxa_atexit.
  Registration,
};

/// The way in which the exit routine of the runtime is called, decided from the
/// image alone.
struct ExitHookPlan {
  ExitHookMode Mode = ExitHookMode::ReturnFromMain;
  /// The import for buildStartupStub(), in every mode. It is usable in the
  /// mode Registration only.
  ExitImport Import;

  /// One line that says what makes the exit routine run.
  std::string describe() const;
};

/// Decide how the exit routine of the runtime of \p Obj is called.
///
/// An import of atexit or __cxa_atexit is used, see findExitImport().
ExitHookPlan planExitHook(object::MachOObjectFile &Obj);

} // namespace macho_hooks
} // namespace bolt
} // namespace llvm

#endif
