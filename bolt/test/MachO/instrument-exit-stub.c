// An image that calls exit() and imports neither atexit nor __cxa_atexit can
// only write its profile on exit() through its own stub of exit(). Check
// that the stub is redirected (directly, or through a branch island when the
// new code is 200 MiB away), for a non-lazy and for a lazy pointer, that no
// import is added, and that the profile has what ran before the exit.
//
// POSIX _exit() (Mach-O __exit) does not write the profile by default: its stub
// stays as it is, and an image that only has that one gets nothing redirected.
// With --macho-instrument-posix-exit its stub is redirected too. With atexit
// the registration is used instead and the stub of exit() is left alone, so
// that the profile is written after the handlers that the program registers
// later.

// REQUIRES: bolt-runtime-darwin-arm64
// DEFINE: %{cc} = %clang %macho_cflags -O2 -fno-unroll-loops -fno-optimize-sibling-calls
// DEFINE: %{link} = %macho_lld_nopad -headerpad 0x100000 %S/Inputs/instrument-exit-stub.tbd
// RUN: %{cc} -c %s -o %t.o
// RUN: %{cc} -DPOSIX_ONLY -c %s -o %t.posix.o
// RUN: %{cc} -DUSE_ATEXIT -c %s -o %t.atexit.o
// RUN: %clang %macho_cflags -c %S/Inputs/instrument-exit-stub-gap.s -o %t.gap.o
// RUN: %{link} -fixup_chains %t.o -o %t.chained
// RUN: %{link} -no_fixup_chains %t.o -o %t.lazy
// RUN: %{link} -fixup_chains %t.o %t.gap.o -o %t.gap
// RUN: %{link} -fixup_chains %t.posix.o -o %t.posix
// RUN: %{link} -no_fixup_chains %t.atexit.o -o %t.atexit
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ xcrun --sdk macosx cc -arch arm64 -mmacosx-version-min=13.0 \
// RUN:   -Wl,-headerpad,0x100000 %t.o -o %t.apple %}
// RUN: llvm-nm --undefined-only %t.chained > %t.chained.imports
// RUN: FileCheck %s --check-prefix=IMPORTS < %t.chained.imports
// RUN: FileCheck %s --check-prefix=NOIMPORT < %t.chained.imports
// RUN: llvm-objdump --macho --lazy-bind %t.lazy | FileCheck %s --check-prefix=LAZY

// DEFINE: %{input} = %t.chained
// DEFINE: %{bolt} = rm -f %{input}.instr && %macho_bolt %{input} -instrument \
// DEFINE:   --instrumentation-file=%{input}.fdata -o %{input}.instr > %{input}.log 2>&1
// DEFINE: %{check} = %python %S/Inputs/instrument-exit-stub-check.py
// DEFINE: %{layout} = %{check} layout llvm-objdump %{input} %{input}.instr
// DEFINE: %{calls} = %{check} profile %{input}.fdata _main:_tick=5 _main:_outer=1 \
// DEFINE:   _outer:_tick=1 _outer:_inner=1 _inner:_tick=1 _inner:_leave=1
// DEFINE: %{verify} = %python %S/Inputs/instrument-verify.py
// DEFINE: %{absent} = %python -c "import os, sys; sys.exit(os.path.lexists(sys.argv[1]))" %{input}.fdata
// DEFINE: %{hooked} = FileCheck %s --check-prefixes=STUB,DIRECT \
// DEFINE:   --implicit-check-not='profiles are written' < %{input}.log
// The original and the instrumented image exit with 3 and print the same,
// including the line that only exit() of the C library flushes.
// DEFINE: %{native-exit} = %{verify} %{input} %{input}.instr && \
// DEFINE:   %{check} run 3 %{input}.orig %{input} exit && \
// DEFINE:   FileCheck %s --check-prefix=EXIT-OUT < %{input}.orig && \
// DEFINE:   rm -f %{input}.fdata && %{check} run 3 %{input}.out %{input}.instr exit && \
// DEFINE:   diff %{input}.orig %{input}.out && %{calls} _leave:_tick=1

