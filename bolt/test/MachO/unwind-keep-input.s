## Check that BOLT keeps the unmodified unwind table of the input for ordinary
## copies with a zero encoding when even the minimum estimate of a new table
## does not fit.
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

# LIMIT: the unwind table has room for the new code of 0 out of 1 functions that have unwind information.
# DIRECT: 1 functions were emitted, 1 of them are redirected from their original code

  .text
  .globl _plain
_plain:
  mov w0, #7
  ret
  .globl _main
_main:
  .cfi_startproc
  mov w0, #0
  ret
  .cfi_endproc
  .subsections_via_symbols
