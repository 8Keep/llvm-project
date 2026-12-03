## Check that a function is skipped if the code is seen to load its first
## instruction. BOLT replaces that instruction of the original code with a
## branch to the new code: a program that reads it would read another value.
## BOLT sees PC-relative loads, and loads
## through a register that adr or adrp (and add) set at most four instructions
## earlier. The loads here are the forms that BOLT decodes.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: llvm-bolt %t.exe -o %t.bolt -v=2 | FileCheck %s
# RUN: llvm-objdump -d --no-show-raw-insn %t.bolt \
# RUN:   | FileCheck %s --check-prefix=CODE
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

# CHECK-DAG: BOLT-INFO: _f_literal_w is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _f_literal_x is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _f_literal_sw is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _f_literal_q is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _f_unsigned is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _f_unsigned_byte is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _f_unsigned_offset is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _f_adrp is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _f_add_shift is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _f_window is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _f_vector is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _f_post is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _f_pre is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _f_unscaled is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _f_register is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _f_pair is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _f_pair_post is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _f_structure is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _f_structure_post is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _f_replicate is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _f_acquire is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _f_exclusive is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _f_pair_before is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _f_unscaled_before is skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO: _f_pre_before is skipped: a load of its first instruction
# CHECK:     BOLT-INFO:   25 functions ({{.*}}% of the code) are skipped: a load of its first instruction

## The first instruction of a function that the code reads is not changed.
## Nothing reads the first instruction of _f_none.
# CODE:      <_f_literal_w>:
# CODE-NEXT:   nop
# CODE:      <_f_pair_post>:
# CODE-NEXT:   nop
# CODE:      <_f_none>:
# CODE-NEXT:   b 0x{{.*}} <_f_none>
# CODE:      Disassembly of section __BOLT,__text:
# CODE:      <_f_none>:

## A function with unwind information: it is skipped only because of a load. The
## space after it keeps the function that follows away from what a load of
## several registers or of a vector reads.
.macro FUNCTION
  .globl $0
  .p2align 2
$0:
L$0:
  .cfi_startproc
  nop
  ret
  .cfi_endproc
  .space 64
.endm

  .text

## Every reader returns the high byte of the first instruction of a function.

## PC-relative loads. The 8 and the 16 bytes
## that are loaded start before the function and end with its first
## instruction.
  FUNCTION _f_literal_w
  .p2align 2
_r_literal_w:
  .cfi_startproc
  ldr w0, L_f_literal_w
  lsr w0, w0, #24
  ret
  .cfi_endproc

Lbefore_x:
  .long 0
  FUNCTION _f_literal_x
  .p2align 2
_r_literal_x:
  .cfi_startproc
  ldr x0, Lbefore_x
  lsr x0, x0, #56
  ret
  .cfi_endproc

  FUNCTION _f_literal_sw
  .p2align 2
_r_literal_sw:
  .cfi_startproc
  ldrsw x0, L_f_literal_sw
  lsr w0, w0, #24
  ret
  .cfi_endproc

Lbefore_q:
  .long 0, 0, 0
  FUNCTION _f_literal_q
  .p2align 2
_r_literal_q:
  .cfi_startproc
  ldr q0, Lbefore_q
  umov w0, v0.b[15]
  ret
  .cfi_endproc

## Loads with an offset that is a number.
  FUNCTION _f_unsigned
  .p2align 2
_r_unsigned:
  .cfi_startproc
  adr x8, L_f_unsigned
  ldr w0, [x8]
  lsr w0, w0, #24
  ret
  .cfi_endproc

  FUNCTION _f_unsigned_byte
  .p2align 2
