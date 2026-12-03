## Check how BOLT handles the end of a function of a Mach-O executable. The code
## that follows a function in the input does not follow its new code. BOLT
## decides by the last instruction of the function in the input: after a return,
## an unconditional branch or a trap, execution does not continue; after a call
## it can: for the two calls of this test, which are not tail calls, the new
## code gets a branch to what follows the function in the input; after anything
## else, like a conditional branch, the function is skipped.
##
## The call in _ends_call returns into _after_call, and _falls_through runs
## into _one. Assembly fixes their order; end-of-function.c checks calls and
## traps emitted by clang.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: llvm-bolt %t.exe -o %t.bolt -v=2 | FileCheck %s
# RUN: llvm-objdump -d --no-show-raw-insn %t.bolt \
# RUN:   | FileCheck %s --check-prefix=CODE
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

# CHECK-DAG: BOLT-INFO: _ends_conditional is skipped: no instruction that ends the function
# CHECK-DAG: BOLT-INFO: _ends_cbz is skipped: no instruction that ends the function
# CHECK-DAG: BOLT-INFO: _ends_tbz is skipped: no instruction that ends the function
# CHECK-DAG: BOLT-INFO: _falls_through is skipped: no instruction that ends the function
# CHECK:     BOLT-INFO: 9 out of 13 functions ({{.*}}% of the code) were optimized
# CHECK:     BOLT-INFO:   4 functions ({{.*}}% of the code) are skipped: no instruction that ends the function

# CODE:      <_ends_ret>:
# CODE-NEXT:   b 0x{{.*}} <_ends_ret>
# CODE:      <_ends_branch>:
# CODE-NEXT:   b 0x{{.*}} <_ends_branch>
# CODE:      <_ends_brk>:
# CODE-NEXT:   b 0x{{.*}} <_ends_brk>
# CODE:      <_ends_udf>:
# CODE-NEXT:   b 0x{{.*}} <_ends_udf>
# CODE:      <_ends_call>:
# CODE-NEXT:   b 0x{{.*}} <_ends_call>
# CODE:      <_after_call>:
# CODE-NEXT:   b 0x{{.*}} <_after_call>
# CODE:      <_ends_computed_call>:
# CODE-NEXT:   b 0x{{.*}} <_ends_computed_call>
## The code that stays in place is not changed.
# CODE:      <_ends_conditional>:
# CODE-NEXT:   cmp w0, #0x1
# CODE-NEXT:   b.eq 0x{{.*}} <_one>
# CODE:      <_ends_cbz>:
# CODE-NEXT:   cbz w0, 0x{{.*}} <_one>
# CODE:      <_ends_tbz>:
# CODE-NEXT:   tbz w0, #0x0, 0x{{.*}} <_one>
# CODE:      <_falls_through>:
# CODE-NEXT:   add w0, w0, #0x1
# CODE:      <_one>:

## The new code of a function that ends with a call continues with what
## follows the function in the input.
# CODE:      Disassembly of section __BOLT,__text:
# CODE:      <_ends_call>:
# CODE:        bl 0x{{.*}} <_ends_ret>
# CODE-NEXT:   b 0x{{.*}} <_after_call>
# CODE:      <_ends_computed_call>:
# CODE:        blr x8
# CODE-NEXT:   b 0x{{.*}} <_ends_conditional>

  .text

  .globl _ends_ret
  .p2align 2
_ends_ret:
  .cfi_startproc
  add w0, w0, #1
  ret
  .cfi_endproc

  .globl _ends_branch
  .p2align 2
_ends_branch:
  .cfi_startproc
  add w0, w0, #2
  b _ends_ret
  .cfi_endproc

## Returns its argument if that is not 0, and stops with a trap otherwise.
  .globl _ends_brk
  .p2align 2
_ends_brk:
  .cfi_startproc
  cbz w0, Lbrk
  ret
Lbrk:
  brk #0x2a
  .cfi_endproc

  .globl _ends_udf
  .p2align 2
_ends_udf:
  .cfi_startproc
  cbz w0, Ludf
  ret
Ludf:
  udf #1
  .cfi_endproc

## The call returns to the first instruction of _after_call, which returns
## to the caller of _ends_call.
  .globl _ends_call
  .p2align 2
_ends_call:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  bl _ends_ret
  .cfi_endproc

  .globl _after_call
  .p2align 2
_after_call:
  .cfi_startproc
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  add w0, w0, #4
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## Calls the function that its second argument points to with 2. The call
## returns to the first instruction of _ends_conditional.
  .globl _ends_computed_call
  .p2align 2
_ends_computed_call:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  mov x8, x1
  mov w0, #2
  blr x8
  .cfi_endproc

## Execution continues with _ends_cbz if the branch is not taken. With 3,
## no branch of the functions up to _one is taken, and _one returns 100.
  .globl _ends_conditional
  .p2align 2
_ends_conditional:
  .cfi_startproc
  cmp w0, #1
  b.eq Lone
  .cfi_endproc

  .globl _ends_cbz
  .p2align 2
_ends_cbz:
  .cfi_startproc
  cbz w0, Lone
  .cfi_endproc

  .globl _ends_tbz
  .p2align 2
_ends_tbz:
  .cfi_startproc
  tbz w0, #0, Lone
  .cfi_endproc

  .globl _falls_through
  .p2align 2
_falls_through:
  .cfi_startproc
  add w0, w0, #1
  .cfi_endproc

  .globl _one
  .p2align 2
_one:
Lone:
  .cfi_startproc
  cmp w0, #1
  mov w8, #100
  csel w0, w0, w8, eq
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## Call a function and compare its result with a number.
.macro CHECK
  add w19, w19, #1
  mov w0, #$1
  bl $0
  cmp w0, #$2
  b.ne Lexit
.endm

## Return 0 if every function returned what it returns in the input, else the
## number of the first call that did not.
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
  CHECK _ends_ret, 1, 2
  CHECK _ends_branch, 1, 4
  CHECK _ends_brk, 7, 7
  CHECK _ends_udf, 7, 7
  CHECK _ends_call, 1, 6
  adrp x1, _ends_ret@PAGE
  add x1, x1, _ends_ret@PAGEOFF
  CHECK _ends_computed_call, 0, 100
  mov w19, #0
Lexit:
  mov w0, w19
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc
