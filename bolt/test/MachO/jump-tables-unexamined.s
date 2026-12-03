## Check that a function of an arm64 Mach-O executable which BOLT does not
## examine confirms nothing about its jump tables: not where the table of
## another function ends, and not where its own branch goes. Such a function
## has no control flow graph, and what its instructions suggest when they are
## read in address order can be wrong. The functions _user,
## _f, _tail_owner and _clean_owner are skipped: because of what their
## graphs show, or because they are excluded by name, or because they are not
## selected, or because the profile does not have them.
##
## Where the table of a function that is emitted ends at a table of one of
## them, BOLT builds the control flow graph of the skipped function, only
## to check its tables: the graph of _clean_owner confirms its table, once
## the graph of _next_owner has confirmed the table that this one ends at,
## and the graph of _user does not. _tail_owner has a branch that BOLT cannot
## follow. _pointed_owner and _loaded_owner are not examined: the data of
## the image has a pointer to an address inside the first, and code loads
## the first instruction of the second, for which they are skipped whatever
## the user selects. _lp_owner and _pad_owner have an exception table. Their
## landing pads are entries of their graphs: that of _lp_owner is the
## only path to its table branch, and that of _pad_owner leads to its
## table branch without the address of the table. _end_owner would be
## skipped for the address of the end of its section, which the data of the
## image has, if it was not left out: that says nothing about its graph, and
## it is examined.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld -lc++abi %S/Inputs/jump-tables-unexamined.tbd %t.o \
# RUN:   -o %t.exe
# RUN: llvm-bolt %t.exe -o %t.bolt -v=1 > %t.bolt.log
# RUN: FileCheck %s --check-prefixes=CHECK,ALL < %t.bolt.log
# RUN: FileCheck %s --check-prefix=MOVES < %t.bolt.log
# RUN: llvm-bolt %t.exe -o %t.skip -v=1 \
# RUN:   --skip-funcs=_user,_f,_tail_owner,_clean_owner,_next_owner,_pointed_owner,_loaded_owner,_lp_owner,_pad_owner,_end_owner \
# RUN:   > %t.skip.log
# RUN: FileCheck %s --check-prefixes=CHECK,EXAMINED < %t.skip.log
# RUN: FileCheck %s --check-prefix=MOVES < %t.skip.log
# RUN: llvm-bolt %t.exe -o %t.funcs -v=1 \
# RUN:   --funcs=_neighbor,_m,_uses_prior,_before_clean,_before_pointed,_before_loaded,_before_lp,_before_pad,_before_end,_main \
# RUN:   > %t.funcs.log
# RUN: FileCheck %s --check-prefixes=CHECK,EXAMINED < %t.funcs.log
# RUN: FileCheck %s --check-prefix=MOVES < %t.funcs.log
# RUN: llvm-bolt %t.exe -o %t.lite -v=1 \
# RUN:   --data %p/Inputs/jump-tables-unexamined.fdata > %t.lite.log
# RUN: FileCheck %s --check-prefixes=CHECK,EXAMINED < %t.lite.log
# RUN: FileCheck %s --check-prefix=MOVES < %t.lite.log
# RUN: llvm-objdump -d --no-show-raw-insn -j __text %t.bolt \
# RUN:   | FileCheck %s --check-prefix=CODE-ALL
# RUN: llvm-objdump -d --no-show-raw-insn -j __text %t.skip \
# RUN:   | FileCheck %s --check-prefix=CODE
# RUN: llvm-objdump -d --no-show-raw-insn -j __text %t.lite \
# RUN:   | FileCheck %s --check-prefix=CODE
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && \
# RUN:   %t.bolt && %t.skip && %t.funcs && %t.lite %}

