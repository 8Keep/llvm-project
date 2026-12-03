// A section of the input can have the name of the section that BOLT adds for
// its branch islands, and no layout with a second section of that name can
// be planned. The branch islands are optional: such an image gets none, the
// entries that a direct branch reaches are redirected, and BOLT's output is
// written.
//
// The functions are 32 KiB apart and their new code is not, so that a branch
// reaches the new code from the last ones and not from the first ones.

// RUN: %clang %macho_cflags -O2 -c %s -o %t.o
// RUN: %macho_lld %t.o -o %t.exe
// RUN: llvm-readobj --sections %t.exe | FileCheck %s --check-prefix=INPUT
// RUN: %macho_bolt %t.exe -o %t.out | FileCheck %s
// RUN: llvm-readobj --sections %t.out | FileCheck %s --check-prefix=OUTPUT
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.out %}

// INPUT: Name: __bolt_islands
// INPUT-NEXT: Segment: __TEXT

// CHECK: BOLT-INFO: entry redirects: {{[1-8]}} direct, 0 via branch islands, {{[1-8]}} not redirected{{$}}
// CHECK-NEXT: BOLT-INFO: {{[1-8]}} entries: no branch island in reach of the original code
// CHECK-NEXT: BOLT-INFO: no entry of this image gets a branch island: no layout with a section for the branch islands can be planned for this image{{$}}

// OUTPUT: Name: __bolt_islands
// OUTPUT-NOT: Name: __bolt_islands
// OUTPUT: Segment: __BOLT

#define FUNCTION(N)                                                            \
  __attribute__((noinline, aligned(32768))) int f##N(int x) { return x - N; }
FUNCTION(0)
FUNCTION(1)
FUNCTION(2)
FUNCTION(3)
FUNCTION(4)
FUNCTION(5)
FUNCTION(6)
FUNCTION(7)

__attribute__((used, section("__TEXT,__bolt_islands")))
const unsigned long constant = 1;

// The new code is after the data, 128 MiB after the middle of the functions.
char gap[0x7fe0000];

int main(int argc, char **argv) {
  return f0(argc) + f1(argc) + f2(argc) + f3(argc) + f4(argc) + f5(argc) +
         f6(argc) + f7(argc) + gap[argc] + 20;
}
