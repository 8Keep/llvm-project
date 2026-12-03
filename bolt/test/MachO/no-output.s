## Check what llvm-bolt does for a Mach-O file when the output is /dev/null:
## it runs every step before the write. It says how many functions the
## output would have and how many of them it would redirect, and an image
## that cannot be instrumented is still an error.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: %macho_bolt %t.exe -o /dev/null | FileCheck %s
# CHECK:      BOLT-INFO: entry redirects: 1 direct, 0 via branch islands, 0 not redirected
# CHECK-NEXT: BOLT-INFO: 1 functions were emitted, 1 of them are redirected from their original code
# CHECK-NEXT: BOLT-INFO: skipping writing final binary to disk

## The only function of this image has a branch that BOLT does not follow, so
## no entry can be redirected to instrumented code. That is found when the
## entries are redirected, which is after the link.
# RUN: %clang %macho_cflags -c %s -o %t.computed.o -Wa,--defsym,COMPUTED=1
# RUN: %macho_lld %t.computed.o -o %t.computed
# RUN: %if bolt-runtime-darwin-arm64 %{ not %macho_bolt %t.computed -instrument -o /dev/null 2>&1 | FileCheck %s --check-prefix=REJECT --implicit-check-not='skipping writing' %}
# REJECT: no eligible functions for Mach-O instrumentation

## The same image without room after its load commands. A run that
## optimizes says that the room for the new load commands is all that a
## link with it gets: its function is skipped.
# RUN: %macho_lld_nopad %t.computed.o -headerpad 0x20 -o %t.tight
# RUN: not %macho_bolt %t.tight -o /dev/null 2>&1 \
# RUN:   | FileCheck %s --check-prefix=NOTHING
# NOTHING: {{^}}BOLT-ERROR: 'Mach-O layout': no room for the load command of a new segment: {{[0-9]+}} bytes are free, 72 are required. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for the new load commands; even then no function of the input gets new code.{{$}}

  .text
  .globl _main
  .p2align 2
_main:
  .cfi_startproc
.ifdef COMPUTED
  adr x8, Lnext
  br x8
Lnext:
.endif
  mov w0, #0
  ret
  .cfi_endproc