# EXAMINED: BOLT-INFO: 6 skipped functions were examined for the jump tables of other functions
# CHECK-DAG: BOLT-INFO: cannot use the jump table of the branch at 0x{{[0-9a-f]+}} in _neighbor: the size of the table is not known
# CHECK-DAG: BOLT-INFO: cannot use the jump table of the branch at 0x{{[0-9a-f]+}} in _uses_prior: the size of the table is not known
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _m leaves the value of the input in X11 and X10
# CHECK-DAG: BOLT-INFO: cannot use the jump table of the branch at 0x{{[0-9a-f]+}} in _before_pointed: the size of the table is not known
# CHECK-DAG: BOLT-INFO: cannot use the jump table of the branch at 0x{{[0-9a-f]+}} in _before_loaded: the size of the table is not known
# CHECK-DAG: BOLT-INFO: cannot use the jump table of the branch at 0x{{[0-9a-f]+}} in _before_pad: the size of the table is not known
## A reason for which a function that was selected for emission is skipped later
## does not invalidate what its graph confirmed.
# ALL: BOLT-INFO: {{ *}}1 functions ({{.*}}) are skipped: code or data with the address of the end of its section

## No message is about a function whose table ends at a table that is
## confirmed. These lines have runs of FileCheck of their own: the messages
## are between the lines that the group above matches, where FileCheck does
## not look for what must not be there.
# MOVES-NOT: in _before_clean:
# MOVES-NOT: in _before_lp:
# MOVES-NOT: in _before_end:

## The functions with a table that ends at a table which is not confirmed
## keep their code. The function with the call is emitted.
# CODE-LABEL: <_neighbor>:
# CODE-NEXT: adrp x9
# CODE-LABEL: <_m>:
# CODE-NEXT: b 0x
# CODE-LABEL: <_uses_prior>:
# CODE-NEXT: adrp x8
## The graph of the skipped function confirms the table that the table of
## this function ends at.
# CODE-LABEL: <_before_clean>:
# CODE-NEXT: b 0x
# CODE-LABEL: <_clean_owner>:
# CODE-NEXT: adrp x8
# CODE-LABEL: <_before_pointed>:
# CODE-NEXT: adrp x8
# CODE-LABEL: <_before_loaded>:
# CODE-NEXT: adrp x8
## A function with an exception table is examined like any other.
# CODE-LABEL: <_before_lp>:
# CODE-NEXT: b 0x
# CODE-LABEL: <_lp_owner>:
# CODE-NEXT: stp x29, x30
# CODE-LABEL: <_before_pad>:
# CODE-NEXT: adrp x8
# CODE-LABEL: <_before_end>:
# CODE-NEXT: b 0x

## The same three functions are emitted if nothing is left out.
# CODE-ALL-LABEL: <_before_clean>:
# CODE-ALL-NEXT: b 0x
# CODE-ALL-LABEL: <_before_lp>:
# CODE-ALL-NEXT: b 0x
# CODE-ALL-LABEL: <_before_end>:
# CODE-ALL-NEXT: b 0x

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
## The table of _before_clean, the table of _clean_owner.
  .p2align 2
TB:
  .long Lb0 - Lb0
  .long Lb1 - Lb0
TC:
  .long Lo0 - Lo0
  .long Lo1 - Lo0
TD:
  .long Lx0 - Lx0
  .long Lx1 - Lx0
  .long 0x7fffffff
## The table of _before_pointed, the table of _pointed_owner.
TP:
  .long Lq0 - Lq0
  .long Lq1 - Lq0
TQ:
  .long Lr0p - Lr0p
  .long Lr1p - Lr0p
  .long 0x7fffffff
## The table of _before_loaded, the table of _loaded_owner.
TL:
  .long Ll0 - Ll0
  .long Ll1 - Ll0
TW:
  .long Lw0 - Lw0
  .long Lw1 - Lw0
  .long 0x7fffffff
## The table of _before_lp, the table of _lp_owner.
TBL:
  .long Lbl0 - Lbl0
  .long Lbl1 - Lbl0
TLP:
  .long Llp0 - Llp0
  .long Llp1 - Llp0
  .long 0x7fffffff
## The table of _before_pad, the table of _pad_owner.
TBP:
  .long Lbp0 - Lbp0
  .long Lbp1 - Lbp0
TPD:
  .long Lpd0 - Lpd0
  .long Lpd1 - Lpd0
  .long 0x7fffffff
## The table of _before_end, the table of _end_owner.
TBE:
  .long Lbe0 - Lbe0
  .long Lbe1 - Lbe0
