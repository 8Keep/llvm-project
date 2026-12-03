## Check that the branch that BOLT appends to a function that ends with a call
## is not treated as evidence that what follows the function in the input is a
## function. _fail ends with a call to _stop, which does not return, and what
## follows _fail is data that the program reads through a pointer in data.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: llvm-bolt %t.exe -o %t.bolt -v=2 | FileCheck %s
# RUN: llvm-objdump -d --no-show-raw-insn %t.bolt \
# RUN:   | FileCheck %s --check-prefix=CODE
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

# CHECK: BOLT-INFO: _table is skipped: no unwind information and no call to it

# CODE:      <_table>:
# CODE-NEXT:   nop

  .text

## Ends the program with the exit code in w0.
  .globl _stop
  .p2align 2
_stop:
  .cfi_startproc
  mov x16, #1
  svc #0x80
  brk #1
  .cfi_endproc

  .globl _fail
  .p2align 2
_fail:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  bl _stop
  .cfi_endproc

  .globl _table
_table:
  .long 0xd503201f
  .long 0xd65f03c0

## Exit with 0 if the first word of _table is what it is in the input.
  .globl _main
  .p2align 2
_main:
  .cfi_startproc
  adrp x8, _pointer@PAGE
  ldr x8, [x8, _pointer@PAGEOFF]
  ldr w0, [x8]
  mov w1, #0x201f
  movk w1, #0xd503, lsl #16
  cmp w0, w1
  cset w0, ne
  b _fail
  .cfi_endproc

  .data
  .p2align 3
_pointer:
  .quad _table

.subsections_via_symbols