// RUN: %{bolt} && %{hooked} && %{layout} _exit
// RUN: llvm-objdump --macho --syms %{input}.instr | FileCheck %s --check-prefix=SYMBOL
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %{native-exit} && \
// RUN:   llvm-bolt %{input} -data %{input}.fdata -o %{input}.opt --reorder-blocks=ext-tsp \
// RUN:     --reorder-functions=cdsort --split-functions --print-cfg --print-only=_tick > %{input}.opt.log && \
// RUN:   FileCheck %s --check-prefix=PGO < %{input}.opt.log && %{verify} %{input}.opt && \
// RUN:   %{check} run 3 %{input}.opt.out %{input}.opt exit && diff %{input}.orig %{input}.opt.out && \
// RUN:   rm -f %{input}.fdata && %{check} run 0 %{input}.out %{input}.instr && \
// RUN:   FileCheck %s --check-prefix=RETURN-OUT < %{input}.out && %{calls} _leave:_tick=2 && \
// RUN:   rm -f %{input}.fdata && %{check} run 4 %{input}.out %{input}.instr _exit && \
// RUN:   FileCheck %s --check-prefix=POSIX-OUT < %{input}.out && %{absent} %}

// The lazy pointer is bound by the first call, which is the one that exits.
// REDEFINE: %{input} = %t.lazy
// RUN: %{bolt} && %{hooked} && %{layout} _exit
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %{native-exit} %}

// The stubs and the stub helper of Apple's classic linker (ld64), which loads a
// pointer that is within 1 MiB with one instruction.
// RUN: %python %S/Inputs/classic-stubs.py %t.lazy %t.classic
// REDEFINE: %{input} = %t.classic
// RUN: llvm-objdump -d --no-show-raw-insn %{input} | FileCheck %s --check-prefix=CLASSIC
// RUN: %{bolt} && %{hooked} && %{layout} _exit
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %{native-exit} %}

// Stubs that load 32 bits of their pointers are not those of a linker:
// nothing is redirected, and no option is named that needs such a stub.
// RUN: %python %S/Inputs/classic-stubs.py %t.lazy %t.w16 w16
// REDEFINE: %{input} = %t.w16
// RUN: %{bolt} && %{layout}
// RUN: FileCheck %s --check-prefixes=RETURN-ONLY,WARN-DUMP < %{input}.log
// RUN: FileCheck %s --check-prefixes=NOSTUB,NOPOSIX < %{input}.log

// REDEFINE: %{input} = %t.gap
// REDEFINE: %{hooked} = FileCheck %s --check-prefixes=STUB,ISLAND \
// REDEFINE:   --implicit-check-not='profiles are written' < %{input}.log
// RUN: %{bolt} && %{hooked} && %{layout} _exit
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %{native-exit} %}

// REDEFINE: %{input} = %t.apple
// REDEFINE: %{hooked} = FileCheck %s --check-prefixes=STUB,DIRECT \
// REDEFINE:   --implicit-check-not='profiles are written' < %{input}.log
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %{bolt} && %{hooked} && %{layout} _exit %}
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %{native-exit} %}

// Only POSIX _exit: nothing is redirected, and nothing claims to be.
// REDEFINE: %{input} = %t.posix
// RUN: %{bolt} && %{layout}
// RUN: FileCheck %s --check-prefixes=RETURN-ONLY,WARN-BOTH < %{input}.log
// RUN: FileCheck %s --check-prefix=NOSTUB < %{input}.log
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %{verify} %{input}.instr && \
// RUN:   rm -f %{input}.fdata && %{check} run 4 %{input}.out %{input}.instr _exit && \
// RUN:   FileCheck %s --check-prefix=POSIX-OUT < %{input}.out && %{absent} && \
// RUN:   %{check} run 0 %{input}.out %{input}.instr && %{calls} _leave:_tick=2 %}

