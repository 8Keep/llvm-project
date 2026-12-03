## Check that a function of a Mach-O executable is skipped if it has a
## branch to the instructions that fill the space between it and the next
## function. Execution continues with the function that follows: with 0 as
## its argument, _conditional and _unconditional continue with the function
## that is aligned after them. The padding is not part of the new code.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: llvm-objdump -d --no-show-raw-insn %t.exe \
# RUN:   | FileCheck %s --check-prefix=INPUT
# RUN: llvm-bolt %t.exe -o %t.bolt -v=2 2>&1 | FileCheck %s
# RUN: llvm-objdump -d --no-show-raw-insn %t.bolt \
# RUN:   | FileCheck %s --check-prefix=CODE
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

# INPUT:      <_conditional>:
# INPUT-NEXT:   cbz w0, 0x[[#%x,PADDING:]] <_conditional+0xc>
# INPUT-NEXT:   mov w0, #0x1
# INPUT-NEXT:   ret
# INPUT-NEXT: [[#PADDING]]: nop
# INPUT-EMPTY:
# INPUT-NEXT: <_seven>:

# CHECK-DAG: BOLT-INFO: _conditional is skipped: branch to the padding that follows it
# CHECK-DAG: BOLT-INFO: _unconditional is skipped: branch to the padding that follows it
# CHECK:     BOLT-INFO: 3 out of 5 functions ({{.*}}% of the code) were optimized

# CODE:      <_conditional>:
# CODE-NEXT:   cbz w0, 0x
# CODE:      <_seven>:
# CODE-NEXT:   b 0x{{.*}} <_seven>
# CODE:      <_unconditional>:
# CODE-NEXT:   cbnz w0, 0x

  .text

  .globl _conditional
  .p2align 4
_conditional:
  .cfi_startproc
  cbz w0, Lseven
  mov w0, #1
  ret
  .cfi_endproc
Lseven:

  .globl _seven
  .p2align 4
_seven:
  .cfi_startproc
  mov w0, #7
  ret
  .cfi_endproc

  .globl _unconditional
  .p2align 4
_unconditional:
  .cfi_startproc
  cbnz w0, Lreturn
  b Lnine
Lreturn:
  ret
  .cfi_endproc
Lnine:

  .globl _nine
  .p2align 4
_nine:
  .cfi_startproc
  mov w0, #9
  ret
  .cfi_endproc

## Return 0 if _conditional(0) is 7 and _unconditional(0) is 9.
  .globl _main
  .p2align 4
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
  bl _conditional
  mov w19, w0
  mov w0, #0
  bl _unconditional
  add w19, w19, w0, lsl #8
  mov w8, #0x907
  cmp w19, w8
  cset w0, ne
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc
