## Check that a message of llvm-bolt that names the room for all functions
## says that the room does not help the entries that have no landing in
## reach of their new code. With its functions aligned to 32 KiB, the new
## code of this program takes more than the 128 MiB that a branch reaches.
## The landings are after it: a landing does not reach the new code of
## the first functions.

# REQUIRES: bolt-runtime-darwin-arm64
# DEFINE: %{bolt} = %macho_bolt -o /dev/null -instrument \
# DEFINE:   --instrumentation-file=%t.fdata --align-functions=32768 \
# DEFINE:   --align-functions-max-bytes=32767 --use-compact-aligner=0

## Room for the branch islands of all entries but not all the room that the
## bounds of llvm-bolt require.
# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld_nopad %t.o -headerpad 0x11000 -o %t.exe
# RUN: not %{bolt} %t.exe > %t.stdout 2> %t.stderr
# RUN: cat %t.stdout %t.stderr | FileCheck %s --check-prefixes=ENTRIES,VALUE
# ENTRIES:      BOLT-INFO: entry redirects: 0 direct, {{[0-9]+}} via branch islands, [[#MISSED:]] not redirected
# ENTRIES-NEXT: BOLT-INFO:   [[#MISSED]] entries: no landing in reach of the new code
# VALUE: {{^}}BOLT-ERROR: Mach-O instrumentation: [[#MISSED]] out of 4161 functions with counters cannot have their original entry redirected to the new code: calls through these entries would run the original code, which has no counters. The lines of the instrumentation pass above count the functions and the counters that it prepared. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions; [[#MISSED]] entries still have no landing in reach of their new code or of the branch islands. Pass --macho-instrument-partial for a profile without the execution of that code{{$}}

## With that room the same entries are not redirected. The error names no
## room and no reason: the reach of the islands is not what they lack.
# RUN: %python %S/Inputs/headerpad-value.py %t.stdout %t.stderr > %t.pad
# RUN: %macho_lld_nopad %t.o -headerpad %{readfile:%t.pad} -o %t.relinked
# RUN: not %{bolt} %t.relinked > %t.stdout 2> %t.stderr
# RUN: cat %t.stdout %t.stderr | FileCheck %s --check-prefixes=ENTRIES,ALONE
# RUN: %python %S/Inputs/headerpad-value.py --none %t.stdout %t.stderr
# ALONE: {{^}}BOLT-ERROR: Mach-O instrumentation: [[#MISSED]] out of 4161 functions with counters cannot have their original entry redirected to the new code: calls through these entries would run the original code, which has no counters. The lines of the instrumentation pass above count the functions and the counters that it prepared. Pass --macho-instrument-partial for a profile without the execution of that code{{$}}

## With a function that writes the profile when it is called, the new
## segment starts with a landing for it, which is in reach of the new code
## of these entries and taken: they lack a landing. Room after the load
## commands does not give them one here, which the message says.
# DEFINE: %{dump} = %{bolt} --instrumentation-dump-function=_leaf3
# RUN: not %{dump} %t.exe > %t.stdout 2> %t.stderr
# RUN: cat %t.stdout %t.stderr | FileCheck %s --check-prefixes=TAKEN,TAKEN-VALUE
# RUN: %python %S/Inputs/headerpad-value.py %t.stdout %t.stderr > %t.dump.pad
# RUN: %macho_lld_nopad %t.o -headerpad %{readfile:%t.dump.pad} \
# RUN:   -o %t.dump.relinked
# RUN: not %{dump} %t.dump.relinked > %t.stdout 2> %t.stderr
# RUN: cat %t.stdout %t.stderr | FileCheck %s --check-prefixes=TAKEN,TAKEN-ALONE
# RUN: %python %S/Inputs/headerpad-value.py --none %t.stdout %t.stderr
# TAKEN:       BOLT-INFO: entry redirects: 0 direct, {{[0-9]+}} via branch islands, [[#TAKEN:]] not redirected
# TAKEN-NEXT:  BOLT-INFO:   [[#TAKEN]] entries: no room for a landing
# TAKEN-VALUE: {{^}}BOLT-ERROR: Mach-O instrumentation: [[#TAKEN]] out of {{[0-9]+}} functions with counters cannot have their original entry redirected to the new code: calls through these entries would run the original code, which has no counters. The lines of the instrumentation pass above count the functions and the counters that it prepared. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions; [[#TAKEN]] entries can still lack a landing. Pass --macho-instrument-partial for a profile without the execution of that code{{$}}
# TAKEN-ALONE: {{^}}BOLT-ERROR: Mach-O instrumentation: [[#TAKEN]] out of {{[0-9]+}} functions with counters cannot have their original entry redirected to the new code: calls through these entries would run the original code, which has no counters. The lines of the instrumentation pass above count the functions and the counters that it prepared. Pass --macho-instrument-partial for a profile without the execution of that code{{$}}

  .text
  .globl _main
  .p2align 2
_main:
  .cfi_startproc
  mov w0, #0
  ret
  .cfi_endproc

  .macro LEAF
  .p2align 2
_leaf\@:
  .cfi_startproc
  mov w0, #1
  ret
  .cfi_endproc
  .endm

  .rept 4160
  LEAF
  .endr

## Data that puts the new code out of the reach of a branch from the code.
  .zerofill __DATA,__bss,_gap,0xc800000,4

.subsections_via_symbols