_r_unsigned_byte:
  .cfi_startproc
  adr x8, L_f_unsigned_byte
  ldrb w0, [x8, #3]
  ret
  .cfi_endproc

## The address in the register is that of the word before the
## function.
Lbefore_offset:
  .long 0
  FUNCTION _f_unsigned_offset
  .p2align 2
_r_unsigned_offset:
  .cfi_startproc
  adr x8, Lbefore_offset
  ldr w0, [x8, #4]
  lsr w0, w0, #24
  ret
  .cfi_endproc

  FUNCTION _f_adrp
  .p2align 2
_r_adrp:
  .cfi_startproc
  adrp x8, _f_adrp@PAGE
  add x8, x8, _f_adrp@PAGEOFF
  ldr w0, [x8]
  lsr w0, w0, #24
  ret
  .cfi_endproc

Lbase:
  .space 4096
  FUNCTION _f_add_shift
  .p2align 2
_r_add_shift:
  .cfi_startproc
  adr x8, Lbase
  add x8, x8, #1, lsl #12
  ldr w0, [x8]
  lsr w0, w0, #24
  ret
  .cfi_endproc

## The load is the fourth instruction after the one that computes the address.
  FUNCTION _f_window
  .p2align 2
_r_window:
  .cfi_startproc
  adr x8, L_f_window
  nop
  nop
  nop
  ldr w0, [x8]
  lsr w0, w0, #24
  ret
  .cfi_endproc

  FUNCTION _f_vector
  .p2align 2
_r_vector:
  .cfi_startproc
  adr x8, L_f_vector
  ldr d0, [x8]
  fmov x0, d0
  lsr w0, w0, #24
  ret
  .cfi_endproc

## Loads that change the register, with an offset that is not scaled, with an
## offset in a register, and of two registers: the accesses to the elements
## of a table.
  FUNCTION _f_post
  .p2align 2
_r_post:
  .cfi_startproc
  adr x8, L_f_post
  ldr w0, [x8], #4
  lsr w0, w0, #24
  ret
  .cfi_endproc

  FUNCTION _f_pre
  .p2align 2
_r_pre:
  .cfi_startproc
  adr x8, L_f_pre
  ldr w0, [x8, #0]!
  lsr w0, w0, #24
  ret
  .cfi_endproc

  FUNCTION _f_unscaled
  .p2align 2
_r_unscaled:
  .cfi_startproc
  adr x8, L_f_unscaled
  ldur w0, [x8]
  lsr w0, w0, #24
  ret
  .cfi_endproc

  FUNCTION _f_register
  .p2align 2
_r_register:
  .cfi_startproc
  adr x8, L_f_register
  mov x9, #0
  ldr w0, [x8, x9]
  lsr w0, w0, #24
  ret
  .cfi_endproc

  FUNCTION _f_pair
  .p2align 2
_r_pair:
  .cfi_startproc
  adr x8, L_f_pair
  ldp w0, w1, [x8]
  lsr w0, w0, #24
  ret
  .cfi_endproc

  FUNCTION _f_pair_post
  .p2align 2
_r_pair_post:
  .cfi_startproc
  adr x8, L_f_pair_post
  ldp w0, w1, [x8], #8
  lsr w0, w0, #24
  ret
  .cfi_endproc

## Vector loads of structures, loads for atomic accesses, and loads with an
## offset or of two registers that start before the function.
  FUNCTION _f_structure
  .p2align 2
_r_structure:
  .cfi_startproc
  adr x8, L_f_structure
  ld1 {v0.8b}, [x8]
  umov w0, v0.b[3]
  ret
  .cfi_endproc

  FUNCTION _f_structure_post
  .p2align 2
_r_structure_post:
  .cfi_startproc
  adr x8, L_f_structure_post
  ld1 {v0.8b}, [x8], #8
  umov w0, v0.b[3]
  ret
  .cfi_endproc

  FUNCTION _f_replicate
  .p2align 2
_r_replicate:
  .cfi_startproc
  adr x8, L_f_replicate
  ld1r {v0.4s}, [x8]
  umov w0, v0.b[3]
  ret
  .cfi_endproc

  FUNCTION _f_acquire
  .p2align 2
_r_acquire:
  .cfi_startproc
  adr x8, L_f_acquire
  ldar w0, [x8]
  lsr w0, w0, #24
  ret
  .cfi_endproc

  FUNCTION _f_exclusive
  .p2align 2
_r_exclusive:
  .cfi_startproc
  adr x8, L_f_exclusive
  ldxr w0, [x8]
  clrex
  lsr w0, w0, #24
  ret
  .cfi_endproc

## The address in the register is that of the word before the
## function.
Lbefore_pair:
  .long 0
  FUNCTION _f_pair_before
  .p2align 2
_r_pair_before:
  .cfi_startproc
  adr x8, Lbefore_pair
  ldp w9, w0, [x8]
  lsr w0, w0, #24
  ret
  .cfi_endproc

Lbefore_unscaled:
  .long 0
  FUNCTION _f_unscaled_before
  .p2align 2
_r_unscaled_before:
  .cfi_startproc
  adr x8, Lbefore_unscaled
  ldur w0, [x8, #4]
  lsr w0, w0, #24
  ret
  .cfi_endproc

Lbefore_pre:
  .long 0
  FUNCTION _f_pre_before
  .p2align 2
_r_pre_before:
  .cfi_startproc
  adr x8, Lbefore_pre
  ldr w0, [x8, #4]!
  lsr w0, w0, #24
  ret
  .cfi_endproc

  FUNCTION _f_none

## Call a reader and compare its result with the high byte of nop.
.macro CHECK
  add w19, w19, #1
  bl $0
  cmp w0, #0xd5
  b.ne Lexit
.endm

## Return 0 if every reader returned what it returns in the input, else the
## number of the first reader that did not.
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
  CHECK _r_literal_w
  CHECK _r_literal_x
  CHECK _r_literal_sw
  CHECK _r_literal_q
  CHECK _r_unsigned
  CHECK _r_unsigned_byte
  CHECK _r_unsigned_offset
  CHECK _r_adrp
  CHECK _r_add_shift
  CHECK _r_window
  CHECK _r_vector
  CHECK _r_post
  CHECK _r_pre
  CHECK _r_unscaled
  CHECK _r_register
  CHECK _r_pair
  CHECK _r_pair_post
  CHECK _r_structure
  CHECK _r_structure_post
  CHECK _r_replicate
  CHECK _r_acquire
  CHECK _r_exclusive
  CHECK _r_pair_before
  CHECK _r_unscaled_before
  CHECK _r_pre_before
  bl _f_none
  mov w19, #0
Lexit:
  mov w0, w19
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc

.subsections_via_symbols
