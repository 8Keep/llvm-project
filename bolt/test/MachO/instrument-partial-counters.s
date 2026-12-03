## Check that llvm-bolt counts the functions that have counters when it
## decides if the profile of an instrumented Mach-O file would be complete.
## The instrumentation pass gives no counters to a function that loads and
## stores with exclusive access. Such a function gets new code like every
## other one, but the profile lacks nothing if its entry is not redirected
## to that code: llvm-bolt instruments this file, whose load commands have
## room for the branch islands of six entries, without a warning, and names no
## room.

# REQUIRES: bolt-runtime-darwin-arm64
# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld_nopad %t.o -headerpad 0x230 -o %t.exe
# RUN: %macho_bolt %t.exe -o %t.out -instrument \
# RUN:   --instrumentation-file=%t.fdata > %t.log 2>&1
# RUN: FileCheck %s --implicit-check-not=incomplete \
# RUN:   --implicit-check-not=BOLT-ERROR < %t.log
# RUN: %python %S/Inputs/headerpad-value.py --none %t.log
# CHECK:      BOLT-INSTRUMENTER: Number of function descriptors: 1
# CHECK:      BOLT-INFO: 25 out of 25 functions (100.0% of the code) were optimized
# CHECK:      BOLT-INFO: entry redirects: 0 direct, 6 via branch islands, 19 not redirected
# CHECK-NEXT: BOLT-INFO:   19 entries: no room for a branch island

## The entry of _main, the function with counters, is redirected.
# RUN: llvm-objdump -d --no-show-raw-insn --disassemble-symbols=_main %t.out \
# RUN:   | FileCheck %s --check-prefix=MAIN
# MAIN:      <_main>:
# MAIN-NEXT: b 0x{{[0-9a-f]+}}

## A function without a branch and without a call gets a counter, and none with
## --conservative-instrumentation, although the pass still prepares a
## description for it. In a file with 24 such functions and _main, which has a
## branch, only _main has counters with that option, and its entry is
## redirected: the file is instrumented. Without the option the entries of 19
## functions with counters are not redirected.
# RUN: %clang %macho_cflags -Wa,-defsym,PLAIN=1 -c %s -o %t.plain.o
# RUN: %macho_lld_nopad %t.plain.o -headerpad 0x230 -o %t.plain
# RUN: %macho_bolt %t.plain -o %t.plain.out -instrument \
# RUN:   --instrumentation-file=%t.fdata --conservative-instrumentation \
# RUN:   > %t.plain.log 2>&1
# RUN: FileCheck %s --check-prefix=PLAIN --implicit-check-not=incomplete \
# RUN:   --implicit-check-not=BOLT-ERROR < %t.plain.log
# RUN: %python %S/Inputs/headerpad-value.py --none %t.plain.log
# RUN: llvm-objdump -d --no-show-raw-insn --disassemble-symbols=_main \
# RUN:   %t.plain.out | FileCheck %s --check-prefix=MAIN
# RUN: not %macho_bolt %t.plain -o %t.plain.out -instrument \
# RUN:   --instrumentation-file=%t.fdata 2>&1 \
# RUN:   | FileCheck %s --check-prefix=COUNTERS
## A function with a call through a register counts too: the targets of
## the call are recorded. Its entry is one that is not redirected.
# RUN: %clang %macho_cflags -Wa,-defsym,PLAIN=1 -Wa,-defsym,INDIRECT=1 -c %s \
# RUN:   -o %t.indirect.o
# RUN: %macho_lld_nopad %t.indirect.o -headerpad 0x230 -o %t.indirect
# RUN: not %macho_bolt %t.indirect -o %t.indirect.out -instrument \
# RUN:   --instrumentation-file=%t.fdata --conservative-instrumentation 2>&1 \
# RUN:   | FileCheck %s --check-prefix=INDIRECT
# INDIRECT:   {{^}}BOLT-ERROR: Mach-O instrumentation: 1 out of 2 functions with counters cannot have their original entry redirected to the new code

## So does a function with a branch, and one with a call, which has a
## counter with --conservative-instrumentation.
# RUN: %clang %macho_cflags -Wa,-defsym,PLAIN=1 -Wa,-defsym,BRANCH=1 -c %s \
# RUN:   -o %t.branch.o
# RUN: %macho_lld_nopad %t.branch.o -headerpad 0x230 -o %t.branch
# RUN: not %macho_bolt %t.branch -o %t.branch.out -instrument \
# RUN:   --instrumentation-file=%t.fdata --conservative-instrumentation 2>&1 \
# RUN:   | FileCheck %s --check-prefix=INDIRECT
# RUN: %clang %macho_cflags -Wa,-defsym,PLAIN=1 -Wa,-defsym,CALL=1 -c %s \
# RUN:   -o %t.call.o
# RUN: %macho_lld_nopad %t.call.o -headerpad 0x230 -o %t.call
# RUN: not %macho_bolt %t.call -o %t.call.out -instrument \
# RUN:   --instrumentation-file=%t.fdata --conservative-instrumentation 2>&1 \
# RUN:   | FileCheck %s --check-prefix=INDIRECT

## A call through xzr gets no code that records its target: the function
## with it counts nothing, and the file is instrumented like the one
## without it.
# RUN: %clang %macho_cflags -Wa,-defsym,PLAIN=1 -Wa,-defsym,XZR=1 -c %s \
# RUN:   -o %t.xzr.o
# RUN: %macho_lld_nopad %t.xzr.o -headerpad 0x230 -o %t.xzr
# RUN: %macho_bolt %t.xzr -o %t.xzr.out -instrument \
# RUN:   --instrumentation-file=%t.fdata --conservative-instrumentation \
# RUN:   > %t.xzr.log 2>&1
# RUN: FileCheck %s --check-prefix=XZR --implicit-check-not=incomplete \
# RUN:   --implicit-check-not=BOLT-ERROR < %t.xzr.log
# XZR:        BOLT-INFO: entry redirects: 0 direct, 6 via branch islands, 20 not redirected
# PLAIN:      BOLT-INSTRUMENTER: Number of function descriptors: 25
# PLAIN:      BOLT-INFO: entry redirects: 0 direct, 6 via branch islands, 19 not redirected
# COUNTERS:   BOLT-INSTRUMENTER: Number of function descriptors: 25
# COUNTERS:   {{^}}BOLT-ERROR: Mach-O instrumentation: 19 out of 25 functions with counters cannot have their original entry redirected to the new code

  .text
  .globl _main
  .p2align 2
_main:
  .cfi_startproc
.ifdef PLAIN
  cbz w0, Ldone
  nop
Ldone:
.endif
  mov w0, #0
  ret
  .cfi_endproc

  .macro EXCLUSIVE
  .p2align 2
_exclusive\@:
  .cfi_startproc
.ifdef PLAIN
  mov w0, #1
.else
  ldxr w8, [x0]
  stxr w9, w8, [x0]
.endif
  ret
  .cfi_endproc
  .endm

  .rept 24
  EXCLUSIVE
  .endr

.ifdef INDIRECT
  .p2align 2
_indirect:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  blr x0
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc
.endif

.ifdef XZR
  .p2align 2
_xzr:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  blr xzr
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc
.endif

.ifdef BRANCH
  .p2align 2
_branch:
  .cfi_startproc
  cbz w0, Lzero
  nop
Lzero:
  ret
  .cfi_endproc
.endif

.ifdef CALL
  .p2align 2
_call:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  bl _main
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc
.endif

## Data that puts the new code out of the reach of a branch from the code.
  .zerofill __DATA,__bss,_gap,200*1024*1024,4

.subsections_via_symbols
