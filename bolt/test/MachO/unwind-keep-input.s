## Check that BOLT keeps the unmodified unwind table of the input for ordinary
## copies with a zero encoding when even the minimum estimate of a new table
## does not fit, but never for the LC_MAIN startup routine of an instrumented
## output.
# RUN: %clang %macho_cflags -c %s -o %t.o
# DEFINE: %{link} = %macho_lld_nopad %t.o
# DEFINE: %{tighten} = %python %S/Inputs/tighten-unwind.py
# DEFINE: %{bolt} = %macho_bolt --macho-no-unwind-functions=all
# DEFINE: %{dump} = llvm-objcopy --dump-section
# RUN: %{link} -headerpad 0x60 -o %t.raw && %{tighten} %t.raw %t.small
# RUN: %{bolt} --macho-allow-sectionless %t.small -o %t.opt | FileCheck %s --check-prefixes=LIMIT,DIRECT
# RUN: %{dump} __TEXT,__unwind_info=%t.old.table %t.small %t.scratch
# RUN: %{dump} __TEXT,__unwind_info=%t.new.table %t.opt %t.scratch
# RUN: cmp %t.old.table %t.new.table

## The estimate still discards _main. The linked startup rows fit exactly
## enough to instrument _plain with a named code section and the data headers.
## A run that leaves _main without counters has to be requested.
# RUN: %{link} -headerpad 0x200 -o %t.raw && %{tighten} %t.raw %t.room
# RUN: %if bolt-runtime-darwin-arm64 %{ %{bolt} %t.room -instrument --macho-instrument-partial -o %t.instr | FileCheck %s --check-prefixes=LIMIT,DIRECT %}
# RUN: %if bolt-runtime-darwin-arm64 %{ llvm-objdump --macho --private-headers %t.instr > %t.headers && llvm-objdump --macho --unwind-info %t.instr >> %t.headers && FileCheck %s --check-prefix=STARTUP < %t.headers %}

## With a smaller pad the startup descriptors do not fit. Neither overwriting
## a previous output nor silently omitting startup unwind is an option.
# RUN: %{link} -headerpad 0x188 -o %t.raw && %{tighten} %t.raw %t.tight
# RUN: cp %t.opt %t.saved
# RUN: %if bolt-runtime-darwin-arm64 %{ not %{bolt} %t.tight -instrument --macho-instrument-partial -o %t.saved 2>&1 | FileCheck %s --check-prefix=REJECT %}
# RUN: cmp %t.opt %t.saved

# LIMIT: the unwind table has room for the new code of 0 out of 1 functions that have unwind information.
# DIRECT: entry redirects: 1 direct, 0 via branch islands, 0 not redirected
# REJECT: requires section headers for __BOLT and __BOLT_DATA and room for the unwind table
## Match the actual LC_MAIN offset, not another frameless routine elsewhere.
# STARTUP: entryoff [[#ENTRY:]]
# STARTUP: function offset=0x[[#%.8x,ENTRY]], encoding{{(\[[0-9]+\])?}}=0x02000000{{$}}
# STARTUP-NEXT: {{.*}}function offset=0x[[#%.8x,ENTRY+4]], encoding{{(\[[0-9]+\])?}}=0x02006000{{$}}
# STARTUP-NEXT: {{.*}}encoding{{(\[[0-9]+\])?}}=0x04000000{{$}}

## In a far image a used bank likewise needs a new table. Leave 104 bytes
## after the compact original: too little for the zero-candidate estimate but
## enough for the exact table describing _plain and its two bank ranges.
# RUN: %clang %macho_cflags -Wa,-defsym,FAR=1 -c %s -o %t.far.o
# RUN: %macho_lld_nopad -headerpad 0x110 %t.far.o -o %t.raw && %{tighten} %t.raw %t.far 104
# RUN: %{bolt} %t.far -o %t.far.opt | FileCheck %s --check-prefix=BANK
# RUN: llvm-objdump --macho --unwind-info %t.far.opt | FileCheck %s --check-prefix=RANGES
# BANK: the unwind table has room for the new code of 0 out of 17 functions that have unwind information.
# BANK: entry redirects: 0 direct, 1 via branch islands, 0 not redirected
# RANGES: function offset=0x[[#%x,END:]], 2nd level page offset=0x00000000
# RANGES: function offset=0x[[#%x,ISLAND:]], encoding{{(\[[0-9]+\])?}}=0x02009000
# RANGES-NEXT: {{.*}}function offset=0x[[#%.8x,ISLAND+16]], encoding{{(\[[0-9]+\])?}}=0x00000000
# RANGES: function offset=0x[[#%.8x,END-8]], encoding{{(\[[0-9]+\])?}}=0x02009000

  .text
  .globl _plain
_plain:
  mov w0, #7
  ret
  .ifdef FAR
  .zerofill __DATA,__bss,_far_gap,200*1024*1024,4
  .text
  .macro pair
_leaf\@:
  .cfi_startproc
  mov w0, #1
  ret
  .cfi_endproc
_frame\@:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc
  .endm
  .rept 8
  pair
  .endr
  .endif
  .globl _main
_main:
  .cfi_startproc
  mov w0, #0
  ret
  .cfi_endproc
  .subsections_via_symbols
