// Check that BOLT treats a call to a function of the system libraries that
// does not return, like abort(), as the end of a path in an arm64 Mach-O
// executable. A compiler ends a function with such a call, and BOLT adds a
// branch to the code after the function for the case that the call returns.
// Where the new code may be out of the reach of a branch, a function with a
// branch to code that can read x16 is skipped, and the added branch must not
// count: BOLT identifies the call by the name of its import stub.
//
// The zero-fill data puts the new code where a branch to the original code
// may need a long-jump stub by BOLT's bound, while the original entries still
// reach the new code. With --macho-indirect-targets-read-x16=branches BOLT
// assumes that the code that a branch through a register goes to reads x16:
// through(), the function after checked(), has such a branch.

// RUN: %clang %macho_cflags -O2 -c %s -o %t.o
// RUN: %macho_lld %t.o -o %t.exe
// RUN: llvm-objdump -d --no-show-raw-insn %t.exe \
// RUN:   | FileCheck %s --check-prefix=INPUT
// RUN: llvm-bolt %t.exe -o %t.bolt -v=2 \
// RUN:   --macho-indirect-targets-read-x16=branches | FileCheck %s
// RUN: llvm-objdump -d --no-show-raw-insn %t.bolt \
// RUN:   | FileCheck %s --check-prefix=CODE

// The call to the import stub of abort() is the last instruction of
// checked(), and through() follows it.
// INPUT:       <_checked>:
// INPUT:         bl 0x[[#%x,STUB:]]
// INPUT-EMPTY:
// INPUT-NEXT:  <_through>:
// INPUT:         br x
// INPUT:       <_twice>:
// INPUT:         b 0x{{[0-9a-f]+}} <_through>
// INPUT:       <__stubs>:
// INPUT-NEXT:  [[#STUB]]:

// twice() branches to through() and is skipped; checked() is not.
// CHECK-NOT: _checked {{.*}}: branch to code that can read x16
// CHECK:     BOLT-INFO: _twice {{.*}}: branch to code that can read x16
// CHECK-NOT: _checked {{.*}}: branch to code that can read x16

// CODE:      <_checked>:
// CODE-NEXT:   b 0x{{[0-9a-f]+}} <_checked>
// CODE:      <_twice>:
// CODE-NEXT:   lsl w1, w1, #1

void abort(void) __attribute__((noreturn));

char gap[0x7fd0000];

__attribute__((noinline)) int checked(int x) {
  if (x < 0)
    abort();
  return x + 1;
}

__attribute__((noinline)) int through(int (*f)(int), int x) { return f(x); }

__attribute__((noinline)) int twice(int (*f)(int), int x) {
  return through(f, 2 * x);
}

int main(int argc, char **argv) {
  return twice((int (*)(int))argv[1], checked(argc)) + 1;
}
