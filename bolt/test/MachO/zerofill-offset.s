## Check that BOLT accepts a section without bytes in the file that has a
## file offset. dyld ignores the offset, and the linker of some
## toolchains writes one.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.plain
# RUN: %python %S/Inputs/zerofill-offset.py %t.plain %t.exe
## The change makes the signature of the linker invalid.
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ codesign -f -s - %t.exe %}
# RUN: llvm-objdump --macho --section-headers %t.exe | FileCheck %s --check-prefix=INPUT
# RUN: llvm-bolt %t.exe -o %t.bolt | FileCheck %s
# RUN: llvm-objdump --macho --private-headers %t.bolt \
# RUN:   | FileCheck %s --check-prefix=OUTPUT
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

# INPUT: __bss
# CHECK: BOLT-INFO: 2 out of 2 functions
## The section is as it was.
# OUTPUT:      sectname __bss
# OUTPUT-NEXT: segname __DATA
# OUTPUT-NEXT: addr
# OUTPUT-NEXT: size 0x0000000000000040
# OUTPUT-NEXT: offset {{[1-9][0-9]*}}

  .text
  .globl _counter
  .p2align 2
_counter:
  .cfi_startproc
  adrp x8, _zeros@PAGE
  add x8, x8, _zeros@PAGEOFF
  ldr x0, [x8]
  add x0, x0, #1
  str x0, [x8]
  ret
  .cfi_endproc

  .globl _main
  .p2align 2
_main:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  bl _counter
  bl _counter
  cmp x0, #2
  cset w0, ne
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

  .zerofill __DATA,__bss,_zeros,64,3
