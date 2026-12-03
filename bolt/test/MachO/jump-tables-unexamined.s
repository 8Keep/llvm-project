## Check that a function of an arm64 Mach-O executable which BOLT does not
## examine confirms nothing about its jump tables: not where the table of
## another function ends, and not where its own branch goes. Such a function
## has no control flow graph, and what its instructions suggest when they are
## read in address order can be wrong. The functions _user,
## _f and _tail_owner are skipped: because of what their graphs show, or
## because they are excluded by name, or because they are not selected, or
## because the profile does not have them.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %S/Inputs/jump-tables-unexamined.tbd %t.o -o %t.exe
# RUN: llvm-bolt %t.exe -o %t.bolt -v=1 | FileCheck %s
# RUN: llvm-bolt %t.exe -o %t.skip -v=1 \
# RUN:   --skip-funcs=_user,_f,_tail_owner | FileCheck %s
# RUN: llvm-bolt %t.exe -o %t.funcs -v=1 \
# RUN:   --funcs=_neighbor,_m,_uses_prior,_main | FileCheck %s
# RUN: llvm-bolt %t.exe -o %t.lite -v=1 \
# RUN:   --data %p/Inputs/jump-tables-unexamined.fdata | FileCheck %s
# RUN: llvm-objdump -d --no-show-raw-insn -j __text %t.skip \
# RUN:   | FileCheck %s --check-prefix=CODE
# RUN: llvm-objdump -d --no-show-raw-insn -j __text %t.lite \
# RUN:   | FileCheck %s --check-prefix=CODE
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && \
# RUN:   %t.bolt && %t.skip && %t.funcs && %t.lite %}

# CHECK-DAG: BOLT-INFO: cannot use the jump table of the branch at 0x{{[0-9a-f]+}} in _neighbor: the size of the table is not known
# CHECK-DAG: BOLT-INFO: cannot use the jump table of the branch at 0x{{[0-9a-f]+}} in _uses_prior: the size of the table is not known
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _m leaves the value of the input in X11 and X10

## The functions with a table that ends at a table which is not confirmed
## keep their code. The function with the call is emitted.
# CODE-LABEL: <_neighbor>:
# CODE-NEXT: adrp x9
# CODE-LABEL: <_m>:
# CODE-NEXT: b 0x
# CODE-LABEL: <_uses_prior>:
# CODE-NEXT: adrp x8

  .section __TEXT,__const
  .p2align 2
## The table of _neighbor, the two tables of _user.
TN:
  .long Ln0 - Ln0
  .long Ln1 - Ln0
T0:
  .long Lc0 - Lc0
  .long Lc1 - Lc0
TU:
  .long Lu0 - Lu0
  .long Lu1 - Lu0
  .long 0x7fffffff
## The table of _m, the three tables of _f.
TM:
  .long Lm0 - Lmbase
  .long Lm1 - Lmbase
  .long 0x7fffffff
TF0:
  .long Lf0 - Lfbase0
  .long Lf1 - Lfbase0
  .long 0x7fffffff
Treal:
  .long Lr0 - Lfbase1
  .long Lr1 - Lfbase1
  .long 0x7fffffff
Tfake:
  .long Lg0 - Lfbase1
  .long Lg1 - Lfbase1
  .long 0x7fffffff
## The table of _uses_prior, the table of _tail_owner.
Lprior:
  .byte (Lp0 - Lp0) / 4, (Lp1 - Lp0) / 4
Lnext:
  .byte (Lt0 - Lt0) / 4, (Lt1 - Lt0) / 4, 255

  .section __TEXT,__text,regular,pure_instructions

## long neighbor(unsigned long i): 20 + i for i = 0, 1. The code does not
## limit the index: the table is assumed to end where the next table starts.
  .globl _neighbor
  .p2align 2
