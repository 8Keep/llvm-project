## Check that BOLT recognizes functions that do not return if they end in
## calls to each other, like the functions that report a failure in Rust code.
## In a Mach-O executable where the new code is out of the reach of a branch,
## a function is skipped if it branches to code that can read the x16 of
## its caller. Code after the call to a function that does not return is not
## part of what the function branches to.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: not llvm-bolt %t.exe -o %t.bolt -skip-funcs=_checked,_reads_x16 -v=2 \
# RUN:   2> %t.err | FileCheck %s
# RUN: FileCheck %s --check-prefix=ENTRY < %t.err

## _tail_checked branches to _checked, which calls _fail_a where it fails.
## _fail_a, _fail_b and _fail_c have no return and end in calls to each
## other: none of them returns, so what follows the call in _checked, a read
## of x16, is not executed after it. _tail_reader branches to code that
## reads x16.
# CHECK-NOT: _tail_checked is skipped
# CHECK:     BOLT-INFO: _tail_reader is skipped: branch to code that can read x16
# CHECK-NOT: _tail_checked is skipped
# CHECK:     BOLT-INFO: 5 out of 8 functions

## A direct branch does not reach the new code from the entries of this
## image, so BOLT writes no output for it.
# ENTRY: BOLT-ERROR: the new code of {{.*}} is outside the range of a direct branch

  .text

## Returns x0 + 1 if x0 is not 0. Changes no other register.
  .globl _checked
  .p2align 2
_checked:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  cbz x0, Lchecked_fail
  add x0, x0, #1
  ldp x29, x30, [sp], #16
  ret
Lchecked_fail:
  bl _fail_a
  .cfi_endproc

## x0 = x0 + x16. Follows _checked: this is what is executed if _fail_a
## returns.
  .globl _reads_x16
  .p2align 2
_reads_x16:
  .cfi_startproc
  add x0, x0, x16
  ret
  .cfi_endproc

  .globl _fail_a
  .p2align 2
_fail_a:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  bl _fail_b
  .cfi_endproc

  .globl _fail_b
  .p2align 2
_fail_b:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  bl _fail_c
  .cfi_endproc

  .globl _fail_c
  .p2align 2
_fail_c:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  bl _fail_a
  .cfi_endproc

  .globl _tail_checked
  .p2align 2
_tail_checked:
  .cfi_startproc
  mov x16, #100
  b _checked
  .cfi_endproc

  .globl _tail_reader
  .p2align 2
_tail_reader:
  .cfi_startproc
  mov x16, #200
  b _reads_x16
  .cfi_endproc

## Return 0 if the functions returned what they return in the input.
  .globl _main
  .p2align 2
_main:
  .cfi_startproc
  stp x20, x19, [sp, #-32]!
  stp x29, x30, [sp, #16]
  add x29, sp, #16
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  .cfi_offset w19, -24
  .cfi_offset w20, -32
  mov x0, #3
  bl _tail_checked
  mov x19, x0
  mov x0, #3
  bl _tail_reader
  add x19, x19, x0
  cmp x19, #207
  cset w0, ne
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc

  .zerofill __DATA,__bss,_far_bss,0x12C00000,14
