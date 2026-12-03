## Check what BOLT does with an image that has DWARF unwind information and no
## unwind table. The test makes such an image from one that LLD links, by
## renaming its unwind table. The unwinder finds a function of such an image in
## __eh_frame. New code would have no unwind information, so a function with
## DWARF unwind information is skipped: an exception that goes through it would
## end the program.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.plain
# RUN: %python %S/Inputs/rename-section.py %t.plain %t.exe __TEXT \
# RUN:   __unwind_info __unwind_old
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ codesign -f -s - %t.exe %}
# RUN: llvm-objdump --macho --section-headers %t.exe \
# RUN:   | FileCheck %s --check-prefix=INPUT --implicit-check-not=__unwind_info
# RUN: llvm-bolt %t.exe -o %t.bolt -v=2 | FileCheck %s
# RUN: llvm-bolt %t.exe -o %t.all.bolt -v=2 --macho-no-unwind-functions=all \
# RUN:   | FileCheck %s
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

## The unwinder reads one section with the name __TEXT,__eh_frame. An image
## with two of them is rejected: BOLT would not know which code has DWARF
## unwind information.
# RUN: %python %S/Inputs/rename-section.py %t.plain %t.two.exe __TEXT \
# RUN:   __unwind_info __eh_frame
# RUN: rm -f %t.two.bolt
# RUN: not llvm-bolt %t.two.exe -o %t.two.bolt 2>&1 \
# RUN:   | FileCheck %s --check-prefix=TWO
# RUN: not ls %t.two.bolt

# INPUT: __eh_frame

## _main has no DWARF unwind information: without the table it has no unwind
## information at all, and it moves as the entry point of the program.
## The FDE of _last starts before _in_fde and has its code as well.
# CHECK: BOLT-INFO: _last is skipped: DWARF unwind information without an entry of the unwind table
# CHECK: BOLT-INFO: _in_fde is skipped: DWARF unwind information without an entry of the unwind table
# CHECK: BOLT-INFO: 1 out of 3 functions

# TWO: BOLT-ERROR: cannot read __eh_frame: more than one section has the name __TEXT,__eh_frame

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
  bl _in_fde
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## A frame that has no compact encoding: the link register is saved without
## the frame pointer. The assembler describes it with DWARF unwind
## information.
  .globl _last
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
## A second symbol in the range of the FDE of _last.
  .globl _in_fde
  .alt_entry _in_fde
_in_fde:
  mov w0, #0
  ret
  .cfi_endproc
