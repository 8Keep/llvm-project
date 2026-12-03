## Check that the functions of a Mach-O executable that BOLT emits fit the room
## that the unwind table of the output has to describe them, and that the others
## are skipped for that reason. The table has to be in the __TEXT segment, which
## cannot grow.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: llvm-bolt %t.exe -o %t.bolt --macho-reuse-unwind-entries=0 \
# RUN:   | FileCheck %s
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

# CHECK: BOLT-INFO: the unwind table has room for the new code of [[#MOVED:]] out of 8001 functions that have unwind information. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions
# CHECK: BOLT-INFO: [[#MOVED]] out of 8001 functions
# CHECK: BOLT-INFO:   [[#8001-MOVED]] functions ({{.*}}% of the code) are skipped: no room in the unwind table

## Instrumentation creates descriptors before the final pass budgets unwind.
## A strict subset must link and be reachable even though other descriptors
## refer to functions that the final pass leaves at their input addresses.
## Such a run has to be requested.
# RUN: %if bolt-runtime-darwin-arm64 %{ %macho_bolt %t.exe -instrument --macho-instrument-partial --macho-reuse-unwind-entries=0 -o %t.instr | FileCheck %s --check-prefix=INSTR %}
# INSTR: Number of function descriptors: 8001
# INSTR: the unwind table has room for the new code of [[#FIT:]] out of 8001 functions that have unwind information.
# INSTR: [[#8001-FIT]] functions ({{.*}}) are skipped: no room in the unwind table
# INSTR: entry redirects: [[#FIT]] direct, 0 via branch islands, 0 not redirected
# RUN: %if bolt-runtime-darwin-arm64 %{ llvm-objdump --macho --private-headers %t.instr > %t.headers && llvm-objdump --macho --unwind-info %t.instr >> %t.headers && FileCheck %s --check-prefix=STARTUP < %t.headers %}
# STARTUP: entryoff [[#ENTRY:]]
# STARTUP: function offset=0x[[#%.8x,ENTRY]], encoding{{(\[[0-9]+\])?}}=0x02000000
# STARTUP-NEXT: {{.*}}function offset=0x[[#%.8x,ENTRY+4]], encoding{{(\[[0-9]+\])?}}=0x02006000
# STARTUP-NEXT: {{.*}}encoding{{(\[[0-9]+\])?}}=0x04000000

## The table has room for all functions if it leaves out the entries of the
## code of the input that no longer runs: every function is emitted
## and no code enters one of them at another address than its start.
# RUN: llvm-bolt %t.exe -o %t.reuse | FileCheck %s --check-prefix=REUSE
# RUN: llvm-objdump --macho --unwind-info %t.reuse \
# RUN:   | FileCheck %s --check-prefix=REUSE-TABLE
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.reuse %}
# REUSE-NOT: BOLT-INFO: the unwind table has room
# REUSE:     BOLT-INFO: the plan of the unwind table reuses the table entries of 8001 moved functions: BOLT expects their original code not to run
# REUSE:     BOLT-INFO: 8001 out of 8001 functions (100.0% of the code) were optimized
# REUSE:     BOLT-INFO: entry redirects: 8001 direct, 0 via branch islands, 0 not redirected
## One entry without unwind information is left for the code of the input,
## before the one that ends it.
# REUSE-TABLE:      Second level index[0]
# REUSE-TABLE:      [0]: function offset={{.*}}, encoding[{{.*}}]=0x00000000
# REUSE-TABLE-NEXT: [1]: function offset={{.*}}, encoding[{{.*}}]=0x00000000
# REUSE-TABLE-NEXT: [2]: function offset={{.*}}, encoding[{{.*}}]=0x0{{[24]}}

## --macho-allow-sectionless is for a file without room for the header of a
## section. In this link the table is in the header padding and would
## describe 20 more functions without the header. The file has
## room for the header: the new code keeps its section.
# RUN: %macho_lld_nopad -headerpad 0xc000 %t.o -o %t.room.exe
# RUN: llvm-bolt %t.room.exe -o %t.room.bolt --macho-reuse-unwind-entries=0 \
# RUN:   | FileCheck %s
# RUN: llvm-bolt %t.room.exe -o %t.room.allow --macho-reuse-unwind-entries=0 \
# RUN:   --macho-allow-sectionless | FileCheck %s
# RUN: cmp %t.room.bolt %t.room.allow

## The space that the linker reserves after the load commands is in the
## segment.
# RUN: %macho_lld_nopad -headerpad 0x20000 %t.o -o %t.pad.exe
# RUN: llvm-bolt %t.pad.exe -o %t.pad.bolt | FileCheck %s --check-prefix=PAD
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.pad.bolt %}
## The relocated table is the first section. Unused padding must remain before
## it so that an Apple load-command editor can add an rpath.
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ cp %t.pad.bolt %t.rpath && xcrun install_name_tool -add_rpath @loader_path/bolt-rpath %t.rpath && codesign -f -s - %t.rpath && %python %S/Inputs/instrument-verify.py %t.rpath && %t.rpath %}

# PAD-NOT: BOLT-INFO: the unwind table has room
# PAD:     BOLT-INFO: 8001 out of 8001 functions (100.0% of the code) were optimized

  .text

## Two functions with different unwind information, which keeps the linker
## from describing consecutive functions with one entry of the table.
  .macro FUNCTIONS
  .p2align 2
_leaf\@:
  .cfi_startproc
  add w0, w0, #1
  ret
  .cfi_endproc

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

  .rept 4000
  FUNCTIONS
  .endr

  .globl _main
  .p2align 2
_main:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  mov w0, #0
  bl _leaf0
  bl _frame0
  bl _leaf3999
  bl _frame3999
  subs w0, w0, #6
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

.subsections_via_symbols
