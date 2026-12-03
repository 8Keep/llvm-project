## Check that the functions of a code section other than __TEXT,__text are
## skipped if the image has the address of the end of the section. A program can
## take the bounds of a section from the linker (section$start$<segment>$<name>,
## section$end$...) and expect the functions of the section between them: every
## function here checks whether its call to _returns_inside returns to an
## address between the bounds of its section. The new code of a function is in
## another segment. BOLT sees the address of the end in an `adr`, in an `adrp`
## with an `add` among the four instructions that follow it, and in a pointer in
## data (section-bounds.c).

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: llvm-objdump -d --no-show-raw-insn %t.exe \
# RUN:   | FileCheck %s --check-prefix=INPUT
# RUN: llvm-bolt %t.exe -o %t.bolt -v=2 | FileCheck %s
# RUN: llvm-objdump -d --no-show-raw-insn %t.bolt \
# RUN:   | FileCheck %s --check-prefix=CODE
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

## The linker has replaced the `adrp` and the `add` of _in_adr.
# INPUT:      <_in_adr>:
# INPUT:        adr x1, 0x
# INPUT-NEXT:   nop
# INPUT:      <_in_apart>:
# INPUT:        adrp x9, 0x
# INPUT:        add x1, x9, #0x

# CHECK-DAG: BOLT-INFO: the code at 0x{{.*}} forms the address of the end of the section __TEXT,__adrp
# CHECK-DAG: BOLT-INFO: the code at 0x{{.*}} forms the address of the end of the section __TEXT,__adr
# CHECK-DAG: BOLT-INFO: the code at 0x{{.*}} forms the address of the end of the section __TEXT,__apart
# CHECK-DAG: BOLT-INFO: the code at 0x{{.*}} forms the address of the end of the section __TEXT,__left
# CHECK-DAG: BOLT-INFO: _in_adrp is skipped: code or data with the address of the end of its section
# CHECK-DAG: BOLT-INFO: _in_adr is skipped: code or data with the address of the end of its section
# CHECK-DAG: BOLT-INFO: _in_apart is skipped: code or data with the address of the end of its section
# CHECK-DAG: BOLT-INFO: _in_left is skipped: code or data with the address of the end of its section
# CHECK:      BOLT-INFO: 6 out of 10 functions ({{.*}}% of the code) were optimized
# CHECK-NEXT: BOLT-INFO:   4 functions ({{.*}}% of the code) are skipped: code or data with the address of the end of its section
# CHECK-NOT:  are skipped

# CODE:      <_returns_inside>:
# CODE-NEXT:   b 0x{{.*}} <_returns_inside>
# CODE:      <_in_text>:
# CODE-NEXT:   b 0x{{.*}} <_in_text>
# CODE:      <_main>:
# CODE-NEXT:   b 0x{{.*}} <_main>
# CODE:      <_in_adrp>:
# CODE-NEXT:   stp x29, x30, [sp, #-0x10]!
# CODE:      <_in_adr>:
# CODE-NEXT:   stp x29, x30, [sp, #-0x10]!
# CODE:      <_in_apart>:
# CODE-NEXT:   stp x29, x30, [sp, #-0x10]!
# CODE:      <_in_far_apart>:
# CODE-NEXT:   b 0x{{.*}} <_in_far_apart>
# CODE:      <_in_start_only>:
# CODE-NEXT:   b 0x{{.*}} <_in_start_only>
# CODE:      <_in_left>:
# CODE-NEXT:   mov w0, #0x0
# CODE:      <_in_right>:
# CODE-NEXT:   b 0x{{.*}} <_in_right>

.macro PROLOGUE
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
.endm

.macro EPILOGUE
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc
.endm

  .text

## x0 and x1 are the bounds of a section. Returns 0 if the address that the
## function returns to is between them, and 1 otherwise.
  .globl _returns_inside
  .p2align 2
_returns_inside:
  .cfi_startproc
  cmp x30, x0
  ccmp x30, x1, #2, hs
  cset w0, hs
  ret
  .cfi_endproc

## The bounds of __TEXT,__text itself are not checked: its functions are
## emitted, and a program that checks like this one gets another result.
  .globl _in_text
  .p2align 2
