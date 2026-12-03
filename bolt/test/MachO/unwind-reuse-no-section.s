## Check what BOLT does with an arm64 Mach-O file whose unwind table has room
## for new code only if it leaves out the entries of the code that no longer
## runs, and whose load commands have no room for the section header of the new
## code. A run that emits no function does not need that room: it continues as
## before and says what would help. With --macho-allow-sectionless the functions
## move.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld_nopad -headerpad 0x48 %t.o -o %t.raw
# RUN: %python %S/Inputs/tighten-unwind.py %t.raw %t.exe 64
# RUN: llvm-bolt %t.exe -o %t.bolt | FileCheck %s
# RUN: llvm-bolt %t.exe -o %t.keep --macho-reuse-unwind-entries=0 \
# RUN:   | FileCheck %s --check-prefix=KEEP
# RUN: cmp %t.bolt %t.keep
# RUN: llvm-bolt %t.exe -o %t.bare --macho-allow-sectionless \
# RUN:   | FileCheck %s --check-prefix=BARE
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.raw && %t.bolt && %t.bare %}

# CHECK:      BOLT-INFO: the unwind table has room for the new code of 0 out of 13 functions that have unwind information.
# CHECK-NEXT: BOLT-INFO: the unwind table has room for the new code of 13 functions if it reuses the table entries of moved functions, but the load commands have no room for the section of the new code. --macho-allow-sectionless emits it without a section
# CHECK:      BOLT-INFO: 0 out of 25 functions

# KEEP:     BOLT-INFO: the unwind table has room for the new code of 0 out of 13 functions that have unwind information.
# KEEP-NOT: reuses the table entries
# KEEP:     BOLT-INFO: 0 out of 25 functions

# BARE-NOT: the unwind table has room for
# BARE:     BOLT-INFO: the plan of the unwind table reuses the table entries of 13 moved functions
# BARE:     BOLT-INFO: 13 out of 25 functions
# BARE:     BOLT-INFO: the new code has no section or symbols.

  .text

## A function that moves. All of them are unwound the same way: their new
## code has one entry of the table.
  .macro moved name
  .globl \name
  .p2align 2
\name:
  .cfi_startproc
  sub sp, sp, #16
  .cfi_def_cfa_offset 16
  add w0, w0, #1
  add sp, sp, #16
  ret
  .cfi_endproc
  .endm

## A function that is skipped, between two that move: a debugger
## continues after its trap. These are unwound the same way too, and have
## one entry once the code between them is dead.
  .macro kept name
  .globl \name
  .p2align 2
\name:
  .cfi_startproc
  sub sp, sp, #32
  .cfi_def_cfa_offset 32
  cbnz w0, 0f
  brk #0xf000
0:
  add w0, w0, #1
  add sp, sp, #32
  ret
  .cfi_endproc
  .endm

  moved _a1
  kept _b1
  moved _a2
  kept _b2
  moved _a3
  kept _b3
  moved _a4
  kept _b4
  moved _a5
  kept _b5
  moved _a6
  kept _b6
  moved _a7
  kept _b7
  moved _a8
  kept _b8
  moved _a9
  kept _b9
  moved _a10
  kept _b10
  moved _a11
  kept _b11
  moved _a12
  kept _b12

## Returns 0 if every function added what it adds.
  .globl _main
  .p2align 2
_main:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  mov w0, #0
  bl _a1
  bl _b1
  bl _a2
  bl _b2
  bl _a3
  bl _b3
  bl _a4
  bl _b4
  bl _a5
  bl _b5
  bl _a6
  bl _b6
  bl _a7
  bl _b7
  bl _a8
  bl _b8
  bl _a9
  bl _b9
  bl _a10
  bl _b10
  bl _a11
  bl _b11
  bl _a12
  bl _b12
  sub w0, w0, #24
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

  .subsections_via_symbols
