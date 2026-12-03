## Check which DWARF CFI of an arm64 Mach-O executable BOLT describes with a
## compact encoding. The unwinder looks up CFI in a section of the input, which
## has no room for the CFI of new code, so the new code of a function with CFI
## needs a compact encoding that says the same. A compact encoding of a frame
## says that the return address is in the saved link register, that the frame
## is not the frame of a signal handler and that the frame is the same at every
## call. A function whose CFI says something else is skipped.

# RUN: %clang %macho_cflags -march=armv8.3-a -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: llvm-objdump --macho --unwind-info %t.exe \
# RUN:   | FileCheck %s --check-prefix=INPUT
# RUN: llvm-bolt %t.exe -o %t.bolt -v=2 | FileCheck %s
# RUN: llvm-objdump -d --no-show-raw-insn %t.bolt \
# RUN:   | FileCheck %s --check-prefix=CODE
# RUN: llvm-objdump --macho --unwind-info %t.bolt \
# RUN:   | FileCheck %s --check-prefix=UNWIND
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

## The assembler uses CFI for every function that has a personality routine
## other than those of C++ and Objective-C.
# INPUT: encoding[{{.*}}]=0x03{{.*}}

# CHECK-DAG: BOLT-INFO: _return_column{{.*}} is skipped: DWARF unwind information that has no compact encoding
# CHECK-DAG: BOLT-INFO: _signal_frame{{.*}} is skipped: DWARF unwind information that has no compact encoding
# CHECK-DAG: BOLT-INFO: _args_size{{.*}} is skipped: DWARF unwind information that has no compact encoding
# CHECK-DAG: BOLT-INFO: _set_loc{{.*}} is skipped: DWARF unwind information that has no compact encoding
# CHECK-DAG: BOLT-INFO: _cfa_expression{{.*}} is skipped: DWARF unwind information that has no compact encoding
# CHECK-DAG: BOLT-INFO: _short_fde{{.*}} is skipped: DWARF unwind information that has no compact encoding
# CHECK-DAG: BOLT-INFO: _indirect_table{{.*}} is skipped: DWARF unwind information that has no compact encoding
# CHECK-DAG: BOLT-INFO: _authenticated_call{{.*}} is skipped: DWARF unwind information that has no compact encoding
# CHECK:     BOLT-INFO: 4 out of 12 functions ({{.*}}% of the code) were optimized
# CHECK:     BOLT-INFO:   8 functions ({{.*}}% of the code) are skipped: DWARF unwind information that has no compact encoding

## The code that stays in place is not changed.
# CODE:      <_converted>:
# CODE-NEXT:   b 0x{{.*}} <_converted>
# CODE:      <_return_column>:
# CODE-NEXT:   stp x20, x19, [sp, #-0x20]!
# CODE:      <_signal_frame>:
# CODE-NEXT:   stp x20, x19, [sp, #-0x20]!
# CODE:      <_args_size>:
# CODE-NEXT:   stp x20, x19, [sp, #-0x20]!
# CODE:      <_set_loc>:
# CODE-NEXT:   stp x20, x19, [sp, #-0x20]!
# CODE:      <_cfa_expression>:
# CODE-NEXT:   stp x20, x19, [sp, #-0x20]!
# CODE:      <_short_fde>:
# CODE-NEXT:   stp x20, x19, [sp, #-0x20]!
# CODE:      <_indirect_table>:
# CODE-NEXT:   stp x20, x19, [sp, #-0x20]!
# CODE:      <_authenticated_call>:
# CODE-NEXT:   stp x29, x30, [sp, #-0x10]!
# CODE:      Disassembly of section __BOLT,__text:
# CODE:      <_converted>:

## The new code of _converted is described with a compact encoding: a frame
## with the saved registers x19 and x20 and the personality routine of the
## CFI. The other entries for new code are those of functions that have a
## compact encoding in the input.
# UNWIND:      Personality functions: (count = 1)
# UNWIND:      function offset=0x{{.*}}, encoding[{{.*}}]=0x14000001
# UNWIND-NOT:  encoding[{{.*}}]=0x1{{.*}}

  .text

