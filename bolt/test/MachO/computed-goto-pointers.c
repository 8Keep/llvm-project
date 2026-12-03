// Check that a compiled C function with a table of label addresses (computed
// goto) is skipped, while a function whose entry address is stored in a
// function pointer is not.
// Keep the linker from turning the load of that pointer in main into a
// PC-relative literal load: that would test a separate reason to skip it.
//
// RUN: %clang %macho_cflags -O2 -funwind-tables -c %s -o %t.o
// RUN: %macho_lld -ignore_optimization_hints -fixup_chains %t.o -o %t.exe
// RUN: llvm-objdump --macho --chained-fixups %t.exe | FileCheck %s --check-prefix=CHAINED
// RUN: llvm-bolt %t.exe -o /dev/null -v=2 | FileCheck %s \
// RUN:   --implicit-check-not="_pointed is skipped" --implicit-check-not="_main is skipped"
// RUN: %macho_lld -ignore_optimization_hints -no_fixup_chains %t.o -o %t.rebase.exe
// RUN: llvm-objdump --macho --rebase %t.rebase.exe | FileCheck %s --check-prefix=REBASE
// RUN: llvm-bolt %t.rebase.exe -o /dev/null -v=2 | FileCheck %s \
// RUN:   --implicit-check-not="_pointed is skipped" --implicit-check-not="_main is skipped"
//
// CHAINED: chained fixups header
// REBASE:  __DATA{{.*}} pointer
//
// CHECK:     BOLT-INFO: _dispatch is skipped: pointer in data to an address inside the function
// CHECK:     BOLT-INFO:   1 functions ({{.*}}% of the code) are skipped: pointer in data to an address inside the function
// CHECK-NOT: are skipped

__attribute__((noinline)) int pointed(void) { return 7; }

int (*volatile fn_ptr)(void) = &pointed;

__attribute__((noinline)) int dispatch(int op) {
  static void *const table[] = {&&zero, &&one, &&two};
  goto *table[op];
zero:
  return 10;
one:
  return 20;
two:
  return 30;
}

int main(void) {
  volatile int op = 1;
  return dispatch(op) + fn_ptr() - 27;
}
