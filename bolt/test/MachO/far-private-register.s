## Check what BOLT does in a Mach-O executable where the new code is out of
## the reach of a branch from the code that stays in place. A call loads the
## address of its target into the link register. A branch to other code goes
## through a stub that loads the address into x16, so a function is
## skipped if it branches to code that can read the x16 of its caller:
## assembly sources pass values in x16 and x17 between their own functions.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %clang %macho_cflags -c %s -o %t.near.o -Wa,--defsym,NEAR=1
# RUN: %macho_lld %t.near.o -o %t.near
# RUN: %macho_lld %t.o -o %t.far
# RUN: llvm-bolt %t.near -o %t.near.bolt -skip-funcs=_square,_add_x16,_pass,_syscall,_calls_writer,_set_x16 \
# RUN:   | FileCheck %s --check-prefix=NEAR
# RUN: llvm-bolt %t.far -o %t.far.bolt -skip-funcs=_square,_add_x16,_pass,_syscall,_calls_writer,_set_x16 -v=2 \
# RUN:   | FileCheck %s --check-prefix=FAR
# RUN: llvm-objdump -d --no-show-raw-insn %t.far.bolt \
# RUN:   | FileCheck %s --check-prefix=CODE
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ \
# RUN:   %t.near && %t.near.bolt && %t.far && %t.far.bolt %}

# NEAR-NOT: x16
# NEAR-NOT: load the address
# NEAR: BOLT-INFO: 12 out of 18 functions

## _tail_reader and _tail_chain branch to code that reads the x16 of its
## caller, directly and through a function that leaves the register alone.
## _tail_syscall branches to a system call, which has its number in x16.
# FAR-DAG: BOLT-INFO: _tail_reader is skipped: branch to code that can read x16
# FAR-DAG: BOLT-INFO: _tail_chain is skipped: branch to code that can read x16
# FAR-DAG: BOLT-INFO: _tail_syscall is skipped: branch to code that can read x16
## _ends_in_branch would return to _keeps_tail with another value in x16.
## _tail_writer moves: the code it branches to reads x16 only after a call to a
## function that writes the register first.
# FAR-DAG: BOLT-INFO: _ends_in_branch is skipped: a caller can read x16 after the call
# FAR: BOLT-INFO: {{[0-9]+}} calls load the address of their target
# FAR: BOLT-INFO: 8 out of 18 functions
# FAR: BOLT-INFO: entry redirects: 0 direct, 8 via branch islands, 0 not redirected

# CODE:      Disassembly of section __BOLT,__text:
# CODE:      <_keeps>:
# CODE:        mov x16, #0x64
# CODE-NEXT:   adrp x30, 0x
# CODE-NEXT:   add x30, x30, #0x
# CODE-NEXT:   blr x30
# CODE-NEXT:   add x0, x0, x16
# CODE:      <_tail_plain>:
# CODE:        adrp x16, 0x
# CODE-NEXT:   add x16, x16, #0x
# CODE-NEXT:   br x16

## With only this function selected, skipping it leaves no entry to redirect.
## This run writes a file without moving any code.
# RUN: %macho_bolt %t.far -o %t.selected --funcs-no-regex=_tail_syscall \
# RUN:   -v=2 > %t.selected.log 2>&1
# RUN: FileCheck %s --check-prefix=SELECTED < %t.selected.log
# RUN: llvm-readobj --file-headers %t.selected | FileCheck %s --check-prefix=IMAGE
# SELECTED: _tail_syscall is skipped: branch to code that can read x16
# SELECTED: 0 functions were emitted, 0 of them are redirected from their original code{{$}}
# IMAGE: Format: Mach-O arm64

  .text

## x0 = x0 * x0. Changes no other register.
  .globl _square
  .p2align 2
_square:
  mul x0, x0, x0
  ret

## x0 = x0 + x16.
  .globl _add_x16
  .p2align 2
_add_x16:
  add x0, x0, x16
  ret

## A system call with the number that its caller has put into x16.
  .globl _syscall
  .p2align 2
_syscall:
  svc #0x80
  ret

## Calls _add_x16 with the x16 of its caller.
  .globl _pass
  .p2align 2
_pass:
  stp x29, x30, [sp, #-16]!
  bl _add_x16
  ldp x29, x30, [sp], #16
  ret

## Keeps a value in x16 while it calls.
  .globl _keeps
  .p2align 2
_keeps:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  mov x16, #100
  bl _square
  add x0, x0, x16
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## Call code that reads x16.
  .globl _passes
  .p2align 2
_passes:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  mov x16, #200
  bl _add_x16
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

  .globl _chain
  .p2align 2
_chain:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  mov x16, #300
  bl _pass
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

  .globl _plain
  .p2align 2
_plain:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  bl _square
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## Branch to code that reads x16.
  .globl _tail_reader
  .p2align 2
_tail_reader:
  .cfi_startproc
  mov x16, #400
  b _add_x16
  .cfi_endproc

  .globl _tail_chain
  .p2align 2
_tail_chain:
  .cfi_startproc
  mov x16, #500
  b _pass
  .cfi_endproc

## getpid.
  .globl _tail_syscall
  .p2align 2
_tail_syscall:
  .cfi_startproc
  mov x16, #20
  b _syscall
  .cfi_endproc

  .globl _tail_plain
  .p2align 2
_tail_plain:
  .cfi_startproc
  mov x16, #600
  b _square
  .cfi_endproc

## x16 = 5.
  .globl _set_x16
  .p2align 2
_set_x16:
  mov x16, #5
  ret

## x0 = x0 + 5.
  .globl _calls_writer
  .p2align 2
_calls_writer:
  stp x29, x30, [sp, #-16]!
  bl _set_x16
  add x0, x0, x16
  ldp x29, x30, [sp], #16
  ret

  .globl _tail_writer
  .p2align 2
_tail_writer:
  .cfi_startproc
  mov x16, #800
  b _calls_writer
  .cfi_endproc

## x0 = (x0 + 1) * (x0 + 1). Leaves x16 alone.
  .globl _ends_in_branch
  .p2align 2
_ends_in_branch:
  .cfi_startproc
  add x0, x0, #1
  b _square
  .cfi_endproc

## Keeps a value in x16 while it calls a function that ends in a branch.
  .globl _keeps_tail
  .p2align 2
_keeps_tail:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  mov x16, #700
  bl _ends_in_branch
  add x0, x0, x16
  ldp x29, x30, [sp], #16
  ret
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
  bl _keeps
  mov x19, x0
  mov x0, #3
  bl _passes
  add x19, x19, x0
  mov x0, #3
  bl _chain
  add x19, x19, x0
  mov x0, #3
  bl _plain
  add x19, x19, x0
  mov x0, #3
  bl _tail_reader
  add x19, x19, x0
  mov x0, #3
  bl _tail_chain
  add x19, x19, x0
  mov x0, #3
  bl _tail_plain
  add x19, x19, x0
  mov x0, #3
  bl _tail_writer
  add x19, x19, x0
  mov x0, #3
  bl _keeps_tail
  add x19, x19, x0
  mov x8, #2263
  subs x19, x19, x8
  bl _tail_syscall
  cmp x0, #0
  ccmp x19, #0, #0, gt
  cset w0, ne
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc

.ifndef NEAR
  .zerofill __DATA,__bss,_far_bss,0x12C00000,14
.endif