// The warning does not name an option that is in use.
// RUN: %macho_bolt %{input} -instrument --instrumentation-file=%{input}.fdata -o %{input}.opted \
// RUN:   --macho-instrument-posix-exit --instrumentation-dump-function=_dump_profile 2>&1 | \
// RUN:   FileCheck %s --check-prefix=OPTED --implicit-check-not='<symbol>' \
// RUN:   --implicit-check-not='--macho-instrument-posix-exit'

// atexit: the exit routine is registered first and runs last. The handler of
// the program does not see the profile yet, and its two calls are in it.
// REDEFINE: %{input} = %t.atexit
// RUN: %{bolt} && %{layout}
// RUN: FileCheck %s --check-prefix=ATEXIT --implicit-check-not='exit stub' < %{input}.log
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %{verify} %{input}.instr && \
// RUN:   rm -f %{input}.fdata && \
// RUN:   env EXIT_STUB_PROBE=%{input}.fdata %{check} run 3 %{input}.out %{input}.instr exit && \
// RUN:   FileCheck %s --check-prefix=HANDLER-OUT < %{input}.out && \
// RUN:   FileCheck %s --check-prefix=PROBE < %{input}.out.err && \
// RUN:   %{calls} _leave:_tick=1 _at_exit_handler:_tick=2 %}

// IMPORTS-DAG: {{^}}__exit{{$}}
// IMPORTS-DAG: {{^}}_exit{{$}}
// No name that the image imports has atexit in it.
// NOIMPORT-NOT: atexit
// LAZY: __DATA __la_symbol_ptr {{.*}} _exit{{$}}
// The five functions of the program and that of the gap object.
// ISLAND: BOLT-INFO: entry redirects: 0 direct, 6 via branch islands, 0 not redirected{{$}}
// STUB: BOLT-INFO: Mach-O instrumentation: {{.*}}when main returns{{.*}}exit(){{.*}}stub at 0x{{[0-9a-f]+}} in __TEXT,__stubs
// DIRECT: BOLT-INFO: Mach-O exit stub redirects: 1 direct, 0 via branch islands{{$}}
// ISLAND: BOLT-INFO: Mach-O exit stub redirects: 0 direct, 1 via branch islands{{$}}
// SYMBOL: {{^[0-9a-f]+}} l {{.*}} __BOLT,__text __bolt_instr_exit_stub.0{{$}}
// The warning is on the standard error, which is not buffered.
// RETURN-ONLY-DAG: BOLT-INFO: Mach-O instrumentation: {{.*}}only runs when main returns
// No line of such a run mentions a stub, and the warning of the first one
// does not name the option for POSIX _exit.
// NOSTUB-NOT: exit stub
// NOPOSIX-NOT: macho-instrument-posix-exit
// WARN-DUMP-DAG: BOLT-WARNING: Mach-O instrumentation: profiles are written only when main returns: no atexit import or exit() stub is usable, so exit() itself will not write a final profile. --instrumentation-dump-function=<symbol> replaces a dedicated int(void) function with a profile dump{{$}}
// WARN-BOTH-DAG: BOLT-WARNING: Mach-O instrumentation: profiles are written only when main returns: {{.*}} will not write a final profile. --instrumentation-dump-function=<symbol> replaces a dedicated int(void) function with a profile dump. --macho-instrument-posix-exit also writes one at _exit(); do not use it if a signal handler or a vfork child before exec calls _exit(){{$}}
// OPTED: BOLT-WARNING: Mach-O instrumentation: profiles are written only when main returns, or the image calls _exit() through a redirected stub, or the program calls _dump_profile: {{.*}} exit() itself will not write a final profile{{$}}
// CLASSIC: <__stubs>:
// CLASSIC-NEXT: nop
// CLASSIC-NEXT: ldr x16, 0x
// CLASSIC-NEXT: br x16
// CLASSIC: <__stub_helper>:
// CLASSIC-NEXT: adr x17, 0x
// CLASSIC-NEXT: nop
// CLASSIC-NEXT: stp x16, x17, [sp, #-0x10]!
// CLASSIC-NEXT: nop
// CLASSIC-NEXT: ldr x16, 0x
// CLASSIC-NEXT: br x16
// ATEXIT: BOLT-INFO: Mach-O instrumentation: {{.*}}registered with _atexit of /usr/lib/libSystem.B.dylib through the stub
// EXIT-OUT: raw
// EXIT-OUT-NEXT: before
// EXIT-OUT-EMPTY:
// RETURN-OUT: raw
// RETURN-OUT-NEXT: before
// RETURN-OUT-NEXT: after
// POSIX-OUT: raw
// POSIX-OUT-EMPTY:
// HANDLER-OUT: raw
// HANDLER-OUT-NEXT: handler
// HANDLER-OUT-NEXT: before
// PROBE: probe: absent
// PGO: Binary Function "_tick" after building cfg
// PGO: Exec Count : 8{{$}}
// PGO: Profile Acc : 100.0%

