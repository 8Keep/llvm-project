// Check that BOLT reads an arm64 Mach-O image that is compiled from C, prints
// its sections, and creates no output file: it cannot rewrite the image yet.

// RUN: %clang %macho_cflags -O2 -c %s -o %t.o
// RUN: %macho_lld %t.o -o %t.exe
// RUN: rm -f %t.out
// RUN: llvm-bolt %t.exe -o /dev/null --print-sections | FileCheck %s --check-prefix=INSPECT
// INSPECT: BOLT-INFO: __TEXT,__text,
// RUN: not llvm-bolt %t.exe -o %t.out 2>&1 | FileCheck %s --check-prefix=READONLY
// READONLY: arm64 Mach-O rewriting is not supported
// RUN: not ls %t.out

__attribute__((noinline)) int odd(int x) { return x * 3 + 1; }

__attribute__((noinline)) int even(int x) { return x / 2; }

int main(int argc, char **argv) {
  int x = argc + 25;
  int steps = 0;
  while (x != 1) {
    x = x & 1 ? odd(x) : even(x);
    ++steps;
  }
  return steps != 111;
}
