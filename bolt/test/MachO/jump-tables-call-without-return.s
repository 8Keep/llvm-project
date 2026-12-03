## Check that BOLT uses the jump tables of a function of an arm64 Mach-O
## executable that has a branch after the call to a function which does
## not return. rustc ends such a call, if the function that is called can
## unwind, with a branch to a trap that the calls share:
##
##   bl alloc::raw_vec::handle_error
##   b <brk #1>
##
## The entries of the function do not lead to that branch, which does not
## make the function one that can be entered after its start. Nothing
## limits the index of the first table of _select: it ends where the second
## table starts, which the control flow graph of the function confirms.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: llvm-bolt %t.exe -o %t.bolt -v=1 | FileCheck %s
# RUN: llvm-objdump -d --no-show-raw-insn -j __text %t.bolt > %t.dis
# RUN: %python %S/Inputs/jump-table-targets.py %t.bolt %t.dis _select 2 2 \
# RUN:   | FileCheck %s --check-prefix=TABLES
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

# CHECK-NOT: cannot use the jump table
# CHECK:     BOLT-INFO: 2 jump tables in 1 functions were analyzed, the limit of the index gives the number of entries of 1 of them
# CHECK:     BOLT-INFO: 3 out of 3 functions (100.0% of the code) were optimized

# TABLES:      table 0 entry 0: mov w12, #0x64
# TABLES-NEXT: table 0 entry 1: mov w12, #0xc8
# TABLES-NEXT: table 1 entry 0: add w0, w12, #0x1
# TABLES-NEXT: table 1 entry 1: add w0, w12, #0x2

  .text

## What the code calls where a check fails.
  .globl _fail
  .p2align 2
_fail:
  .cfi_startproc
  brk #1
  .cfi_endproc

  .globl _select
  .p2align 2
_select:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  cbnz w2, Lselect_fail_a
  mov w8, w0
  adrp x9, Lselect_table_a@PAGE
  add x9, x9, Lselect_table_a@PAGEOFF
  adr x10, Lselect_a0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lselect_a0:
  mov w12, #100
  b Lselect_second
Lselect_a1:
  mov w12, #200
Lselect_second:
  cbnz w3, Lselect_fail_b
  cmp w1, #1
  b.hi Lselect_default
  mov w8, w1
  adrp x9, Lselect_table_b@PAGE
  add x9, x9, Lselect_table_b@PAGEOFF
  adr x10, Lselect_b0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lselect_b0:
  add w0, w12, #1
  b Lselect_return
Lselect_b1:
  add w0, w12, #2
  b Lselect_return
Lselect_default:
  mov w0, #-1
Lselect_return:
  ldp x29, x30, [sp], #16
  ret
Lselect_fail_a:
  bl _fail
  b Lselect_trap
Lselect_fail_b:
  bl _fail
Lselect_trap:
  brk #1
  .cfi_endproc

## Return 0 if _select returned what it returns in the input.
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
  mov w0, #0
  mov w1, #0
  mov w2, #0
  mov w3, #0
  bl _select
  mov w19, w0
  mov w0, #1
  mov w1, #1
  mov w2, #0
  mov w3, #0
  bl _select
  add w19, w19, w0
  subs w0, w19, #303
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc

  .section __TEXT,__const
Lselect_table_a:
  .byte (Lselect_a0 - Lselect_a0) >> 2
  .byte (Lselect_a1 - Lselect_a0) >> 2
Lselect_table_b:
  .byte (Lselect_b0 - Lselect_b0) >> 2
  .byte (Lselect_b1 - Lselect_b0) >> 2

.subsections_via_symbols
