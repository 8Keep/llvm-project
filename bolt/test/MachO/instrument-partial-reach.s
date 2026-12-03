## Check what llvm-bolt says about entries that no room after the load commands
## redirects. The new code of this program is out of the reach of a branch from
## all of its code, and two of its functions are more than 128 MiB after the
## load commands, out of the reach of a branch to the branch islands there. The
## room that llvm-bolt names is room for an island for every entry, and the
## message says that these two can still be out of reach. The file that has the
## room is rejected for these entries, and the message names no room then.

# REQUIRES: bolt-runtime-darwin-arm64
# RUN: %clang %macho_cflags -c %s -o %t.o
# DEFINE: %{link} = %macho_lld_nopad %t.o -sectalign __TEXT __far 0x8000000
# DEFINE: %{bolt} = %macho_bolt -instrument --instrumentation-file=%t.fdata
# DEFINE: %{value} = %python %S/Inputs/headerpad-value.py

# RUN: %{link} -headerpad 0x200 -o %t.exe
# RUN: not %{bolt} %t.exe -o /dev/null > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=ENTRIES < %t.stdout
# RUN: FileCheck %s --check-prefix=ROOM < %t.stderr
# ENTRIES:      BOLT-INFO: entry redirects: 0 direct, 2 via branch islands, 2 not redirected
# ENTRIES-NEXT: BOLT-INFO:   2 entries: no branch island in reach of the original code
# ROOM:         {{^}}BOLT-ERROR: Mach-O instrumentation: 2 out of 4 functions with counters cannot have their original entry redirected to the new code: calls through these entries would run the original code, which has no counters. The lines of the instrumentation pass above count the functions and the counters that it prepared. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions; 2 entries can still be out of reach of the branch islands, more than 128 MiB after the load commands. Pass --macho-instrument-partial for a profile without the execution of that code{{$}}
# ROOM-NOT:     BOLT-

## The file with that room: the error and, with the option, the warning
## name the reason and no room.
# RUN: %{value} %t.stdout %t.stderr > %t.pad
# RUN: %{link} -headerpad %{readfile:%t.pad} -o %t.relinked
# RUN: not %{bolt} %t.relinked -o /dev/null > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=ENTRIES < %t.stdout
# RUN: FileCheck %s --check-prefix=REACH < %t.stderr
# RUN: %{value} --none %t.stdout %t.stderr
# REACH:        {{^}}BOLT-ERROR: Mach-O instrumentation: 2 out of 4 functions with counters cannot have their original entry redirected to the new code: calls through these entries would run the original code, which has no counters. The lines of the instrumentation pass above count the functions and the counters that it prepared. The load commands have room for the branch islands of all functions: the entries that are not redirected are out of reach of the branch islands. Pass --macho-instrument-partial for a profile without the execution of that code{{$}}
# REACH-NOT:    BOLT-
# RUN: %{bolt} %t.relinked -o /dev/null --macho-instrument-partial \
# RUN:   > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=PARTIAL < %t.stderr
# RUN: %{value} --none %t.stdout %t.stderr
# PARTIAL:      {{^}}BOLT-WARNING: incomplete Mach-O instrumentation profile: 4 out of 4 functions have counters. Calls through the original entries of 2 functions with counters run the original code, which has no counters: the entries cannot be redirected to the new code. An instrumented caller still counts such a call. Execution of code without counters is missing from the profile. The lines of the instrumentation pass above count the functions and the counters that it prepared. The load commands have room for the branch islands of all functions: the entries that are not redirected are out of reach of the branch islands{{$}}
# PARTIAL-NOT:  BOLT-

## A run that optimizes says the same on its other stream.
# RUN: %macho_bolt %t.relinked -o /dev/null > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefixes=ENTRIES,OPTIMIZED < %t.stdout
# RUN: %{value} --none %t.stdout %t.stderr
# OPTIMIZED: {{^}}BOLT-INFO: the load commands have room for the branch islands of all functions: the entries that are not redirected are out of reach of the branch islands{{$}}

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
