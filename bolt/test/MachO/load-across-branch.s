## Check that BOLT sees a load of the code of a function through a register
## that has its address from before a branch to the code of the load,
## in an arm64 Mach-O executable. On the parent (before cross-branch load
## scanning), none of _victim, _victim2, _victim3 or _other is skipped.
## The eight reader functions live in __CODE2 so they are skipped as
## callers, while _victim, _victim2, _victim3, _other and _main live in
## __TEXT,__text (_main is the positive control that stays eligible).
##
## _measure forms the address of _victim and branches to the second
## instruction of _measure2, which loads through the register: the program
## reads the first instruction of _victim. Read by itself, _measure has no
## load, and _measure2 has a load through a register with nothing known in
## it. BOLT reads the code at the target of a branch also as the code
## after the instructions before the branch. _victim is skipped,
## so its first instruction is not replaced by a branch to new code.
##
## An instruction between the branch and the load that gives the register
## another value does not end the address:
##  - _skips branches to code with a conditional branch over such an
##    instruction, which the program takes: a load of _victim2;
##  - _copies keeps a copy of the address in another register, and the code
##    at the target of its branch moves the copy back: a load of _victim3;
##  - _clears branches to code that loads another value into the register
##    and loads through that. That is no load of _other, but the scan is
##    conservatively flow-insensitive and keeps _other in place as well
##    (a safe false positive that preserves program behavior).

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld -segprot __CODE2 rx rx %t.o -o %t.exe
# RUN: llvm-bolt %t.exe -o /dev/null -v=2 | FileCheck %s
# CHECK-DAG: BOLT-INFO: _victim is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _victim2 is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _victim3 is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _other is skipped: a load of its first instruction
# CHECK-NOT: BOLT-INFO: _main is skipped
# CHECK:      BOLT-INFO:   4 functions ({{.*}}% of the code) are skipped: a load of its first instruction
# CHECK-NEXT: BOLT-INFO:   8 functions ({{.*}}% of the code) are skipped: code outside the __TEXT segment
# CHECK-NOT:  are skipped
  .text

  .globl _victim
  .p2align 2
_victim:
  .cfi_startproc
  mov w0, #7
  ret
  .cfi_endproc

  .globl _victim2
  .p2align 2
_victim2:
  .cfi_startproc
  mov w0, #8
  ret
  .cfi_endproc

  .globl _victim3
  .p2align 2
_victim3:
  .cfi_startproc
  mov w0, #9
  ret
  .cfi_endproc

  .globl _other
  .p2align 2
_other:
  .cfi_startproc
  mov w0, #6
  ret
  .cfi_endproc

## Returns the number of wrong results. _measure, _skips and _copies return
## the first instructions of _victim, _victim2 and _victim3 as they are in
## the file: mov w0, #7 (0x528000e0), mov w0, #8 (0x52800100) and
## mov w0, #9 (0x52800120). _clears returns 5, and _other 6.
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
  mov w19, #0
  bl _measure
  mov w8, #0x00e0
  movk w8, #0x5280, lsl #16
  cmp w0, w8
  cinc w19, w19, ne
  mov w1, #0
  bl _skips
  mov w8, #0x0100
  movk w8, #0x5280, lsl #16
  cmp w0, w8
  cinc w19, w19, ne
  bl _copies
  mov w8, #0x0120
  movk w8, #0x5280, lsl #16
  cmp w0, w8
  cinc w19, w19, ne
  bl _clears
  cmp w0, #5
  cinc w19, w19, ne
  bl _other
  cmp w0, #6
  cinc w19, w19, ne
  mov w0, w19
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc

## Code in another segment than __TEXT is skipped.
  .section __CODE2,__code,regular,pure_instructions

  .globl _measure
  .p2align 2
_measure:
  adrp x8, _victim@PAGE
  add x8, x8, _victim@PAGEOFF
  b Lload

  .globl _measure2
  .p2align 2
_measure2:
  nop
Lload:
  ldr w0, [x8]
  ret

## The code that _skips branches to is before it: the instructions before
## its conditional branch do not set the register.
  .globl _skips2
  .p2align 2
_skips2:
  nop
Lskips:
  cbz w1, Lover
  mov x8, x9
Lover:
  ldr w0, [x8]
  ret

  .globl _skips
  .p2align 2
_skips:
  adrp x8, _victim2@PAGE
  add x8, x8, _victim2@PAGEOFF
  b Lskips

  .globl _copies
  .p2align 2
_copies:
  adrp x8, _victim3@PAGE
  add x8, x8, _victim3@PAGEOFF
  add x9, x8, #0
  b Lcopy

  .globl _copies2
  .p2align 2
_copies2:
  nop
Lcopy:
  mov x8, x9
  ldr w0, [x8]
  ret

  .globl _clears
  .p2align 2
_clears:
  adrp x8, _other@PAGE
  add x8, x8, _other@PAGEOFF
  adrp x9, _slot@PAGE
  b Lother

  .globl _clears2
  .p2align 2
_clears2:
  nop
Lother:
  ldr x8, [x9, _slot@PAGEOFF]
  ldr w0, [x8]
  ret

  .section __DATA,__data
  .p2align 3
_slot:
  .quad _word
_word:
  .long 5
