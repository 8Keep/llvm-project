## The first function's calls expand after the unwind budget has been set.
## A direct branch can no longer reach the functions after it, so their
## original unwind rows are still needed. Fill the linker's unwind page with
## ordinary leaf/frame pairs that are skipped. The input is used exactly
## as ld64.lld writes it; nothing resizes or patches its sections.
# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld_nopad -headerpad 0x1a0 %t.o -o %t.tight
# DEFINE: %{bolt} = %macho_bolt '--skip-funcs=_held.*'
# RUN: rm -f %t.out
# RUN: not %{bolt} %t.tight -o %t.out > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=PLAN < %t.stdout
# RUN: FileCheck %s --check-prefix=BOUND < %t.stderr
# RUN: not ls %t.out
## Removing the section header does not make more space in this input.
# RUN: rm -f %t.bare
# RUN: not %{bolt} %t.tight -o %t.bare --macho-allow-sectionless 2> %t.bare.err
# RUN: FileCheck %s --check-prefix=BOUND < %t.bare.err
# RUN: not ls %t.bare
# PLAN: BOLT-INFO: the plan of the unwind table reuses the table entries of 42 moved functions
# BOUND: BOLT-ERROR: the new code is larger than the bound that the unwind table was planned with: no direct branch reaches the new code of {{[1-9][0-9]*}} functions from their entries, and the table has no room for the entries of their original code, which it was to reuse.
# BOUND-SAME: --macho-reuse-unwind-entries=0

## Keeping the input rows fits a smaller set, and the header has room for
## the islands of a part of it: seven of the emitted functions are not
## redirected, so their code of the input stays in use with the rows that
## describe it. A fresh link with more room accepts the same object and
## redirects every emitted function.
# RUN: %{bolt} %t.tight -o %t.kept --macho-reuse-unwind-entries=0 | FileCheck %s --check-prefix=KEEP
# RUN: llvm-readobj --file-headers %t.kept | FileCheck %s --check-prefix=IMAGE
## Every row of the input's table is in the table of the output: the seven
## functions that are not redirected still run the code that the rows
## describe.
# RUN: llvm-objdump --unwind-info %t.tight > %t.tight.rows
# RUN: llvm-objdump --unwind-info %t.kept > %t.kept.rows
# RUN: %python -c "import re, sys; rows = [set(re.findall(r'function offset=(\w+), encoding\[\d+\]=(\w+)', open(f).read())) for f in sys.argv[1:]]; sys.exit(not rows[0] or not rows[0] <= rows[1])" %t.tight.rows %t.kept.rows
## The rows that cover the copies of these seven functions have the
## encodings of their code in the input.
# RUN: %python %p/Inputs/check-missed-copies.py %t.tight %t.kept \
# RUN:   llvm-nm llvm-objdump
# RUN: %macho_lld_nopad -headerpad 0x1260 %t.o -o %t.roomy
# RUN: %{bolt} %t.roomy -o %t.roomy.out | FileCheck %s --check-prefix=ROOM
# RUN: llvm-readobj --file-headers %t.roomy.out | FileCheck %s --check-prefix=IMAGE
# KEEP: the unwind table has room for the new code of 19 out of 42 functions
# KEEP: entry redirects: 1 direct, 11 via branch islands, 7 not redirected
# ROOM: entry redirects: 1 direct, 41 via branch islands, 0 not redirected
# IMAGE: Format: Mach-O arm64

  .text
  .globl _stay
  .p2align 2
_stay:
  .cfi_startproc
  nop
  ret
  .cfi_endproc

  .macro leaf prefix
  .p2align 2
_\prefix\()leaf\@:
  .cfi_startproc
  add w0, w0, #1
  ret
  .cfi_endproc
  .endm
  .macro frame prefix
  .p2align 2
_\prefix\()frame\@:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  add w0, w0, #2
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc
  .endm
  .rept 481
  leaf held
  frame held
  .endr

## Put the compact table at the end of __TEXT so no segment tail is free.
  .section __TEXT,__padcode,regular,pure_instructions
  .space 0x839c4
  .section __TEXT,__after,regular,pure_instructions
  .globl _bulk
  .p2align 2
_bulk:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  .rept 20000
  bl _stay
  .endr
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc
  .globl _main
  .p2align 2
_main:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  bl _bulk
  mov w0, #0
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc
  .rept 20
  leaf live
  frame live
  .endr

  .section __DATA,__data
  .p2align 3
  .quad _stay + 4
  .zerofill __DATA,__bss,_gap,0x7fc4000,4
  .subsections_via_symbols