_in_text:
  PROLOGUE
  adrp x0, "section$start$__TEXT$__text"@PAGE
  add x0, x0, "section$start$__TEXT$__text"@PAGEOFF
  adrp x1, "section$end$__TEXT$__text"@PAGE
  add x1, x1, "section$end$__TEXT$__text"@PAGEOFF
  bl _returns_inside
  EPILOGUE

## Returns 0 if the functions of the sections whose end BOLT sees run between
## the bounds of their section.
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
  bl _in_adrp
  mov w19, w0
  bl _in_adr
  orr w19, w19, w0, lsl #1
  bl _in_apart
  orr w19, w19, w0, lsl #2
  bl _in_left
  orr w19, w19, w0, lsl #3
## The address of the first function of __right, which is also the address of
## the end of __left: nothing in the image distinguishes the two.
  adrp x8, _in_right@PAGE
  add x8, x8, _in_right@PAGEOFF
  blr x8
  orr w0, w19, w0, lsl #4
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc

## Every section that follows starts at a multiple of 64 and does not end at
## one, so that it does not end where the next one starts. __right is the
## exception.

## The end of the section with `adrp` and `add`.
  .section __TEXT,__adrp,regular,pure_instructions
  .globl _in_adrp
  .p2align 6
_in_adrp:
  PROLOGUE
  adrp x0, "section$start$__TEXT$__adrp"@PAGE
  add x0, x0, "section$start$__TEXT$__adrp"@PAGEOFF
  adrp x1, "section$end$__TEXT$__adrp"@PAGE
  add x1, x1, "section$end$__TEXT$__adrp"@PAGEOFF
  bl _returns_inside
  EPILOGUE

## With `adr`, which the linker writes in place of the two instructions.
  .section __TEXT,__adr,regular,pure_instructions
  .globl _in_adr
  .p2align 6
_in_adr:
  PROLOGUE
  adrp x0, "section$start$__TEXT$__adr"@PAGE
  add x0, x0, "section$start$__TEXT$__adr"@PAGEOFF
Lpage:
  adrp x1, "section$end$__TEXT$__adr"@PAGE
Loffset:
  add x1, x1, "section$end$__TEXT$__adr"@PAGEOFF
  .loh AdrpAdd Lpage, Loffset
  bl _returns_inside
  EPILOGUE

## With three instructions between the `adrp` and the `add`.
  .section __TEXT,__apart,regular,pure_instructions
  .globl _in_apart
  .p2align 6
_in_apart:
  PROLOGUE
  adrp x9, "section$end$__TEXT$__apart"@PAGE
  adrp x0, "section$start$__TEXT$__apart"@PAGE
  add x0, x0, "section$start$__TEXT$__apart"@PAGEOFF
  mov x2, #0
  add x1, x9, "section$end$__TEXT$__apart"@PAGEOFF
  bl _returns_inside
  EPILOGUE

## With four instructions between them, which BOLT does not see: the function
## is emitted.
  .section __TEXT,__far_apart,regular,pure_instructions
  .globl _in_far_apart
  .p2align 6
_in_far_apart:
  PROLOGUE
  adrp x9, "section$end$__TEXT$__far_apart"@PAGE
  adrp x0, "section$start$__TEXT$__far_apart"@PAGE
  add x0, x0, "section$start$__TEXT$__far_apart"@PAGEOFF
  mov x2, #0
  mov x3, #0
  add x1, x9, "section$end$__TEXT$__far_apart"@PAGEOFF
  bl _returns_inside
  EPILOGUE

## Only the start of the section, which is the address of its first function.
  .section __TEXT,__start_only,regular,pure_instructions
  .globl _in_start_only
  .p2align 6
_in_start_only:
  .cfi_startproc
  adrp x0, "section$start$__TEXT$__start_only"@PAGE
  add x0, x0, "section$start$__TEXT$__start_only"@PAGEOFF
  ret
  .cfi_endproc

## __right starts where __left ends. _main takes the address of _in_right.
  .section __TEXT,__left,regular,pure_instructions
  .globl _in_left
  .p2align 6
_in_left:
  .cfi_startproc
  mov w0, #0
  ret
  .cfi_endproc

  .section __TEXT,__right,regular,pure_instructions
  .globl _in_right
  .p2align 2
_in_right:
  .cfi_startproc
  mov w0, #0
  ret
  .cfi_endproc
