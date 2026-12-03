## Check that llvm-bolt rejects the instrumentation of a Mach-O file in which a
## function that the instrumentation pass gave counters gets no new code
## because a later pass took it out of the output, and that
## --macho-instrument-partial instruments the file with a warning.
## Identical code folding is such a pass: the functions that it folds get
## no new code, and their entries are not redirected.

# REQUIRES: bolt-runtime-darwin-arm64
# DEFINE: %{bolt} = %macho_bolt -instrument --instrumentation-file=%t.fdata

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: rm -f %t.out
# RUN: not %{bolt} %t.exe -o %t.out -icf > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=FOLDED-INFO < %t.stdout
# RUN: FileCheck %s --check-prefix=FOLDED < %t.stderr
# RUN: not ls %t.out
# RUN: %{bolt} %t.exe -o %t.out -icf --macho-instrument-partial \
# RUN:   > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=FOLDED-PARTIAL < %t.stderr
# FOLDED-INFO:        BOLT-INSTRUMENTER: Number of function descriptors: 9
# FOLDED-INFO:        BOLT-INFO: ICF folded 7 out of 9 functions
# FOLDED:             {{^}}BOLT-ERROR: Mach-O instrumentation: 7 out of 9 functions with counters get no new code: a later pass removed their instrumented copies, see the lines about skipped functions. Execution of those functions would not be counted. The lines of the instrumentation pass above count the functions and the counters that it prepared. Pass --macho-instrument-partial for a profile of a part of the program{{$}}
# FOLDED-NOT:         BOLT-
# FOLDED-PARTIAL:     {{^}}BOLT-WARNING: incomplete Mach-O instrumentation profile: 2 out of 9 functions have counters. A later pass removed the instrumented copies of 7 functions, see the lines about skipped functions; room does not bring them back. Execution of code without counters is missing from the profile. The lines of the instrumentation pass above count the functions and the counters that it prepared{{$}}
# FOLDED-PARTIAL-NOT: BOLT-

## Without that pass every function has new code.
# RUN: %{bolt} %t.exe -o %t.out 2>&1 \
# RUN:   | FileCheck %s --check-prefix=ALL --implicit-check-not=incomplete
# ALL: BOLT-INFO: entry redirects: 9 direct, 0 via branch islands, 0 not redirected

## The same file without room after its load commands. Room does not bring
## the folded functions back: the error comes before the messages
## about room and names none.
# RUN: %macho_lld_nopad %t.o -headerpad 0x20 -o %t.tight
# RUN: not %{bolt} %t.tight -o %t.out -icf 2>&1 \
# RUN:   | FileCheck %s --check-prefix=FOLDED --implicit-check-not=headerpad
## With the option the message that names the room says that the folded
## functions get nothing of it.
# RUN: not %{bolt} %t.tight -o %t.out -icf --macho-instrument-partial 2>&1 \
# RUN:   | FileCheck %s --check-prefix=TIGHT
# TIGHT: {{^}}BOLT-ERROR: 'Mach-O layout': not enough room for the __BOLT and __BOLT_DATA segment commands: {{[0-9]+}} bytes are free, 384 are required. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions; even then the functions whose instrumented copies a later pass removed get no new code.{{$}}

## An image that lacks room for the branch islands of all entries as well: the
## warning names the room, and says in the same sentence that the folded
## functions get nothing of it.
# RUN: %clang %macho_cflags -Wa,-defsym,FAR=1 -c %s -o %t.far.o
# RUN: %macho_lld_nopad %t.far.o -headerpad 0x230 -o %t.far
# RUN: %{bolt} %t.far -o %t.out -icf --macho-instrument-partial \
# RUN:   > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=FAR < %t.stderr
# FAR: {{^}}BOLT-WARNING: incomplete Mach-O instrumentation profile: 26 out of 33 functions have counters. A later pass removed the instrumented copies of 7 functions, see the lines about skipped functions; room does not bring them back. Calls through the original entries of 20 functions with counters run the original code, which has no counters: the entries cannot be redirected to the new code. An instrumented caller still counts such a call. Execution of code without counters is missing from the profile. The lines of the instrumentation pass above count the functions and the counters that it prepared. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions; even then the functions whose instrumented copies a later pass removed get no new code{{$}}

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
