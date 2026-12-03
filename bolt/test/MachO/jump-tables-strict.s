## Check that llvm-bolt uses a jump table of an arm64 Mach-O executable only if
## the code limits the index of its branch when the user requests that it assume
## nothing about the tables. Without a limit the code can use an entry before
## the address of the table, as the first two functions do for the index -1:
## BOLT would emit a table without that entry.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: llvm-bolt %t.exe -o %t.bolt --macho-strict-jump-tables -v=1 \
# RUN:   | FileCheck %s
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

# CHECK-DAG: BOLT-INFO: cannot use the jump table of the branch at 0x{{[0-9a-f]+}} in _signed_index: the size of the table is not known
# CHECK-DAG: BOLT-INFO: cannot use the jump table of the branch at 0x{{[0-9a-f]+}} in _biased_index: the size of the table is not known
# CHECK:     BOLT-INFO: 1 jump tables in 1 functions were analyzed, the limit of the index gives the number of entries of 1 of them
# CHECK:     BOLT-INFO: 2 out of 4 functions ({{.*}}% of the code) were optimized
# CHECK:     BOLT-INFO:   2 functions ({{.*}}% of the code) are skipped: jump table that could not be analyzed

  .section __TEXT,__text,regular,pure_instructions

## The index is checked with signed compares, from -1 to 1.
  .globl _signed_index
  .p2align 2
_signed_index:
  .cfi_startproc
  cmp w0, #1
  b.gt Lsigned_default
  cmn w0, #1
  b.lt Lsigned_default
  sxtw x8, w0
  adrp x9, Lsigned_entries@PAGE
  add x9, x9, Lsigned_entries@PAGEOFF
  adr x10, Lsigned_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lsigned_0:
  mov w0, #111
  ret
Lsigned_1:
  mov w0, #112
  ret
Lsigned_minus_1:
  mov w0, #110
  ret
Lsigned_default:
  mov w0, #119
  ret
  .cfi_endproc

## The limit is one of the index plus 1. The table is the last one of its
## section.
  .globl _biased_index
  .p2align 2
_biased_index:
  .cfi_startproc
  add w8, w0, #1
  cmp w8, #2
  b.hi Lbiased_default
  sxtw x8, w0
  adrp x9, Lbiased_entries@PAGE
  add x9, x9, Lbiased_entries@PAGEOFF
  adr x10, Lbiased_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lbiased_0:
  mov w0, #121
  ret
Lbiased_1:
  mov w0, #122
  ret
Lbiased_minus_1:
  mov w0, #120
  ret
Lbiased_default:
  mov w0, #129
  ret
  .cfi_endproc

## The index is lower than 2.
  .globl _limited_index
  .p2align 2
_limited_index:
  .cfi_startproc
  cmp w0, #1
  b.hi Llimited_default
  mov w8, w0
  adrp x9, Llimited_entries@PAGE
  add x9, x9, Llimited_entries@PAGEOFF
  adr x10, Llimited_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Llimited_0:
  mov w0, #131
  ret
Llimited_1:
  mov w0, #132
  ret
Llimited_default:
  mov w0, #139
  ret
  .cfi_endproc

## Calls \function with \index and counts a result other than \result.
.macro check function, index, result
  mov w0, #\index
  bl \function
  cmp w0, #\result
  cinc w19, w19, ne
.endm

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
  check _signed_index, -1, 110
  check _signed_index, 0, 111
  check _signed_index, 1, 112
  check _signed_index, 2, 119
  check _signed_index, -2, 119
  check _biased_index, -1, 120
  check _biased_index, 0, 121
  check _biased_index, 1, 122
  check _biased_index, 2, 129
  check _limited_index, 0, 131
  check _limited_index, 1, 132
  check _limited_index, 2, 139
  check _limited_index, -1, 139
  mov w0, w19
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc

  .section __TEXT,__const
Llimited_entries:
  .byte (Llimited_0 - Llimited_0) >> 2
  .byte (Llimited_1 - Llimited_0) >> 2
  .byte (Lsigned_minus_1 - Lsigned_0) >> 2
Lsigned_entries:
  .byte (Lsigned_0 - Lsigned_0) >> 2
  .byte (Lsigned_1 - Lsigned_0) >> 2
  .byte (Lbiased_minus_1 - Lbiased_0) >> 2
Lbiased_entries:
  .byte (Lbiased_0 - Lbiased_0) >> 2
  .byte (Lbiased_1 - Lbiased_0) >> 2
