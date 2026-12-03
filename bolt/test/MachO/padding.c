// Check that BOLT emits the functions of a Mach-O executable whose functions
// are aligned: the instructions that fill the space between two functions
// are not executed, so the last instruction of a function is the one before
// them.

// RUN: %clang %macho_cflags -O2 -falign-functions=16 -c %s -o %t.o
// RUN: %macho_lld %t.o -o %t.exe
// RUN: llvm-objdump -d --no-show-raw-insn %t.exe | FileCheck %s --check-prefix=INPUT
// RUN: llvm-bolt %t.exe -o %t.bolt | FileCheck %s
// RUN: llvm-objdump -d --no-show-raw-insn %t.bolt | FileCheck %s --check-prefix=CODE
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

// INPUT:      <_one>:
// INPUT-NEXT:   add w0, w0, #0x1
// INPUT-NEXT:   ret
// INPUT-NEXT:   nop

// CHECK: BOLT-INFO: 3 out of 3 functions (100.0% of the code) were optimized

// CODE:      <_one>:
// CODE-NEXT: b 0x[[#%x,NEW:]] <_one>
// CODE-NEXT: ret
// CODE-NEXT: nop
// CODE:      Disassembly of section __BOLT,__text:
// CODE:      {{^0*}}[[#NEW]] <_one>:
// CODE-NEXT: add w0, w0, #0x1
// CODE-NEXT: ret

__attribute__((noinline)) int one(int x) { return x + 1; }
__attribute__((noinline)) int two(int x) { return x * 2; }
int main(int argc, char **argv) { return one(argc) + two(argc) - 4; }