_neighbor:
  .cfi_startproc
  adrp x9, TN@PAGE
  add x9, x9, TN@PAGEOFF
  adr x10, Ln0
  ldrsw x11, [x9, x0, lsl #2]
  add x10, x10, x11
  br x10
Ln0:
  mov w0, #20
  ret
Ln1:
  mov w0, #21
  ret
  .cfi_endproc

## long user(unsigned long which, unsigned long i): 40 + i for which = 1.
## The first branch goes to Lc0 or Lc1. Lc0 puts the address of the second
## entry of TN into x20 and calls abort. Lc1 follows it and branches through
## the table whose address the function put into x20 at its start. Read in
## address order, the instruction before the second branch
## that sets x20 is that of Lc0: the second entry of TN would be the start
## of a table, and TN would have one entry.
  .globl _user
  .p2align 2
_user:
  .cfi_startproc
  stp x20, x19, [sp, #-32]!
  stp x29, x30, [sp, #16]
  add x29, sp, #16
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  .cfi_offset w19, -24
  .cfi_offset w20, -32
  adrp x20, TU@PAGE
  add x20, x20, TU@PAGEOFF
  and x8, x0, #1
  adrp x9, T0@PAGE
  add x9, x9, T0@PAGEOFF
  adr x10, Lc0
  ldrsw x11, [x9, x8, lsl #2]
  add x10, x10, x11
  br x10
Lc0:
  adrp x20, TN@PAGE
  add x20, x20, TN@PAGEOFF + 4
  ldr w0, [x20]
  bl _abort
Lc1:
  and x8, x1, #1
  adr x10, Lu0
  ldrsw x11, [x20, x8, lsl #2]
  add x10, x10, x11
  br x10
Lu0:
  mov w0, #40
  b Lu_out
Lu1:
  mov w0, #41
Lu_out:
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc

## long f(unsigned long which, unsigned long i). The second branch uses the
## table whose address the function put into x20 at its start, Treal: its
## case 0 returns what the caller left in x11. Between the two branches, on
## a path that ends in abort, the function puts the address of another table,
## Tfake, into x20. Read in address order, the second branch
## uses Tfake, whose cases do not read x11.
  .globl _f
  .p2align 2
_f:
  .cfi_startproc
  stp x20, x19, [sp, #-32]!
  stp x29, x30, [sp, #16]
  add x29, sp, #16
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  .cfi_offset w19, -24
  .cfi_offset w20, -32
  adrp x20, Treal@PAGE
  add x20, x20, Treal@PAGEOFF
  and x8, x0, #1
  adrp x9, TF0@PAGE
  add x9, x9, TF0@PAGEOFF
Lfbase0:
  adr x13, Lfbase0
  ldrsw x14, [x9, x8, lsl #2]
  add x13, x13, x14
  br x13
Lf0:
  adrp x20, Tfake@PAGE
  add x20, x20, Tfake@PAGEOFF
  bl _abort
Lf1:
  and x8, x1, #1
Lfbase1:
  adr x13, Lfbase1
  ldrsw x14, [x20, x8, lsl #2]
  add x13, x13, x14
  br x13
Lr0:
  mov x0, x11
  b Lf_out
Lr1:
  mov x0, #-2
  b Lf_out
Lg0:
  mov x0, #-3
  b Lf_out
Lg1:
  mov x0, #-4
Lf_out:
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc

## long m(unsigned long i): for i = 1, what f makes of the entry of the
## table that the branch went through, which the branch leaves in x11: 24 in
## the input.
  .globl _m
  .p2align 2
_m:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  and x8, x0, #1
  adrp x9, TM@PAGE
  add x9, x9, TM@PAGEOFF
Lmbase:
  adr x10, Lmbase
  ldrsw x11, [x9, x8, lsl #2]
  add x10, x10, x11
  br x10
Lm0:
  mov x0, #-1
  b Lm_out
Lm1:
  mov x0, #1
  mov x1, #0
  bl _f
Lm_out:
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## int uses_prior(unsigned i): 31 or 47. Its table ends where the table of
## _tail_owner starts.
  .globl _uses_prior
  .p2align 2
_uses_prior:
  .cfi_startproc
  adrp x8, Lprior@PAGE
  add x8, x8, Lprior@PAGEOFF
  adr x9, Lp0
  ldrb w10, [x8, x0]
  add x9, x9, x10, lsl #2
  br x9
Lp0:
  mov w0, #31
  ret
Lp1:
  mov w0, #47
  ret
  .cfi_endproc

## int tail_owner(unsigned i, unsigned other): 53 or 61 for other = 0. The
## function has a branch to an address that its caller passes.
  .globl _tail_owner
  .p2align 2
_tail_owner:
  .cfi_startproc
  cbnz w1, Lt_other
  adrp x8, Lnext@PAGE
  add x8, x8, Lnext@PAGEOFF
  and x0, x0, #1
  adr x9, Lt0
  ldrb w10, [x8, x0]
  add x9, x9, x10, lsl #2
  br x9
Lt0:
  mov w0, #53
  ret
Lt1:
  mov w0, #61
  ret
Lt_other:
  br x3
  .cfi_endproc

## Return 0 if the functions return what they return in the input. A wrong
## jump table can make the program run forever: it ends itself after ten
## seconds.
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
  mov w0, #10
  bl _alarm
  mov w19, #0
  mov x0, #0
  bl _neighbor
  cmp w0, #20
  cset w8, ne
  orr w19, w19, w8
  mov x0, #1
  bl _neighbor
  cmp w0, #21
  cset w8, ne
  orr w19, w19, w8
  mov x0, #1
  mov x1, #0
  bl _user
  cmp w0, #40
  cset w8, ne
  orr w19, w19, w8
  mov x0, #1
  mov x1, #1
  bl _user
  cmp w0, #41
  cset w8, ne
  orr w19, w19, w8
  mov x0, #1
  bl _m
  cmp x0, #24
  cset w8, ne
  orr w19, w19, w8
  mov x0, #0
  bl _uses_prior
  cmp w0, #31
  cset w8, ne
  orr w19, w19, w8
  mov x0, #1
  bl _uses_prior
  cmp w0, #47
  cset w8, ne
  orr w19, w19, w8
  mov x0, #0
  mov x1, #0
  bl _tail_owner
  cmp w0, #53
  cset w8, ne
  orr w19, w19, w8
  mov x0, #1
  mov x1, #0
  bl _tail_owner
  cmp w0, #61
  cset w8, ne
  orr w19, w19, w8
  mov w0, w19
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc
