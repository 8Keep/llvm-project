// Check that an instrumented arm64 Mach-O executable keeps the exception tables
// of its original and of its new code, and that it writes its profile at
// exit(). A constructor calls through a function pointer before LC_MAIN. Both
// it and main reach mark; only main is guaranteed to record the indirect
// target. The program throws across a cleanup and calls exit instead of
// returning, so a flush that happens only when main returns fails the test.

// REQUIRES: bolt-runtime-darwin-arm64
// RUN: %clang %macho_cflags -O2 -fno-optimize-sibling-calls -c %s -o %t.o
// RUN: %macho_lld_nopad -headerpad 0x100000 -lc++abi %S/Inputs/instrument-exit.tbd %t.o -o %t.exe
// RUN: llvm-nm --undefined-only %t.exe | FileCheck %s --check-prefix=IMPORT
// RUN: rm -f %t.fdata
// RUN: %macho_bolt %t.exe -o %t.instr -instrument --instrumentation-file=%t.fdata
// RUN: llvm-objdump --macho --unwind-info %t.instr | FileCheck %s --check-prefix=EH

// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ \
// RUN:   %t.exe > %t.orig && FileCheck %s --check-prefix=OUTPUT < %t.orig && \
// RUN:   %python %S/Inputs/instrument-verify.py %t.exe %t.instr && %t.instr > %t.out && diff %t.orig %t.out && \
// RUN:   FileCheck %s --check-prefix=FDATA < %t.fdata && \
// RUN:   llvm-bolt %t.exe -o %t.opt -data %t.fdata --reorder-blocks=ext-tsp --reorder-functions=cdsort --split-functions --split-eh --print-cfg --print-only=_mark > %t.log && \
// RUN:   FileCheck %s --check-prefix=PROFILE < %t.log && \
// RUN:   %python %S/Inputs/instrument-verify.py %t.opt && %t.opt > %t.opt.out && diff %t.orig %t.opt.out %}

// IMPORT: {{^}}_atexit{{$}}
// Original and relocated cleanup and catch sites must all have LSDAs.
// EH: LSDA descriptors:
// EH-COUNT-4: function offset={{0x[0-9a-f]+}}, LSDA offset={{0x[0-9a-f]+}}
// EH: Second level indices:
// OUTPUT: caught; cleanup ran
// OUTPUT-NEXT: exiting
// FDATA: {{^}}1 _invoke {{[0-9a-f]+}} 1 _mark 0 0 {{[12]}}{{$}}
// PROFILE: Binary Function "_mark" after building cfg
// PROFILE: Exec Count : 2{{$}}
// PROFILE: Profile Acc : 100.0%

extern "C" int atexit(void (*)());
extern "C" void exit(int) __attribute__((noreturn));
extern "C" int puts(const char *);

static int marks, cleanups;
extern "C" __attribute__((noinline)) void mark() { ++marks; }
void (*volatile callback)() = mark;
extern "C" __attribute__((noinline)) void invoke() { callback(); }
struct Startup {
  Startup() { invoke(); }
} startup;

__attribute__((noinline)) void raise_int(int x) { throw x; }
__attribute__((noinline)) void with_cleanup(int x) {
  struct Guard {
    ~Guard() { ++cleanups; }
  } guard;
  raise_int(x);
}

static void at_exit() { puts("exiting"); }
int main(int argc, char **) {
  if (atexit(at_exit))
    return 1;
  invoke();
  try {
    with_cleanup(argc);
  } catch (int x) {
    if (x == 1 && marks == 2 && cleanups == 1) {
      puts("caught; cleanup ran");
      exit(0);
    }
  }
  return 2;
}
