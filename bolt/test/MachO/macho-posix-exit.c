// Check that --macho-instrument-posix-exit also covers the continuing child of
// a plain fork, not just an exec'ed image. With the default instrumentation
// neither process writes a profile when it calls _exit.
// REQUIRES: system-darwin, bolt-runtime-darwin-arm64
// REQUIRES: host={{(aarch64|arm64)-.*}}
// RUN: xcrun --sdk macosx cc -arch arm64 -mmacosx-version-min=13.0 -O2 \
// RUN:   -fno-optimize-sibling-calls -Wl,-headerpad,0x8000 %s -o %t.exe
// RUN: %macho_bolt %t.exe -instrument --instrumentation-file=%t.off -o %t.default
// RUN: %python %S/Inputs/macho-posix-exit.py %t.default %t.off default
// RUN: llvm-objcopy --dump-section __TEXT,__stubs=%t.stubs.exe %t.exe %t.scratch
// RUN: llvm-objcopy --dump-section __TEXT,__stubs=%t.stubs.default %t.default %t.scratch
// RUN: cmp %t.stubs.exe %t.stubs.default
// RUN: %macho_bolt %t.exe -instrument --macho-instrument-posix-exit \
// RUN:   --instrumentation-file=%t.pid --instrumentation-file-append-pid -o %t.opt | FileCheck %s
// RUN: %python %S/Inputs/instrument-verify.py %t.opt
// RUN: %python %S/Inputs/macho-posix-exit.py %t.opt %t.pid per-pid
// RUN: llvm-objcopy --dump-section __TEXT,__stubs=%t.stubs.opt %t.opt %t.scratch
// RUN: not cmp -s %t.stubs.exe %t.stubs.opt
// CHECK: Mach-O POSIX _exit stub redirects: 1 direct, 0 via branch islands

#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

__attribute__((noinline)) void mark(void) { __asm__ volatile("" ::: "memory"); }
static void (*volatile Callback)(void) = mark;
__attribute__((noinline)) void parent_mark(void) { Callback(); }
__attribute__((noinline)) void child_mark(void) { Callback(); }

int main(void) {
  parent_mark();
  pid_t P = fork();
  if (!P) {
    child_mark();
    // PID reported over a pipe; _exit deliberately doesn't flush stdio.
    pid_t Child = getpid();
    if (write(1, &Child, sizeof(Child)) != sizeof(Child))
      _exit(91);
    _exit(7);
  }
  int Status = 0;
  if (P == -1 || waitpid(P, &Status, 0) != P || !WIFEXITED(Status) ||
      WEXITSTATUS(Status) != 7)
    _exit(92);
  parent_mark();
  _exit(3);
}
