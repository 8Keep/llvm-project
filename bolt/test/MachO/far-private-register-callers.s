## Check what BOLT does in a Mach-O executable where the new code is out of
## the reach of a branch, for a caller that has a value in x16 while it calls
## code that leads to a branch to another function without a call. Such a
## branch can go through a stub that changes x16, so the function with the
## branch is skipped: the function that is called, a function that
## continues into it, a function that is entered at an address inside it,
## and a function with the same code that was folded into it.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: not llvm-bolt %t.exe -o %t.bolt -skip-funcs=_square -v=2 2> %t.err \
# RUN:   | FileCheck %s
# RUN: FileCheck %s --check-prefix=ENTRY < %t.err
# RUN: not llvm-bolt %t.exe -o %t.icf -skip-funcs=_square -v=2 --icf \
# RUN:   | FileCheck %s --check-prefix=ICF

## _falls continues into _after_fall, and _inside is called at Lmiddle.
# CHECK-DAG: BOLT-INFO: _after_fall is skipped: a caller can read x16 after the call
# CHECK-DAG: BOLT-INFO: _inside is skipped: a caller can read x16 after the call
# CHECK-DAG: BOLT-INFO: _first is skipped: a caller can read x16 after the call
## The caller of _second, which has the code of _first, does not read x16.
# CHECK-NOT: _second is skipped
# CHECK:     BOLT-INFO: {{[0-9]+}} out of 11 functions

## With the two functions folded, _second has the code of both. The caller
## that reads x16 calls _first, which was folded: _second is skipped for it.
# ICF: BOLT-INFO: ICF folded 1 out of 11 functions
# ICF: BOLT-INFO: _second(*2) {{.*}}: a caller can read x16 after the call

## A direct branch does not reach the new code from the entries of this
## image, so BOLT writes no output for it.
# ENTRY: BOLT-ERROR: the new code of {{.*}} is outside the range of a direct branch

## With only this function selected, skipping it leaves no entry to redirect.
## This run writes a file without moving any code.
# RUN: %macho_bolt %t.exe -o %t.selected --funcs-no-regex=_first \
# RUN:   -v=2 > %t.selected.log 2>&1
# RUN: FileCheck %s --check-prefix=SELECTED < %t.selected.log
# RUN: llvm-readobj --file-headers %t.selected | FileCheck %s --check-prefix=IMAGE
# SELECTED: _first is skipped: a caller can read x16 after the call
# SELECTED: 0 functions were emitted, 0 of them are redirected from their original code{{$}}
# IMAGE: Format: Mach-O arm64

  .text

.macro PROLOGUE
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
.endm

.macro EPILOGUE
  ldp x29, x30, [sp], #16
  ret
.endm

## x0 = x0 * x0. Changes no other register. Is skipped.
  .globl _square
  .p2align 2
_square:
  .cfi_startproc
  mul x0, x0, x0
  ret
  .cfi_endproc

## Has no instruction that ends it: is skipped and continues into
## _after_fall.
  .globl _falls
  .p2align 2
_falls:
  .cfi_startproc
  add x0, x0, #1
  .cfi_endproc

  .globl _after_fall
  .p2align 2
_after_fall:
  .cfi_startproc
  add x0, x0, #1
  b _square
  .cfi_endproc

## x0 = (x0 + 2) * (x0 + 2) + 1000
  .globl _calls_falls
  .p2align 2
_calls_falls:
  .cfi_startproc
  PROLOGUE
  mov x16, #1000
  bl _falls
  add x0, x0, x16
  EPILOGUE
  .cfi_endproc

  .globl _inside
  .p2align 2
_inside:
  .cfi_startproc
  add x0, x0, #1
Lmiddle:
  add x0, x0, #1
  b _square
  .cfi_endproc

## x0 = (x0 + 1) * (x0 + 1) + 2000
  .globl _calls_inside
  .p2align 2
_calls_inside:
  .cfi_startproc
  PROLOGUE
  mov x16, #2000
  bl Lmiddle
  add x0, x0, x16
  EPILOGUE
  .cfi_endproc

  .globl _second
  .p2align 2
_second:
  .cfi_startproc
  add x0, x0, #3
  b _square
  .cfi_endproc

  .globl _first
  .p2align 2
_first:
  .cfi_startproc
  add x0, x0, #3
  b _square
  .cfi_endproc

## x0 = (x0 + 3) * (x0 + 3) + 3000
  .globl _calls_first
  .p2align 2
_calls_first:
  .cfi_startproc
  PROLOGUE
  mov x16, #3000
  bl _first
  add x0, x0, x16
  EPILOGUE
  .cfi_endproc

## x0 = (x0 + 3) * (x0 + 3)
  .globl _calls_second
  .p2align 2
_calls_second:
  .cfi_startproc
  PROLOGUE
  bl _second
  EPILOGUE
  .cfi_endproc

## Return 0 if every function returned what it returns in the input.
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
  bl _calls_falls
  mov x19, x0
  mov x0, #3
  bl _calls_inside
  add x19, x19, x0
  mov x0, #3
  bl _calls_first
  add x19, x19, x0
  mov x0, #3
  bl _calls_second
  add x19, x19, x0
  mov x8, #6113
  cmp x19, x8
  cset w0, ne
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc

  .zerofill __DATA,__bss,_far_bss,0x12C00000,14