## The frame that a compact encoding describes.
.macro PROLOGUE
  stp x20, x19, [sp, #-32]!
  stp x29, x30, [sp, #16]
  add x29, sp, #16
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  .cfi_offset w19, -24
  .cfi_offset w20, -32
.endm

.macro EPILOGUE
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
.endm

  .p2align 2
_personality:
  .cfi_startproc
  mov w0, #8
  ret
  .cfi_endproc

  .p2align 2
_callee:
  .cfi_startproc
  ret
  .cfi_endproc

  .p2align 2
_converted:
  .cfi_startproc
  .cfi_personality 155, _personality
  PROLOGUE
  bl _callee
  EPILOGUE
  .cfi_endproc

## The return address of the caller is in the column of another register.
  .p2align 2
_return_column:
  .cfi_startproc
  .cfi_personality 155, _personality
  .cfi_return_column 19
  PROLOGUE
  bl _callee
  EPILOGUE
  .cfi_endproc

## The unwinder reports to its user which frames are frames of signal handlers.
  .p2align 2
_signal_frame:
  .cfi_startproc
  .cfi_personality 155, _personality
  .cfi_signal_frame
  PROLOGUE
  bl _callee
  EPILOGUE
  .cfi_endproc

## DW_CFA_GNU_args_size: the unwinder adds the size of the arguments on the
## stack to the stack pointer of a landing pad.
  .p2align 2
_args_size:
  .cfi_startproc
  .cfi_personality 155, _personality
  PROLOGUE
  sub sp, sp, #32
  .cfi_escape 0x2e, 32
  bl _callee
  add sp, sp, #32
  .cfi_escape 0x2e, 0
  EPILOGUE
  .cfi_endproc

## DW_CFA_set_loc: the unwinder reads its operand in the encoding that the
## CIE has for addresses, which is relative to the operand. The reader of
## DWARF CFI that BOLT uses interprets the bytes as the address, so that the two
## can apply what follows to different code.
  .p2align 2
_set_loc:
  .cfi_startproc
  .cfi_personality 155, _personality
  PROLOGUE
  bl _callee
  .cfi_escape 0x01, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f
  EPILOGUE
  .cfi_endproc

## DW_CFA_def_cfa_expression with DW_OP_breg29 16: BOLT does not evaluate
## expressions.
  .p2align 2
_cfa_expression:
  .cfi_startproc
  .cfi_personality 155, _personality
  PROLOGUE
  .cfi_escape 0x0f, 0x02, 0x8d, 0x10
  bl _callee
  EPILOGUE
  .cfi_endproc

## The CFI ends before the function does. An entry of the unwind table
## describes all of the code up to the next entry.
  .p2align 2
_short_fde:
  .cfi_startproc
  .cfi_personality 155, _personality
  PROLOGUE
  bl _callee
  .cfi_endproc
  EPILOGUE

## The CFI has the address of a pointer to the exception table. The unwind
## table has the address of the exception table.
  .p2align 2
_indirect_table:
  .cfi_startproc
  .cfi_personality 155, _personality
  .cfi_lsda 144, _table_pointer
  PROLOGUE
  bl _callee
  EPILOGUE
  .cfi_endproc

## The frame at the call that authenticates the address of its callee differs
## from the frame at the first call.
  .p2align 2
_authenticated_call:
  .cfi_startproc
  .cfi_personality 155, _personality
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  bl _callee
  stp x20, x19, [sp, #-16]!
  .cfi_offset w19, -24
  .cfi_offset w20, -32
  adrp x8, _callee@PAGE
  add x8, x8, _callee@PAGEOFF
  paciza x8
  blraaz x8
  ldp x20, x19, [sp], #16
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
  bl _converted
  bl _return_column
  bl _signal_frame
  bl _args_size
  bl _set_loc
  bl _cfa_expression
  bl _short_fde
  bl _indirect_table
  bl _authenticated_call
  mov w0, #0
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## An exception table without call sites.
  .section __TEXT,__gcc_except_tab
  .p2align 2
Ltable:
  .byte 0xff, 0xff, 1, 0

  .section __DATA,__const
  .p2align 3
_table_pointer:
  .quad Ltable

.subsections_via_symbols
