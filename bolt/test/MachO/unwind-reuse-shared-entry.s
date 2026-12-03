## Check that llvm-bolt keeps an output whose new code is larger than the
## bound that its unwind table was planned with if the table loses nothing
## by it. The table of this file has no room for the new code of all
## functions unless it reuses the entries of the code that a branch to the
## new code replaces. The new code of _bulk is three times its code, with
## calls that do not reach their target, and a branch does not reach the
## new code of the four functions after it. Their code of the input stays
## in use, and has its entry in the table in any case: the linker gave them
## one entry together with _never, which is skipped.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld_nopad %t.o -headerpad 0x200 -o %t.raw
# RUN: %python %S/Inputs/tighten-unwind.py %t.raw %t.exe 160
# RUN: %macho_bolt %t.exe -o %t.out > %t.log 2>&1
# RUN: FileCheck %s < %t.log
# CHECK: BOLT-INFO: the plan of the unwind table reuses the table entries of 39 moved functions
# CHECK: BOLT-INFO: 45 out of 48 functions (100.0% of the code) were optimized
# CHECK: BOLT-INFO: entry redirects: 41 direct, 4 via branch islands, 0 not redirected

## The table that keeps all entries of the input has room for fewer
## functions.
# RUN: %macho_bolt %t.exe -o %t.kept --macho-reuse-unwind-entries=0 2>&1 \
# RUN:   | FileCheck %s --check-prefix=KEPT
# KEPT: BOLT-INFO: the unwind table has room for the new code of {{[0-9]+}} out of 45 functions

  .text
## A function that is skipped: the data has a pointer to its second
## instruction. It is before the other code, out of the reach of a
## call from the new code.
  .globl _stay
  .p2align 2
_stay:
  .cfi_startproc
  nop
  ret
  .cfi_endproc
  .section __TEXT,__padcode,regular,pure_instructions
  .space 0x80000
  .section __TEXT,__after,regular,pure_instructions

## Functions with different unwind information, which keeps the linker from
## describing consecutive functions with one entry of the table.
  .macro LEAF
  .p2align 2
_leaf\@:
  .cfi_startproc
  add w0, w0, #1
  ret
  .cfi_endproc
  .endm
  .macro FRAME name
  .p2align 2
\name:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  add w0, w0, #2
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc
  .endm

  .altmacro
  .macro PAIR n
  LEAF
  FRAME _frame\n
  .endm
  .set i, 0
  .rept 20
  PAIR %i
  .set i, i + 1
  .endr

  .globl _bulk
  .p2align 2
_bulk:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  .rept 20000
  bl _stay
  .endr
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## Five functions with the same unwind information: one entry of the table.
  FRAME _never
  FRAME _shared0
  FRAME _shared1
  FRAME _shared2
  .globl _main
  .p2align 2
_main:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  bl _bulk
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

  .section __DATA,__data
  .p2align 3
  .quad _stay + 4
  .quad _never + 4
## Data that puts the new code of the functions after _bulk in the reach of
## a branch from their entries if the new code of _bulk is not larger than
## twice its code, and out of it otherwise.
  .zerofill __DATA,__bss,_gap,0x7fc4000,4

.subsections_via_symbols
