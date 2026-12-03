// Check that BOLT moves the functions of an arm64 Mach-O executable that
// sign their return address (-mbranch-protection=pac-ret). Clang ends such
// a function with a return that checks the address: retaa, or retab with
// the B key.
//
// A function with unwind information is moved if the information has the
// compact form. Clang writes that for these functions from LLVM 23 on, and
// DWARF unwind information before. So that the test does not depend on its
// compiler, Inputs/pac-ret.s and Inputs/pac-ret-b-key.s are what clang 24
// writes for this file with -mbranch-protection=pac-ret and with
// pac-ret+b-key. Without unwind tables the functions are moved with any
// compiler: that run compiles this file.

// RUN: %clang %macho_cflags -c %S/Inputs/pac-ret.s -o %t.o
// RUN: %macho_lld %t.o -o %t.exe
// RUN: llvm-objdump --macho --unwind-info %t.exe \
// RUN:   | FileCheck %s --check-prefix=UNWIND --implicit-check-not="]=0x03"
// RUN: llvm-objdump -d --no-show-raw-insn %t.exe \
// RUN:   | FileCheck %s --check-prefix=INPUT -DSIGN=paciasp -DRET=retaa
// RUN: llvm-bolt %t.exe -o %t.bolt | FileCheck %s
// RUN: llvm-objdump -d --no-show-raw-insn -j __text %t.bolt \
// RUN:   | FileCheck %s --check-prefix=CODE -DSIGN=paciasp -DRET=retaa
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe | FileCheck %s --check-prefix=OUTPUT %}
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.bolt | FileCheck %s --check-prefix=OUTPUT %}

// RUN: %clang %macho_cflags -c %S/Inputs/pac-ret-b-key.s -o %t.b.o
// RUN: %macho_lld %t.b.o -o %t.b.exe
// RUN: llvm-objdump --macho --unwind-info %t.b.exe \
// RUN:   | FileCheck %s --check-prefix=UNWIND --implicit-check-not="]=0x03"
// RUN: llvm-objdump -d --no-show-raw-insn %t.b.exe \
// RUN:   | FileCheck %s --check-prefix=INPUT -DSIGN=pacibsp -DRET=retab
// RUN: llvm-bolt %t.b.exe -o %t.b.bolt | FileCheck %s
// RUN: llvm-objdump -d --no-show-raw-insn -j __text %t.b.bolt \
// RUN:   | FileCheck %s --check-prefix=CODE -DSIGN=pacibsp -DRET=retab
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.b.exe | FileCheck %s --check-prefix=OUTPUT %}
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.b.bolt | FileCheck %s --check-prefix=OUTPUT %}

// RUN: %clang %macho_cflags -O2 -mbranch-protection=pac-ret \
// RUN:   -fno-unwind-tables -fno-asynchronous-unwind-tables -c %s -o %t.n.o
// RUN: %macho_lld %t.n.o -o %t.n.exe
// RUN: llvm-objdump --macho --section-headers %t.n.exe \
// RUN:   | FileCheck %s --check-prefix=NO-UNWIND \
// RUN:     --implicit-check-not=__unwind_info --implicit-check-not=__eh_frame
// RUN: llvm-objdump -d --no-show-raw-insn %t.n.exe \
// RUN:   | FileCheck %s --check-prefix=INPUT -DSIGN=paciasp -DRET=retaa
// RUN: llvm-bolt %t.n.exe -o %t.n.bolt | FileCheck %s
// RUN: llvm-objdump -d --no-show-raw-insn -j __text %t.n.bolt \
// RUN:   | FileCheck %s --check-prefix=CODE -DSIGN=paciasp -DRET=retaa
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.n.exe | FileCheck %s --check-prefix=OUTPUT %}
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.n.bolt | FileCheck %s --check-prefix=OUTPUT %}

// The functions that sign have a compact entry with a frame, and no function
// has an entry for DWARF unwind information (0x03000000).
// UNWIND: function offset={{.*}}, encoding[{{[0-9]+}}]=0x04000000

// The input that is compiled without unwind tables has no unwind table and
// no DWARF unwind information.
// NO-UNWIND: __text

// The return is the last instruction of the function.
// INPUT:      <_calls>:
// INPUT-NEXT:   [[SIGN]]
// INPUT:        [[RET]]
// INPUT-EMPTY:
// INPUT-NEXT: <_main>:

// CHECK: BOLT-INFO: 3 out of 3 functions (100.0% of the code) were optimized

// CODE:       <_calls>:
// CODE-NEXT:    b 0x[[#%x,NEW:]] <_calls>
// CODE:       Disassembly of section __BOLT,__text:
// CODE:       {{0*}}[[#NEW]] <_calls>:
// CODE-NEXT:    [[SIGN]]
// CODE:         [[RET]]
// CODE-EMPTY:
// CODE-NEXT:  <_main>:

// OUTPUT: 4

int printf(const char *, ...);

__attribute__((noinline)) int leaf(int X) { return X + 1; }

// It saves its return address for the call, so it signs it.
__attribute__((noinline)) int calls(int X) { return leaf(X) + 2; }

int main(int argc, char **argv) {
  printf("%d\n", calls(argc));
  return 0;
}
