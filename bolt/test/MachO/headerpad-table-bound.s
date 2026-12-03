## Check that the room that llvm-bolt says to link the input with is room
## for the unwind table of the output. The functions of this program have
## 255 different stack sizes, and as many encodings in the table: a page of
## the table that has one entry more can be a page of another kind, which
## takes twice the room for every entry. The room is for a table whose
## entries all take that much.

# REQUIRES: bolt-runtime-darwin-arm64
# DEFINE: %{variant} =
# DEFINE: %{bolt} = %macho_bolt -instrument --instrumentation-file=%t.fdata
# DEFINE: %{value} = %python %S/Inputs/headerpad-value.py
# DEFINE: %{relinked} = \
# DEFINE:   %clang %macho_cflags %{variant} -c %s -o %t.o \
# DEFINE:   && %macho_lld_nopad %t.o -headerpad 0x200 -o %t.exe \
# DEFINE:   && not %{bolt} %t.exe -o %t.out > %t.log 2>&1 \
# DEFINE:   && %{value} %t.log > %t.pad \
# DEFINE:   && %macho_lld_nopad %t.o -headerpad %{readfile:%t.pad} -o %t.all \
# DEFINE:   && %{bolt} %t.all -o %t.all.out > %t.all.log 2>&1 \
# DEFINE:   && %{value} --none %t.all.log

## A table that keeps the entries of the input, for new code in the reach
## of a branch from the code.
# RUN: echo -n 0x200 > %t.pad
# REDEFINE: %{bolt} = %macho_bolt -instrument --instrumentation-file=%t.fdata --macho-reuse-unwind-entries=0
# RUN: %{relinked}
# RUN: FileCheck %s --check-prefix=NEAR < %t.all.log
# NEAR: BOLT-INFO: 3151 out of 3151 functions (100.0% of the code) were optimized
# NEAR: BOLT-INFO: entry redirects: 3151 direct, 0 via branch islands, 0 not redirected

## New code out of that reach: the table describes the branch islands as well.
# REDEFINE: %{variant} = -Wa,-defsym,FAR=1
# REDEFINE: %{bolt} = %macho_bolt -instrument --instrumentation-file=%t.fdata
# RUN: %{relinked}
# RUN: FileCheck %s --check-prefix=FAR < %t.all.log
# FAR: BOLT-INFO: 3151 out of 3151 functions (100.0% of the code) were optimized
# FAR: BOLT-INFO: entry redirects: 0 direct, 3151 via branch islands, 0 not redirected

  .altmacro
  .text

  .macro FUNCTION n, stack
  .p2align 2
_f\n:
  .cfi_startproc
  sub sp, sp, #\stack
  .cfi_def_cfa_offset \stack
  cbz w0, 1f
  add w0, w0, #1
1:
  add sp, sp, #\stack
  ret
  .cfi_endproc
  .endm

  .set i, 0
  .rept 3150
  FUNCTION %i, %(16 * (1 + i % 255))
  .set i, i + 1
  .endr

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
  bl _f0
  bl _f3149
  mov w0, #0
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

.ifdef FAR
  .zerofill __DATA,__bss,_gap,200*1024*1024,4
.endif

.subsections_via_symbols
