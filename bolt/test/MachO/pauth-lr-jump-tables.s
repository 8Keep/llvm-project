## Check where llvm-bolt decides that a function of an arm64 Mach-O
## executable with a pacm hint (pac-ret+pc) is skipped: after the
## check of the jump tables, and before the rewriting of the table
## branches of the function itself.
##
## _hint_user has the hint and uses the table of _other_user. A table with
## two users is not analyzed, and both functions are skipped for that:
## the tables are examined first.
## _hint_table has the hint and a table of its own. It is skipped for
## the hint, and its table branch is not rewritten: the tables that are
## analyzed for new code are those of _plain and of _unbounded.
## _unbounded does not limit its index: its table ends where the table of
## _hint_next starts. _hint_next has the hint and is skipped, and its
## graph still shows that a table starts there: _unbounded moves.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: llvm-bolt %t.exe -o %t.bolt -v=2 | FileCheck %s
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

# CHECK-DAG: BOLT-INFO: cannot analyze the jump table of the branch at 0x{{[0-9a-f]+}} in _other_user: the table has several users
# CHECK-DAG: BOLT-INFO: cannot analyze the jump table of the branch at 0x{{[0-9a-f]+}} in _hint_user: the table has several users
# CHECK-DAG: BOLT-INFO: _other_user is skipped: jump table that could not be analyzed
# CHECK-DAG: BOLT-INFO: _hint_user is skipped: jump table that could not be analyzed
# CHECK-DAG: BOLT-INFO: _hint_table is skipped: a pac-ret+pc instruction or a pacm hint
# CHECK-DAG: BOLT-INFO: _hint_next is skipped: a pac-ret+pc instruction or a pacm hint
# CHECK:     BOLT-INFO: 2 jump tables in 2 functions were analyzed
# CHECK:     BOLT-INFO: 3 out of 7 functions

  .arch_extension pauth-lr
  .text

## Each of these functions returns 10 for 0, 11 for 1 and -1 otherwise.
## pacm before an instruction that neither signs nor checks does
## nothing, on a processor with the feature as well.
.macro SWITCH name, table, hint
  .globl \name
  .p2align 2
\name:
  .cfi_startproc
.if \hint
  pacm
  nop
.endif
  cmp w0, #1
  b.hi 2f
  mov w8, w0
  adrp x9, \table@PAGE
  add x9, x9, \table@PAGEOFF
  adr x10, 0f
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
0:
  mov w0, #10
  ret
1:
  mov w0, #11
  ret
2:
  mov w0, #-1
  ret
  .cfi_endproc
.endm

  SWITCH _plain, Lplain_table, 0
  SWITCH _hint_table, Lhint_table, 1
  SWITCH _other_user, Lshared_table, 0
  SWITCH _hint_user, Lshared_table, 1
  SWITCH _hint_next, Lhint_next_table, 1

## Returns 10 for 0 and 11 for 1, and ignores other arguments.
  .globl _unbounded
  .p2align 2
_unbounded:
  .cfi_startproc
  mov w8, w0
  adrp x9, Lunbounded_table@PAGE
  add x9, x9, Lunbounded_table@PAGEOFF
  adr x10, 0f
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
0:
  mov w0, #10
  ret
1:
  mov w0, #11
  ret
  .cfi_endproc

## Returns the number of wrong results of the six functions for 1.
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
  mov w0, #1
  bl _plain
  cmp w0, #11
  cinc w19, w19, ne
  mov w0, #1
  bl _hint_table
  cmp w0, #11
  cinc w19, w19, ne
  mov w0, #1
  bl _other_user
  cmp w0, #11
  cinc w19, w19, ne
  mov w0, #1
  bl _hint_user
  cmp w0, #11
  cinc w19, w19, ne
  mov w0, #1
  bl _unbounded
  cmp w0, #11
  cinc w19, w19, ne
  mov w0, #1
  bl _hint_next
  cmp w0, #11
  cinc w19, w19, ne
  mov w0, w19
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc

  .section __TEXT,__const
Lplain_table:
  .byte 0, 2
Lhint_table:
  .byte 0, 2
Lshared_table:
  .byte 0, 2
Lunbounded_table:
  .byte 0, 2
Lhint_next_table:
  .byte 0, 2
