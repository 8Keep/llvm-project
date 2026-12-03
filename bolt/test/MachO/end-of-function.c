// Check that BOLT moves the functions that a compiler ends in a call or in a
// trap. For Mach-O, clang emits no instruction after a call to a function
// that does not return, and a trap for __builtin_trap(): the last instruction
// of checked() and of fail() is a call, that of trapped() is a trap. BOLT
// does not know that the callee does not return. After the call, check the
// branch to the code for the next function in the input.

// RUN: %clang %macho_cflags -O2 -c %s -o %t.o
// RUN: %macho_lld %t.o -o %t.exe
// RUN: llvm-objdump -d --no-show-raw-insn %t.exe \
// RUN:   | FileCheck %s --check-prefix=INPUT
// RUN: llvm-bolt %t.exe -o %t.bolt -v=2 | FileCheck %s
// RUN: llvm-objdump -d --no-show-raw-insn %t.bolt \
// RUN:   | FileCheck %s --check-prefix=CODE
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

// INPUT:       <_checked>:
// INPUT:         bl 0x{{.*}}
// INPUT-EMPTY:
// INPUT-NEXT:  <_trapped>:
// INPUT:         brk #0x1
// INPUT-EMPTY:
// INPUT-NEXT:  <_fail>:
// INPUT:         bl 0x{{.*}}
// INPUT-EMPTY:
// INPUT-NEXT:  <_main>:

// CHECK: BOLT-INFO: 4 out of 4 functions (100.0% of the code) were optimized

// CODE:      Disassembly of section __BOLT,__text:
// CODE:      <_checked>:
// CODE:        bl 0x{{.*}}
// CODE-NEXT:   b 0x[[#%x,TRAPPED:]] <_trapped>
// CODE:      {{^0*}}[[#%x,TRAPPED]] <_trapped>:
// CODE:        brk #0x1
// CODE:      <_fail>:
// CODE:        bl 0x{{.*}}
// CODE-NEXT:   b 0x[[#%x,MAIN:]] <_main>
// CODE:      {{^0*}}[[#%x,MAIN]] <_main>:

void abort(void) __attribute__((noreturn));
void exit(int) __attribute__((noreturn));

__attribute__((noinline)) int checked(int X) {
  if (X < 0)
    abort();
  return X + 1;
}

__attribute__((noinline)) int trapped(int X) {
  if (X < 0)
    __builtin_trap();
  return X + 2;
}

__attribute__((noinline, noreturn)) void fail(int X) { exit(X); }

int main(int argc, char **argv) {
  if (argc > 5)
    fail(argc);
  return checked(argc) + trapped(argc) - 5;
}
