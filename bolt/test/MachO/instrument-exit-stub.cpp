// Check which of the destructors that exit() runs are in the profile of an
// instrumented arm64 Mach-O executable. The exit routine of the runtime is
// registered with ___cxa_atexit when LC_MAIN is entered, and exit() runs the
// registrations in reverse order:
//  - `late` is a function-local static that main initializes. It is
//    registered after the exit routine and destroyed before it: its
//    destructor is in the profile.
//  - `early` is a namespace-scope object. Its initializer, and with it the
//    registration of its destructor, runs before LC_MAIN, so it is destroyed
//    after the profile is written. The destructor runs (it prints the final
//    count), but it is not in the profile. This is a known limit, not a
//    property to rely on.
// tick() runs 7 times before the profile is written and 9 times in all.

// REQUIRES: bolt-runtime-darwin-arm64
// RUN: %clang %macho_cflags -O2 -fno-optimize-sibling-calls -fno-threadsafe-statics -c %s -o %t.o
// RUN: %macho_lld_nopad -headerpad 0x100000 %S/Inputs/instrument-exit-stub.tbd %t.o -o %t.exe
// RUN: llvm-nm --undefined-only %t.exe | FileCheck %s --check-prefix=IMPORTS --implicit-check-not=_exit
// RUN: rm -f %t.fdata %t.instr
// RUN: %macho_bolt %t.exe -instrument --instrumentation-file=%t.fdata -o %t.instr 2>&1 | \
// RUN:   FileCheck %s --check-prefix=REGISTERED --implicit-check-not='exit stub'
// RUN: %python %S/Inputs/instrument-exit-stub-check.py layout llvm-objdump %t.exe %t.instr

// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ \
// RUN:   %python %S/Inputs/instrument-verify.py %t.exe %t.instr && \
// RUN:   %t.exe > %t.orig && FileCheck %s --check-prefix=OUTPUT < %t.orig && \
// RUN:   %t.instr > %t.out && diff %t.orig %t.out && \
// RUN:   %python %S/Inputs/instrument-exit-stub-check.py profile %t.fdata _main:_use=2 _use:_tick=2 \
// RUN:     _use:_late_ctor_body=1 _late_ctor_body:_tick=1 _early_ctor_body:_tick=1 \
// RUN:     _late_dtor_body:_tick=3 --never _early_dtor_body && \
// RUN:   FileCheck %s --check-prefix=FDATA < %t.fdata && \
// RUN:   llvm-bolt %t.exe -data %t.fdata -o %t.opt --reorder-blocks=ext-tsp --reorder-functions=cdsort \
// RUN:     --split-functions --print-cfg --print-only='^_(tick|late_dtor_body)$' > %t.log && \
// RUN:   FileCheck %s --check-prefix=PGO < %t.log && \
// RUN:   %python %S/Inputs/instrument-verify.py %t.opt && %t.opt > %t.opt.out && diff %t.orig %t.opt.out %}

// IMPORTS: ___cxa_atexit
// REGISTERED: BOLT-INFO: Mach-O instrumentation: {{.*}}registered with ___cxa_atexit of /usr/lib/libSystem.B.dylib
// OUTPUT: main returns ticks=4
// OUTPUT-NEXT: late destroyed ticks=7
// OUTPUT-NEXT: early destroyed ticks=9
// The destructor of `late` is entered once, from the function that exit() calls.
// FDATA: {{^}}1 {{.*}}Late{{.*}} {{[0-9a-f]+}} 1 _late_dtor_body 0 0 1{{$}}
// PGO: Binary Function "_tick" after building cfg
// PGO: Exec Count : 7{{$}}
// PGO: Binary Function "_late_dtor_body" after building cfg
// PGO: Exec Count : 1{{$}}

extern "C" int printf(const char *, ...);

static volatile unsigned ticks;

extern "C" __attribute__((noinline)) void tick() { ticks = ticks + 1; }

extern "C" __attribute__((noinline)) void early_ctor_body() { tick(); }
extern "C" __attribute__((noinline)) void early_dtor_body() {
  tick();
  tick();
  printf("early destroyed ticks=%u\n", (unsigned)ticks);
}
extern "C" __attribute__((noinline)) void late_ctor_body() { tick(); }
extern "C" __attribute__((noinline)) void late_dtor_body() {
  tick();
  tick();
  tick();
  printf("late destroyed ticks=%u\n", (unsigned)ticks);
}

struct Early {
  Early() { early_ctor_body(); }
  ~Early() { early_dtor_body(); }
};
struct Late {
  Late() { late_ctor_body(); }
  ~Late() { late_dtor_body(); }
};

Early early;

extern "C" __attribute__((noinline)) void use() {
  static Late late;
  tick();
}

int main() {
  use();
  use();
  printf("main returns ticks=%u\n", (unsigned)ticks);
  return 0;
}
