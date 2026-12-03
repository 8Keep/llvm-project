## Check that BOLT describes the new code of a function that has DWARF unwind
## information with a compact encoding only if the unwind table names the FDE
## that BOLT reads for the function. The encoding of the function in the
## table has the offset of an FDE in __eh_frame, where the unwinder starts to
## look for the FDE of the function. With another offset the unwinder can
## find another FDE than the one at the address of the function, so the
## function is skipped.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: llvm-objdump --macho --unwind-info %t.exe \
# RUN:   | FileCheck %s --check-prefix=INPUT --implicit-check-not=0x03000000
# RUN: llvm-bolt %t.exe -o %t.bolt -v=2 \
# RUN:   | FileCheck %s --implicit-check-not="is skipped"
# RUN: llvm-objdump --macho --unwind-info %t.bolt \
# RUN:   | FileCheck %s --check-prefix=UNWIND

## The linker writes the offset of the FDE of the function.
# INPUT: encoding[{{.*}}]=0x03{{.*}}

# CHECK: BOLT-INFO: 4 out of 4 functions

## The new code has a compact encoding: a frame with the saved registers x19
## and x20 and the personality routine.
# UNWIND: function offset=0x{{.*}}, encoding[{{.*}}]=0x14000001

## Without an offset the unwinder searches all of __eh_frame.
# RUN: %python %S/Inputs/set-dwarf-offset.py %t.exe %t.other.exe 0
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ codesign -f -s - %t.other.exe %}
# RUN: llvm-objdump --macho --unwind-info %t.other.exe \
# RUN:   | FileCheck %s --check-prefix=OTHER-INPUT
# RUN: llvm-bolt %t.other.exe -o %t.other.bolt -v=2 \
# RUN:   | FileCheck %s --check-prefix=OTHER
# RUN: llvm-objdump --macho --unwind-info %t.other.bolt \
# RUN:   | FileCheck %s --check-prefix=OTHER-UNWIND \
# RUN:     --implicit-check-not=0x14000001
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ \
# RUN:   %t.exe && %t.bolt && %t.other.exe && %t.other.bolt %}

# OTHER-INPUT: encoding[{{.*}}]=0x03000000

# OTHER: BOLT-INFO: _converted{{.*}} is skipped: DWARF unwind information that has no compact encoding
# OTHER: BOLT-INFO: 3 out of 4 functions

# OTHER-UNWIND: encoding[{{.*}}]=0x03000000

  .text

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

## A frame that has a compact encoding. The assembler uses DWARF unwind
## information for a function that has a personality routine other than those of
## C++ and Objective-C.
  .p2align 2
_converted:
  .cfi_startproc
  .cfi_personality 155, _personality
  stp x20, x19, [sp, #-32]!
  stp x29, x30, [sp, #16]
  add x29, sp, #16
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  .cfi_offset w19, -24
  .cfi_offset w20, -32
  bl _callee
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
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
  mov w0, #0
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

.subsections_via_symbols
