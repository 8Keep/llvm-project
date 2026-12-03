## Check what BOLT does with an unwind table that ends before code with
## DWARF unwind information. ld64.lld writes such a table when the object
## that follows a cold function in the layout has no code: the table ends
## at the start of that function. The unwinder then finds the function in
## __eh_frame. The table that BOLT writes extends to the new code and cannot
## say this, so the file is rejected: the output would end an exception that
## goes through the function.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %clang %macho_cflags -c %s -o %t.data.o -Wa,--defsym,DATA=1
# RUN: %macho_lld %t.o %t.data.o -o %t.exe
# RUN: llvm-objdump --macho --unwind-info %t.exe \
# RUN:   | FileCheck %s --check-prefix=INPUT
# RUN: rm -f %t.bolt
# RUN: not llvm-bolt %t.exe -o %t.bolt 2>&1 | FileCheck %s
# RUN: not ls %t.bolt

## The last entry of the index has the address of the function with the
## DWARF encoding.
# INPUT:      [1]: function offset=0x[[LAST:[0-9a-f]+]], 2nd level page offset=0x00000000
# INPUT:      [1]: function offset=0x[[LAST]], encoding[{{.*}}]=0x03{{.*}}

# CHECK: BOLT-ERROR: cannot read the unwind table: the table does not cover the code at 0x{{[0-9a-f]+}}, which has DWARF unwind information

## With the objects in the other order the table covers the function.
# RUN: %macho_lld %t.data.o %t.o -o %t.covered.exe
# RUN: llvm-bolt %t.covered.exe -o %t.covered.bolt -v=2 \
# RUN:   | FileCheck %s --check-prefix=COVERED
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ \
# RUN:   %t.covered.exe && %t.covered.bolt %}

# COVERED: BOLT-INFO: _last is skipped: DWARF unwind information that has no compact encoding
# COVERED: BOLT-INFO: 0 out of 2 functions

.ifdef DATA
  .text
  .data
  .globl _table
  .p2align 3
_table:
  .quad 1, 2, 3, 4
.else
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
  bl _last
  mov w0, #0
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## A frame that has no compact encoding: the link register is saved without
## the frame pointer.
  .globl _last
  .cold _last
  .p2align 2
_last:
  .cfi_startproc
  sub sp, sp, #32
  .cfi_def_cfa_offset 32
  str x30, [sp, #8]
  .cfi_offset w30, -24
  ldr x30, [sp, #8]
  add sp, sp, #32
  ret
  .cfi_endproc
.endif

.subsections_via_symbols
