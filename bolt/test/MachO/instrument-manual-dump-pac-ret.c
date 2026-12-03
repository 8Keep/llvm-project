// Check that --instrumentation-dump-function takes a function that follows
// a function that signs its return address (-mbranch-protection=pac-ret).
// Clang ends such a function with a return that checks the address, retaa:
// the code before the dump function does not continue into it.
//
// The functions are instrumented if their unwind information has the compact
// form. Clang writes that for them from LLVM 23 on, and DWARF unwind
// information before. So that the test does not depend on its compiler, the
// input is Inputs/instrument-manual-dump-pac-ret.s: what clang 24 writes for
// the source below with -mbranch-protection=pac-ret.

// REQUIRES: bolt-runtime-darwin-arm64
// RUN: %clang %macho_cflags -c %S/Inputs/instrument-manual-dump-pac-ret.s \
// RUN:   -o %t.o
// RUN: %macho_lld_nopad -headerpad 0x8000 %t.o -o %t.exe
// RUN: llvm-objdump --macho --unwind-info %t.exe \
// RUN:   | FileCheck %s --check-prefix=UNWIND --implicit-check-not="]=0x03"
// RUN: llvm-objdump -d --no-show-raw-insn %t.exe \
// RUN:   | FileCheck %s --check-prefix=INPUT
// RUN: %macho_bolt %t.exe -instrument -o %t.instr \
// RUN:   --instrumentation-file=%t.fdata \
// RUN:   --instrumentation-dump-function=___llvm_profile_write_file 2>&1 \
// RUN:   | FileCheck %s

// UNWIND: function offset={{.*}}, encoding[{{[0-9]+}}]=0x04000000

// INPUT:      retaa
// INPUT-EMPTY:
// INPUT-NEXT: <___llvm_profile_write_file>:

// CHECK: BOLT-INFO: Mach-O manual dump function ___llvm_profile_write_file at 0x{{[0-9a-f]+}} redirects

int printf(const char *, ...);

__attribute__((noinline)) int work(int X) { return printf("%d\n", X) + 1; }

// The definition that a program has for this function if it is linked without
// the profiling runtime of the compiler.
__attribute__((noinline, weak)) int __llvm_profile_write_file(void) {
  return -1;
}

int main(int argc, char **argv) {
  int Result = work(argc);
  __llvm_profile_write_file();
  return Result != 3;
}