//   (no argument)  main returns                       status 0
//   exit           exit(3) three calls below main     status 3
//   _exit          _exit(4) at the same place         status 4
// puts() is buffered and write() is not: with the output in a file "before"
// only appears if exit() of the C library runs.
//
// BOLT counts basic blocks, not call sites: a call that follows a call that
// never returns in the same block would get the count of the block. So
// nothing is called after the nested call in outer() and inner(), and the
// second tick() of leave() is after the branches that select the exit.
// tick() runs 9 times if main returns and 8 times otherwise, plus 2 times in
// the handler.

int puts(const char *);
long write(int, const void *, unsigned long);
void _exit(int) __attribute__((noreturn));
#ifndef POSIX_ONLY
void exit(int) __attribute__((noreturn));
#endif
#ifdef USE_ATEXIT
int atexit(void (*)(void));
int access(const char *, int);
char *getenv(const char *);
static const char *probe;
#endif

static volatile unsigned ticks;

__attribute__((noinline)) void tick(void) { ticks = ticks + 1; }

#ifdef POSIX_ONLY
// What --instrumentation-dump-function replaces: nothing else is at its
// address, and the program does not call it.
__attribute__((noinline)) int dump_profile(void) { return -1; }
#endif

__attribute__((noinline)) void leave(int how) {
  tick();
#ifndef POSIX_ONLY
  if (how == 1)
    exit(3);
#endif
  if (how == 2)
    _exit(4);
  tick();
}

__attribute__((noinline)) void inner(int how) {
  tick();
  leave(how);
}

__attribute__((noinline)) void outer(int how) {
  tick();
  inner(how);
}

#ifdef USE_ATEXIT
// EXIT_STUB_PROBE names the profile: say whether it exists while exit() is
// still running the handlers.
__attribute__((noinline)) void at_exit_handler(void) {
  tick();
  tick();
  write(1, "handler\n", 8);
  if (probe) {
    if (access(probe, 0) == 0)
      write(2, "probe: present\n", 15);
    else
      write(2, "probe: absent\n", 14);
  }
}
#endif

int main(int argc, char **argv) {
  int how = 0;
  if (argc > 1)
    how = argv[1][0] == 'e' ? 1 : argv[1][0] == '_' ? 2 : 0;
#ifdef USE_ATEXIT
  probe = getenv("EXIT_STUB_PROBE");
  if (atexit(at_exit_handler))
    return 9;
#endif
  for (int i = 0; i < 5; ++i)
    tick();
  write(1, "raw\n", 4);
  puts("before");
  outer(how);
  puts("after");
  return 0;
}
