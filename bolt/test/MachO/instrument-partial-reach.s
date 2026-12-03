## Check that llvm-bolt rejects the instrumentation of a Mach-O file in which
## the original entry of a function with new code cannot be redirected to
## that code. The new code of this program is out of the reach of a branch
## from all of its code, and two of its functions are more than 128 MiB
## after the load commands, out of the reach of a branch to the islands
## there.

# REQUIRES: bolt-runtime-darwin-arm64
# RUN: %clang %macho_cflags -c %s -o %t.o
# DEFINE: %{link} = %macho_lld_nopad %t.o -sectalign __TEXT __far 0x8000000
# DEFINE: %{bolt} = %macho_bolt -instrument --instrumentation-file=%t.fdata

# RUN: %{link} -headerpad 0x200 -o %t.exe
# RUN: rm -f %t.out
# RUN: not %{bolt} %t.exe -o %t.out > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=ENTRIES < %t.stdout
# RUN: FileCheck %s --check-prefix=REJECTED < %t.stderr
# RUN: not ls %t.out
# ENTRIES:      BOLT-INFO: entry redirects: 0 direct, 2 via branch islands, 2 not redirected
# ENTRIES-NEXT: BOLT-INFO:   2 entries: no branch island in reach of the original code
# REJECTED:     {{^}}BOLT-ERROR: Mach-O instrumentation: 2 out of 4 functions cannot have their original entry redirected to the new code: calls through these entries would run the original code, which has no counters{{$}}
# REJECTED-NOT: BOLT-


  .text
  .globl _main
  .p2align 2
_main:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  bl _near
  adrp x8, _far0@PAGE
  add x8, x8, _far0@PAGEOFF
  blr x8
  adrp x8, _far1@PAGE
  add x8, x8, _far1@PAGEOFF
  blr x8
  mov w0, #0
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

  .p2align 2
_near:
  .cfi_startproc
  add w0, w0, #1
  ret
  .cfi_endproc

## The linker aligns this section to 128 MiB.
  .section __TEXT,__far,regular,pure_instructions
  .space 0x10000
  .globl _far0
  .p2align 2
_far0:
  .cfi_startproc
  add w0, w0, #2
  ret
  .cfi_endproc

  .globl _far1
  .p2align 2
_far1:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  add w0, w0, #3
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## Data that puts the new code out of the reach of a branch from all code.
  .zerofill __DATA,__bss,_gap,200*1024*1024,4

.subsections_via_symbols
