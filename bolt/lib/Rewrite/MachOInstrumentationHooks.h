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
// routine runs when the original entry returns, and when the image calls
// exit() through a stub: a wrapper that the stub is redirected to calls the
// exit routine first.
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

/// The function of the system library that a stub is for.
enum class ExitStubKind : uint8_t {
  /// exit() of the C library, the symbol _exit. It runs the exit handlers.
  Exit,
  /// _exit() of POSIX, the symbol __exit. It ends the process at once.
  PosixExit,
};

/// A stub of the image for the function exit() or _exit() of the system
/// library, and the pointer that the stub loads the address of the function
/// from.
struct ExitStub {
  /// Unslid address of the stub: adrp x16; ldr x16; br x16. Replacing its first
  /// instruction with a branch redirects the calls to exit().
  uint64_t Address = 0;
  /// Unslid address of the pointer, a multiple of 8.
  uint64_t Pointer = 0;
  /// True if dyld binds the pointer when the stub is used for the first time
  /// (lazy binding). Until then it points to the code of the stub helper that
  /// makes dyld bind it; that code was checked to depend on nothing but sp
  /// and the arguments of exit().
  bool IsLazy = false;
  /// "segment,section" of the stub and of the pointer.
  std::string Section;
  std::string PointerSection;
  /// The function that the stub is for, and the name of its symbol.
  ExitStubKind Kind = ExitStubKind::Exit;
  std::string Symbol;
};

/// The mechanism that makes the exit routine of the runtime run when the
/// process exits.
enum class ExitHookMode : uint8_t {
  /// Nothing. The startup stub calls the exit routine when the original entry
  /// returns; a call to exit() does not run it.
  ReturnFromMain,
  /// The startup stub registers the exit routine with atexit or __cxa_atexit.
  Registration,
  /// Wrappers of the stubs of exit() call the exit routine, and the startup
  /// stub calls it when the original entry returns.
  ExitWrappers,
};

/// The way in which the exit routine of the runtime is called, decided from the
/// image and from whether a wrapper of _exit() is requested. The modes exclude
/// each other: the exit routine is never registered and called by a wrapper of
/// exit() as well. A wrapper of _exit() is used with a registered exit routine
/// too, as _exit() does not run it.
struct ExitHookPlan {
  ExitHookMode Mode = ExitHookMode::ReturnFromMain;
  /// The import for buildStartupStub(), in every mode. It is usable in the
  /// mode Registration only.
  ExitImport Import;
  /// The stubs for which a wrapper is planned, one each. Only a stub that is
  /// redirected reaches its wrapper. In the mode ExitWrappers these are the
  /// stubs of exit() and, if they were requested, of _exit(): at least one. In
  /// the mode Registration these are the stubs of _exit() that were requested,
  /// and there can be none. Empty in the mode ReturnFromMain.
  std::vector<ExitStub> ExitStubs;
  /// Notes on what was found about exit() and _exit() but is not used and why,
  /// and on the calls to them that the wrappers do not see. Nothing about
  /// exit() in the mode Registration. Import.Notes has the same for the
  /// registration.
  std::vector<std::string> Notes;

  /// Size of the startup stub and of the wrappers together.
  uint64_t getCodeSize() const;

  /// One line that says what makes the exit routine run.
  std::string describe() const;
};

/// Decide how the exit routine of the runtime of \p Obj is called.
///
/// An import of atexit or __cxa_atexit is preferred, see findExitImport().
/// Without one the stubs of exit() are used: the symbol _exit, not __exit,
/// which is the function _exit() that ends the process without running
/// anything. A stub is only used if the same holds as for a stub of atexit:
/// an undefined external symbol with the two-level library ordinal of the
/// system library, an entry of a stubs section with the code that linkers
/// emit, which loads a symbol pointer of the same symbol, and bind
/// information that binds that pointer to the symbol without competing writes
/// (see findExitImport() for the allowed lazy rebase). The symbol must not be a
/// weak import, and a pointer that is bound lazily has to point to a stub
/// helper with the code that linkers emit. Everything else is left alone and
/// reported in the notes; nothing is looked up by name only.
///
/// The wrappers see the calls to exit() that the image makes through these
/// stubs. They do not see exit() called by another image, through a pointer to
/// exit(), or by the system when the last thread ends.
///
/// With \p IncludePosixExit the stubs of _exit(), the symbol __exit, are
/// searched for in the same way and added to the stubs of the plan, even when
/// the exit routine is registered: neither a registered exit routine nor a
/// wrapper of exit() runs when the image calls _exit(). The wrapper cannot
/// distinguish _exit() in ordinary code from _exit() in a signal handler or a
/// vfork() child before exec. Profile dumps are not async-signal-safe and must
/// not run in a child that shares its parent's address space.
///
/// An ordinary fork() child inherits the counters. Use
/// --instrumentation-file-append-pid to preserve a separate snapshot for each
/// process; otherwise the last successful dump replaces the same file. The
/// file is published atomically, but sampling its counters is not a
/// transaction. Without \p IncludePosixExit the symbol __exit is ignored.
ExitHookPlan planExitHook(object::MachOObjectFile &Obj,
                          bool IncludePosixExit = false);

/// Size of a wrapper of a stub of exit() in bytes. It does not depend on the
/// addresses.
uint64_t getExitWrapperSize();

struct ExitWrapper {
  /// The wrapper: getExitWrapperSize() bytes. The code is followed by brk
  /// instructions up to that size.
  SmallVector<uint8_t, 0> Bytes;
  /// Size of the code at the start of Bytes.
  uint32_t CodeSize = 0;
  /// Unwind states of the code in address order, without gaps,
  /// as for the startup stub: a frame record that x29 points to while the
  /// exit routine runs, and the state of the caller of exit() before and
  /// after that.
  SmallVector<StubUnwindRange, 8> Unwind;
};

/// Create the wrapper of \p Stub, a stub of exit() or of _exit(), for the
/// address \p Address. \p Fini is the exit routine, void fini(void). Both are
/// unslid addresses of the output image, multiples of 4, and \p Fini and the
/// pointer of the stub have to be less than 4 GiB away from the wrapper.
///
/// The caller redirects the stub by replacing its first instruction with a
/// branch to the wrapper, directly or through code that enters the wrapper
/// with sp, x0, x29, x30 and the callee-saved registers as they were at the
/// stub. The wrapper never branches to the stub. It
///   1. saves x0, x29 and x30 in a frame of 32 bytes,
///   2. calls Fini,
///   3. restores x0, x29, x30 and sp,
///   4. ends like the stub: adrp x16; ldr x16; br x16 with the pointer of the
///      stub. So exit() or the stub helper is entered as by the stub, with
///      the pointer in x16.
/// It never writes below sp, keeps sp aligned to 16 bytes, uses x16 as the
/// only other register and makes no system calls. Of the registers that
/// Fini may change, exit() and the stub helper read none.
///
/// The exit routine has to tolerate what a registered routine never sees: a
/// call before the setup routine ran (exit() in an initializer of the image),
/// and a second call (exit() called again by an exit handler, or by two
/// threads).
Expected<ExitWrapper> buildExitWrapper(const ExitStub &Stub, uint64_t Address,
                                       uint64_t Fini);

/// The int(void) input hook tail-calls the runtime and returns its status.
inline constexpr uint64_t ManualWrapperSize = 12;
Expected<ExitWrapper> buildManualWrapper(uint64_t Address, uint64_t Runtime);

} // namespace macho_hooks
} // namespace bolt
} // namespace llvm

#endif
