## Check that llvm-bolt rejects the instrumentation of a Mach-O file in which
## a function that was to get counters gets no new code because a later pass
## took it out of the output. Identical code folding is such a pass: the
## functions that it folds get no new code.

# REQUIRES: bolt-runtime-darwin-arm64
# DEFINE: %{bolt} = %macho_bolt -instrument --instrumentation-file=%t.fdata

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: rm -f %t.out
# RUN: not %{bolt} %t.exe -o %t.out -icf > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=FOLDED-INFO < %t.stdout
# RUN: FileCheck %s --check-prefix=FOLDED < %t.stderr
# RUN: not ls %t.out
# FOLDED-INFO: BOLT-INFO: ICF folded 7 out of 9 functions
# FOLDED:      {{^}}BOLT-ERROR: Mach-O instrumentation: 7 out of 9 functions get no new code
# FOLDED-NOT:  BOLT-

## Without that pass every function has new code.
# RUN: %{bolt} %t.exe -o %t.out 2>&1 | FileCheck %s --check-prefix=ALL
# ALL: BOLT-INFO: entry redirects: 9 direct, 0 via branch islands, 0 not redirected

  .text
  .globl _main
  .p2align 2
_main:
  .cfi_startproc
  mov w0, #0
  ret
  .cfi_endproc

  .macro SAME
  .p2align 2
_same\@:
  .cfi_startproc
  add w0, w0, #1
  add w0, w0, #2
  ret
  .cfi_endproc
  .endm

  .rept 8
  SAME
  .endr

.ifdef FAR
## Functions that differ, and data that puts the new code out of the reach
## of a branch from the code.
  .altmacro
  .macro OTHER n
  .p2align 2
_other\n:
  .cfi_startproc
  add w0, w0, #\n
  ret
  .cfi_endproc
  .endm
  .set i, 10
  .rept 24
  OTHER %i
  .set i, i + 1
  .endr
  .zerofill __DATA,__bss,_gap,200*1024*1024,4
.endif

.subsections_via_symbols
