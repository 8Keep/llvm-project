// Check which calls BOLT treats as calls that return when it looks for code
// that can read x16 in an arm64 Mach-O executable whose new code may be out
// of the reach of a branch. A function with a branch to other code can
// return with another x16, because that branch can go through a long-jump
// stub: the function is skipped if a caller can read x16 after the call. A
// call to a function that does not return has no code that runs after it.
//
// The zero-fill data puts the new code where a branch to the original code
// may need a long-jump stub by BOLT's bound, while the original entries still
// reach the new code. With --macho-indirect-targets-read-x16=branches BOLT
// assumes that the code that a branch through a register goes to reads x16.

// RUN: %clang %macho_cflags -O2 -c %s -o %t.o
// RUN: %macho_lld %t.o -o %t.exe
// RUN: llvm-objdump -d --no-show-raw-insn %t.exe \
// RUN:   | FileCheck %s --check-prefix=INPUT
// RUN: llvm-bolt %t.exe -o %t.bolt -v=2 \
// RUN:   --macho-indirect-targets-read-x16=branches \
// RUN:   | FileCheck %s --implicit-check-not='BOLT-INFO: _fails'
// RUN: llvm-objdump -d --no-show-raw-insn %t.bolt \
// RUN:   | FileCheck %s --check-prefix=CODE

// INPUT:       <_die>:
// INPUT:         bl 0x{{[0-9a-f]+}}
// INPUT-EMPTY:
// INPUT-NEXT:  <_fails>:
// INPUT:         b 0x{{[0-9a-f]+}} <_die>
// INPUT:       <_after_fails>:
// INPUT:         bl 0x{{[0-9a-f]+}} <_fails>
// INPUT:         br x
// INPUT:       <_steps>:
// INPUT:         b 0x{{[0-9a-f]+}} <_next>
// INPUT:       <_after_steps>:
// INPUT:         bl 0x{{[0-9a-f]+}} <_steps>
// INPUT:         br x
// INPUT:       <_spin>:
// INPUT:         bl 0x{{[0-9a-f]+}} <_spin>
// INPUT-EMPTY:
// INPUT-NEXT:  <_through>:
// INPUT:         br x

// steps() branches to next() and returns to after_steps(), which continues to
// a branch through a register. fails() branches to die(), which ends in a
// call to abort(): the same code after the call in after_fails() does not
// run, and fails() is not skipped.
// CHECK-DAG: BOLT-INFO: _steps {{.*}}: a caller can read x16 after the call
// spin() ends in a call to itself. BOLT does not treat a call from a function
// to itself as a call to other code that does not return, so the branch to
// through() that BOLT adds after the call counts.
// CHECK-DAG: BOLT-INFO: _spin {{.*}}: branch to code that can read x16

// CODE:      <_fails>:
// CODE-NEXT:   b 0x{{[0-9a-f]+}} <_fails>
// CODE:      <_steps>:
// CODE-NEXT:   add w0, w0, #0x1
// CODE:      <_spin>:
// CODE-NEXT:   sub sp, sp

void abort(void) __attribute__((noreturn));

char gap[0x7fd0000];

// Not optimized: the compiler does not conclude that die() does not return,
// as for a function of another file, and fails() ends in a branch to it.
__attribute__((noinline, optnone)) void die(int code) { abort(); }

__attribute__((noinline)) void fails(int code) { die(code + 1); }

__attribute__((noinline)) int after_fails(int (*f)(int), int x) {
  if (x < 0)
    fails(x);
  return f(x);
}

__attribute__((noinline)) int next(int x) { return x + 1; }

__attribute__((noinline)) int steps(int x) { return next(x + 1); }

__attribute__((noinline)) int after_steps(int (*f)(int), int x) {
  return f(steps(x));
}

// Not optimized: the call to itself stays a call.
__attribute__((noreturn, noinline, optnone)) void spin(int n) { spin(n + 1); }

__attribute__((noinline)) int through(int (*f)(int), int x) { return f(x); }

int main(int argc, char **argv) {
  int (*f)(int) = (int (*)(int))argv[1];
  if (argc > 3)
    spin(argc);
  return after_fails(f, argc) + after_steps(f, argc) + through(f, argc);
}
