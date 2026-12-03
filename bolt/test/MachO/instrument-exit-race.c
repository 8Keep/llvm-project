// Check that an instrumented arm64 Mach-O executable writes a complete profile
// when two threads call exit(): a competing exit() must not reach libc while
// another thread is still writing the profile. The program runs several times
// with a fresh path, so that an empty, partial, or missing dump cannot inherit
// a passing result.
// REQUIRES: system-darwin, bolt-runtime-darwin-arm64
// REQUIRES: host={{(aarch64|arm64)-.*}}
// RUN: xcrun --sdk macosx cc -arch arm64 -mmacosx-version-min=13.0 -O2 \
// RUN:   -fno-optimize-sibling-calls -Wl,-headerpad,0x8000 %s -o %t.exe
// RUN: %macho_bolt %t.exe -instrument --instrumentation-file=%t.fdata -o %t.instr | FileCheck %s
// RUN: %python %S/Inputs/instrument-verify.py %t.instr
// RUN: %python %S/Inputs/instrument-exit-race.py %t.instr %t.fdata
// CHECK: Mach-O exit stub redirects: 1 direct, 0 via branch islands

#include <pthread.h>
#include <stdlib.h>

static unsigned Ready;
static unsigned Go;
static unsigned Total;

__attribute__((noinline)) void tick(void) {
  __atomic_fetch_add(&Total, 1, __ATOMIC_RELAXED);
}

static void (*volatile Target)(void) = tick;

__attribute__((noinline)) void *runner(void *Unused) {
  Target();
  Target();
  Target();
  __atomic_fetch_add(&Ready, 1, __ATOMIC_RELEASE);
  while (!__atomic_load_n(&Go, __ATOMIC_ACQUIRE))
    ;
  exit(3);
}

int main(void) {
  pthread_t A, B;
  if (pthread_create(&A, 0, runner, 0) || pthread_create(&B, 0, runner, 0))
    return 2;
  while (__atomic_load_n(&Ready, __ATOMIC_ACQUIRE) != 2)
    ;
  __atomic_store_n(&Go, 1, __ATOMIC_RELEASE);
  exit(3);
}