TEO:
  .long Leo0 - Leo0
  .long Leo1 - Leo0
  .long 0x7fffffff

## The exception table of _lp_owner and of _pad_owner, which have their
## call and its landing pad at the same offsets.
  .section __TEXT,__gcc_except_tab
  .p2align 2
GCC_except_table0:
  .byte 0xff, 0xff, 1
  .uleb128 Lpd_sites_end - Lpd_sites
Lpd_sites:
  .uleb128 Lpd_call - _pad_owner
  .uleb128 Lpd_after - Lpd_call
  .uleb128 Lpd_pad - _pad_owner
  .byte 0
Lpd_sites_end:

  .section __DATA,__const
  .p2align 3
## A pointer to an address inside _pointed_owner.
  .quad Lr1p
## The address of the end of the section of _end_owner.
  .quad section$end$__TEXT$__owner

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

## long before_clean(unsigned long i): 63 or 67. Its table ends where the
## table of _clean_owner starts.
  .globl _before_clean
  .p2align 2
_before_clean:
  .cfi_startproc
  adrp x8, TB@PAGE
  add x8, x8, TB@PAGEOFF
  adr x9, Lb0
  ldrsw x10, [x8, x0, lsl #2]
  add x9, x9, x10
  br x9
Lb0:
  mov w0, #63
  ret
Lb1:
  mov w0, #67
  ret
  .cfi_endproc

## long clean_owner(unsigned long i): 73 or 79. Its table ends where the
## table of _next_owner starts.
  .globl _clean_owner
  .p2align 2
_clean_owner:
  .cfi_startproc
  adrp x8, TC@PAGE
  add x8, x8, TC@PAGEOFF
  adr x9, Lo0
  ldrsw x10, [x8, x0, lsl #2]
  add x9, x9, x10
  br x9
Lo0:
  mov w0, #73
  ret
Lo1:
  mov w0, #79
  ret
  .cfi_endproc

## long next_owner(unsigned long i): 83 or 89.
  .globl _next_owner
  .p2align 2
_next_owner:
  .cfi_startproc
  adrp x8, TD@PAGE
  add x8, x8, TD@PAGEOFF
  adr x9, Lx0
  ldrsw x10, [x8, x0, lsl #2]
  add x9, x9, x10
  br x9
Lx0:
  mov w0, #83
  ret
Lx1:
  mov w0, #89
  ret
  .cfi_endproc

## long before_pointed(unsigned long i): 91 or 93. Its table ends where the
## table of _pointed_owner starts.
  .globl _before_pointed
  .p2align 2
_before_pointed:
  .cfi_startproc
  adrp x8, TP@PAGE
  add x8, x8, TP@PAGEOFF
  adr x9, Lq0
  ldrsw x10, [x8, x0, lsl #2]
  add x9, x9, x10
  br x9
Lq0:
  mov w0, #91
  ret
Lq1:
  mov w0, #93
  ret
  .cfi_endproc

## long pointed_owner(unsigned long i): 95 or 97.
  .globl _pointed_owner
  .p2align 2
_pointed_owner:
  .cfi_startproc
  adrp x8, TQ@PAGE
  add x8, x8, TQ@PAGEOFF
  adr x9, Lr0p
  ldrsw x10, [x8, x0, lsl #2]
  add x9, x9, x10
  br x9
Lr0p:
  mov w0, #95
  ret
Lr1p:
  mov w0, #97
  ret
  .cfi_endproc

## long before_loaded(unsigned long i): 99 or 101. Its table ends where the
## table of _loaded_owner starts.
  .globl _before_loaded
  .p2align 2
_before_loaded:
  .cfi_startproc
  adrp x8, TL@PAGE
  add x8, x8, TL@PAGEOFF
  adr x9, Ll0
  ldrsw x10, [x8, x0, lsl #2]
  add x9, x9, x10
  br x9
Ll0:
  mov w0, #99
  ret
Ll1:
  mov w0, #101
  ret
  .cfi_endproc

## long loaded_owner(unsigned long i): 103 or 105.
  .globl _loaded_owner
  .p2align 2
_loaded_owner:
  .cfi_startproc
  adrp x8, TW@PAGE
  add x8, x8, TW@PAGEOFF
  adr x9, Lw0
  ldrsw x10, [x8, x0, lsl #2]
  add x9, x9, x10
  br x9
Lw0:
  mov w0, #103
  ret
Lw1:
  mov w0, #105
  ret
  .cfi_endproc

## unsigned peek(void): the first instruction of _loaded_owner.
  .globl _peek
  .p2align 2
_peek:
  .cfi_startproc
  adr x8, _loaded_owner
  ldr w0, [x8]
  ret
  .cfi_endproc

## long before_lp(unsigned long i): 107 or 109. Its table ends where the
## table of _lp_owner starts.
  .globl _before_lp
  .p2align 2
_before_lp:
  .cfi_startproc
  adrp x8, TBL@PAGE
  add x8, x8, TBL@PAGEOFF
  adr x9, Lbl0
  ldrsw x10, [x8, x0, lsl #2]
  add x9, x9, x10
  br x9
Lbl0:
  mov w0, #107
  ret
Lbl1:
  mov w0, #109
  ret
  .cfi_endproc

## long lp_owner(unsigned long i): 111 or 113.
  .globl _lp_owner
  .p2align 2
_lp_owner:
  .cfi_startproc
  .cfi_personality 155, ___gxx_personality_v0
  .cfi_lsda 16, GCC_except_table0
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  and x15, x0, #1
Llp_call:
  bl _harmless
Llp_after:
  b Llp_direct
  nop
## The landing pad of the call: the only path to the instructions that set
## the address of the table and to the table branch.
Llp_pad:
  adrp x8, TLP@PAGE
  add x8, x8, TLP@PAGEOFF
  and x0, x15, #1
  adr x9, Llp0
  ldrsw x10, [x8, x0, lsl #2]
  add x9, x9, x10
  br x9
Llp0:
  mov w0, #111
  b Llp_out
Llp1:
  mov w0, #113
Llp_out:
  ldp x29, x30, [sp], #16
  ret
## What the function returns if nothing is thrown.
Llp_direct:
  lsl w0, w15, #1
  add w0, w0, #111
  b Llp_out
  .cfi_endproc

## long before_pad(unsigned long i): 115 or 117. Its table ends where the
## table of _pad_owner starts.
  .globl _before_pad
  .p2align 2
_before_pad:
  .cfi_startproc
  adrp x8, TBP@PAGE
  add x8, x8, TBP@PAGEOFF
  adr x9, Lbp0
  ldrsw x10, [x8, x0, lsl #2]
  add x9, x9, x10
  br x9
Lbp0:
  mov w0, #115
  ret
Lbp1:
  mov w0, #117
  ret
  .cfi_endproc

## long pad_owner(unsigned long i): 119 or 121.
  .globl _pad_owner
  .p2align 2
_pad_owner:
  .cfi_startproc
  .cfi_personality 155, ___gxx_personality_v0
  .cfi_lsda 16, GCC_except_table0
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  mov x15, x0
Lpd_call:
  bl _harmless
Lpd_after:
  adrp x8, TPD@PAGE
  add x8, x8, TPD@PAGEOFF
## The landing pad of the call, after these instructions.
Lpd_pad:
  nop
  nop
  and x0, x15, #1
  adr x9, Lpd0
  ldrsw x10, [x8, x0, lsl #2]
  add x9, x9, x10
  br x9
Lpd0:
  mov w0, #119
  b Lpd_out
Lpd1:
  mov w0, #121
Lpd_out:
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## A function that changes no register.
  .globl _harmless
  .p2align 2
_harmless:
  .cfi_startproc
  ret
  .cfi_endproc

## long before_end(unsigned long i): 123 or 125. Its table ends where the
## table of _end_owner starts.
  .globl _before_end
  .p2align 2
_before_end:
  .cfi_startproc
  adrp x8, TBE@PAGE
  add x8, x8, TBE@PAGEOFF
  adr x9, Lbe0
  ldrsw x10, [x8, x0, lsl #2]
  add x9, x9, x10
  br x9
Lbe0:
  mov w0, #123
  ret
Lbe1:
  mov w0, #125
  ret
  .cfi_endproc

## long end_owner(unsigned long i): 127 or 129, in a section of its own.
  .section __TEXT,__owner,regular,pure_instructions
  .globl _end_owner
  .p2align 2
_end_owner:
  .cfi_startproc
  adrp x8, TEO@PAGE
  add x8, x8, TEO@PAGEOFF
  and x0, x0, #1
  adr x9, Leo0
  ldrsw x10, [x8, x0, lsl #2]
  add x9, x9, x10
  br x9
Leo0:
  mov w0, #127
  ret
Leo1:
  mov w0, #129
  ret
  .cfi_endproc

  .section __TEXT,__text,regular,pure_instructions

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
  mov x0, #0
  bl _before_clean
  cmp w0, #63
  cset w8, ne
  orr w19, w19, w8
  mov x0, #1
  bl _before_clean
  cmp w0, #67
  cset w8, ne
  orr w19, w19, w8
  mov x0, #0
  bl _clean_owner
  cmp w0, #73
  cset w8, ne
  orr w19, w19, w8
  mov x0, #1
  bl _clean_owner
  cmp w0, #79
  cset w8, ne
  orr w19, w19, w8
  mov x0, #0
  bl _next_owner
  cmp w0, #83
  cset w8, ne
  orr w19, w19, w8
  mov x0, #1
  bl _next_owner
  cmp w0, #89
  cset w8, ne
  orr w19, w19, w8
  mov x0, #0
  bl _before_pointed
  cmp w0, #91
  cset w8, ne
  orr w19, w19, w8
  mov x0, #1
  bl _before_pointed
  cmp w0, #93
  cset w8, ne
  orr w19, w19, w8
  mov x0, #0
  bl _pointed_owner
  cmp w0, #95
  cset w8, ne
  orr w19, w19, w8
  mov x0, #1
  bl _pointed_owner
  cmp w0, #97
  cset w8, ne
  orr w19, w19, w8
  mov x0, #0
  bl _before_loaded
  cmp w0, #99
  cset w8, ne
  orr w19, w19, w8
  mov x0, #1
  bl _before_loaded
  cmp w0, #101
  cset w8, ne
  orr w19, w19, w8
  mov x0, #0
  bl _loaded_owner
  cmp w0, #103
  cset w8, ne
  orr w19, w19, w8
  mov x0, #1
  bl _loaded_owner
  cmp w0, #105
  cset w8, ne
  orr w19, w19, w8
  mov x0, #0
  bl _before_lp
  cmp w0, #107
  cset w8, ne
  orr w19, w19, w8
  mov x0, #1
  bl _before_lp
  cmp w0, #109
  cset w8, ne
  orr w19, w19, w8
  mov x0, #0
  bl _lp_owner
  cmp w0, #111
  cset w8, ne
  orr w19, w19, w8
  mov x0, #1
  bl _lp_owner
  cmp w0, #113
  cset w8, ne
  orr w19, w19, w8
  mov x0, #0
  bl _before_pad
  cmp w0, #115
  cset w8, ne
  orr w19, w19, w8
  mov x0, #1
  bl _before_pad
  cmp w0, #117
  cset w8, ne
  orr w19, w19, w8
  mov x0, #0
  bl _pad_owner
  cmp w0, #119
  cset w8, ne
  orr w19, w19, w8
  mov x0, #1
  bl _pad_owner
  cmp w0, #121
  cset w8, ne
  orr w19, w19, w8
  mov x0, #0
  bl _before_end
  cmp w0, #123
  cset w8, ne
  orr w19, w19, w8
  mov x0, #1
  bl _before_end
  cmp w0, #125
  cset w8, ne
  orr w19, w19, w8
  mov x0, #0
  bl _end_owner
  cmp w0, #127
  cset w8, ne
  orr w19, w19, w8
  mov x0, #1
  bl _end_owner
  cmp w0, #129
  cset w8, ne
  orr w19, w19, w8
  mov w0, w19
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc
