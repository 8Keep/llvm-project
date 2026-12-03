## Check that the room that llvm-bolt says to link the input with is room
## for new code that is much larger than the code of the input. The new code
## of the first function of this program is three times the size of its
## code, and it starts so close to the end of the reach of a branch that the
## functions after it need a branch island because of its size. The copies of
## constants that follow the code make it that large, or calls that do not
## reach their target and take three instructions.

# REQUIRES: bolt-runtime-darwin-arm64
# DEFINE: %{variant} =
# DEFINE: %{bolt} = %macho_bolt
# DEFINE: %{value} = %python %S/Inputs/headerpad-value.py
# DEFINE: %{relinked} = \
# DEFINE:   %clang %macho_cflags %{variant} -c %s -o %t.o \
# DEFINE:   && %macho_lld_nopad %t.o -headerpad 0x20 -o %t.exe \
# DEFINE:   && not %{bolt} %t.exe -o %t.out > %t.log 2>&1 \
# DEFINE:   && %{value} %t.log > %t.pad \
# DEFINE:   && %macho_lld_nopad %t.o -headerpad %{readfile:%t.pad} -o %t.all \
# DEFINE:   && %{bolt} %t.all -o %t.all.out > %t.all.log 2>&1 \
# DEFINE:   && %{value} --none %t.all.log

## Copies of constants, in a run that instruments and in one that
## optimizes: one link with the room that the error names is enough.
# RUN: echo -n 0x20 > %t.pad
# REDEFINE: %{bolt} = %macho_bolt -instrument --instrumentation-file=%t.fdata
# RUN: %{relinked}
# RUN: FileCheck %s --check-prefix=LITERALS < %t.all.log
# REDEFINE: %{bolt} = %macho_bolt
# RUN: %{relinked}
# RUN: FileCheck %s --check-prefix=LITERALS < %t.all.log
# LITERALS: BOLT-INFO: 17 out of 17 functions (100.0% of the code) were optimized
# LITERALS: BOLT-INFO: entry redirects: 1 direct, 16 via branch islands, 0 not redirected

## Calls that do not reach their target.
# REDEFINE: %{variant} = -Wa,-defsym,FARCALLS=1
# REDEFINE: %{bolt} = %macho_bolt -instrument --instrumentation-file=%t.fdata
# RUN: %{relinked}
# RUN: FileCheck %s --check-prefix=FARCALLS < %t.all.log
# REDEFINE: %{bolt} = %macho_bolt
# RUN: %{relinked}
# RUN: FileCheck %s --check-prefix=FARCALLS < %t.all.log
# FARCALLS: BOLT-INFO: 42 out of 44 functions
# FARCALLS: BOLT-INFO: entry redirects: 1 direct, 41 via branch islands, 0 not redirected

## A run that continues without a section for the new code names the room in
## two messages: it is the same room, and it is enough.
# RUN: %macho_lld_nopad %t.o -headerpad 0x60 -o %t.bare
# RUN: %macho_bolt %t.bare -o %t.bare.out --lite=0 --macho-allow-sectionless \
# RUN:   > %t.bare.log 2>&1
# RUN: FileCheck %s --check-prefix=BARE < %t.bare.log
# RUN: %{value} %t.bare.log > %t.bare.pad
# RUN: %macho_lld_nopad %t.o -headerpad %{readfile:%t.bare.pad} -o %t.named
# RUN: %macho_bolt %t.named -o %t.named.out --lite=0 \
# RUN:   --macho-allow-sectionless > %t.named.log 2>&1
# RUN: FileCheck %s --check-prefix=FARCALLS < %t.named.log
# RUN: %{value} --none %t.named.log
# BARE: BOLT-INFO: the new code has no section or symbols. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions.
# BARE: BOLT-INFO: entry redirects: 1 direct, 0 via branch islands, 41 not redirected
# BARE: BOLT-INFO: link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions{{$}}

## The unwind table of a file without room for it reuses the entries of the
## code that a branch to the new code replaces. It is planned for a bound of
## the size of the new code that has no room for such calls: llvm-bolt finds
## out when the code is linked that a branch does not reach the new code of
## the functions after the first one, that their code of the input is
## still in use, and that the table has no room for its entries. It rejects
## the file, also when it instruments a part of the functions, and writes
## nothing. A run that continues without a section for the new code has that
## room: it leaves the entries as they are, which need islands.
# RUN: %macho_lld_nopad %t.o -headerpad 0x200 -o %t.raw
# RUN: %python %S/Inputs/tighten-unwind.py %t.raw %t.tight 64
# RUN: rm -f %t.out
# RUN: not %macho_bolt %t.tight -o %t.out > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=PLAN < %t.stdout
# RUN: FileCheck %s --check-prefix=BOUND < %t.stderr
# RUN: not %macho_bolt %t.tight -o %t.out -instrument \
# RUN:   --instrumentation-file=%t.fdata --macho-instrument-partial 2>&1 \
# RUN:   | FileCheck %s --check-prefix=BOUND
# RUN: not ls %t.out
# RUN: %macho_bolt %t.tight -o %t.tight.bare --macho-allow-sectionless \
# RUN:   > %t.tight.log 2>&1
# RUN: FileCheck %s --check-prefix=KEEPS < %t.tight.log
# PLAN:      BOLT-INFO: the plan of the unwind table reuses the table entries of 41 moved functions
# KEEPS:     BOLT-INFO: the plan of the unwind table reuses the table entries of 41 moved functions
# KEEPS:     BOLT-INFO: the new code has no section or symbols. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions.
# KEEPS:     BOLT-INFO: entry redirects: 1 direct, 0 via branch islands, 40 not redirected
# KEEPS:     BOLT-INFO: link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions{{$}}
# BOUND:     {{^}}BOLT-ERROR: the new code is larger than the bound that the unwind table was planned with: no direct branch reaches the new code of {{[1-9][0-9]*}} functions from their entries, and the table has no room for the entries of their original code, which it was to reuse. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions, or pass --macho-reuse-unwind-entries=0 for a table that keeps the entries of all original code and has room for the new code of fewer functions{{$}}
# BOUND-NOT: BOLT-

## One link with the room that the error names is enough, and the table
## that keeps all entries is in order as well: it has no room for new code.
# RUN: %{value} %t.stdout %t.stderr > %t.pad
# RUN: %macho_lld_nopad %t.o -headerpad %{readfile:%t.pad} -o %t.raw2
# RUN: %python %S/Inputs/tighten-unwind.py %t.raw2 %t.roomy 64
# RUN: %macho_bolt %t.roomy -o %t.roomy.out > %t.roomy.log 2>&1
# RUN: FileCheck %s --check-prefix=FARCALLS < %t.roomy.log
# RUN: %{value} --none %t.roomy.log
# RUN: %macho_bolt %t.tight -o %t.kept --macho-reuse-unwind-entries=0 2>&1 \
# RUN:   | FileCheck %s --check-prefix=KEPT
# KEPT: BOLT-INFO: the unwind table has room for the new code of 0 out of 42 functions that have unwind information.
# KEPT: BOLT-WARNING: no functions were emitted: the output runs the code of the input

  .altmacro
  .text

.ifdef FARCALLS
## A function that is skipped: the data has a pointer to its second
## instruction. It is before the other code, out of the reach of a
## call from the new code.
  .globl _stay
  .p2align 2
_stay:
  .cfi_startproc
  nop
  ret
  .cfi_endproc
  .section __TEXT,__padcode,regular,pure_instructions
  .space 0x80000
  .section __TEXT,__after,regular,pure_instructions
.endif

## A load of a constant into a vector register, which the linker turns into
## one instruction that names the constant: the new code loads a copy of the
## constant that follows it.
  .macro LOAD n
Lpage\n:
  adrp x8, _constant\n@PAGE
Lload\n:
  ldr q0, [x8, _constant\n@PAGEOFF]
  .loh AdrpLdr Lpage\n, Lload\n
  .endm
  .macro CONSTANT n
_constant\n:
  .quad \n, \n + 8192
  .endm

  .globl _bulk
  .p2align 2
_bulk:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
.ifdef FARCALLS
  .rept 20000
  bl _stay
  .endr
.else
  .set i, 0
  .rept 8192
  LOAD %i
  .set i, i + 1
  .endr
.endif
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

## Functions with different unwind information, which keeps the linker from
## describing consecutive functions with one entry of the table.
  .macro LEAF
  .p2align 2
_leaf\@:
  .cfi_startproc
  add w0, w0, #1
  ret
  .cfi_endproc
  .endm
  .macro FRAME
  .p2align 2
_frame\@:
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

.ifdef FARCALLS
  .rept 20
  LEAF
  FRAME
  .endr
  .section __DATA,__data
  .p2align 3
  .quad _stay + 4
## Data that puts the new code of the functions after _bulk in the reach of
## a branch from their entries if the new code of _bulk is not larger than
## twice its code, and out of it otherwise.
  .zerofill __DATA,__bss,_gap,0x7fc4000,4
.else
  .rept 15
  LEAF
  .endr
  .section __TEXT,__const
  .p2align 4
  .set i, 0
  .rept 8192
  CONSTANT %i
  .set i, i + 1
  .endr
  .zerofill __DATA,__bss,_gap,0x7fc4000,4
.endif

.subsections_via_symbols
