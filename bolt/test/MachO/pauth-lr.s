## Check that a function of an arm64 Mach-O executable with an instruction
## that signs or checks the return address with the address of an
## instruction (FEAT_PAuth_LR, -mbranch-protection=pac-ret+pc) is
## skipped. The instruction that checks the return address has the address of
## the one that signed it: as a PC-relative distance in its word, which BOLT
## does not update when it lays the code out again, or in a register, which
## would get the address in the input. The forms:
##  - the instructions of the feature with a label, as a compiler emits them
##    for a processor that has them: paciasppc, and retaasppc or autiasppc;
##  - pacm before the older instructions, with the address in x16, as a
##    compiler emits them for a processor that may not have them;
##  - the instructions that take the address in a register;
##  - an instruction that signs, and one that checks, in a function of
##    their own.
## A function that signs its return address with the stack pointer alone
## moves, and so does one with the instructions of the feature that sign
## and check x17 with x16 and x15: they take both values from registers.
##
## This test checks the instruction encodings and BOLT's rewriting
## decisions. It does not execute the instructions.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: llvm-objdump -d --mattr=+pauth-lr %t.exe \
# RUN:   | FileCheck %s --check-prefix=INPUT
# RUN: llvm-bolt %t.exe -o %t.bolt -v=2 | FileCheck %s
# RUN: llvm-objdump -d --mattr=+pauth-lr -j __text %t.bolt \
# RUN:   | FileCheck %s --check-prefix=CODE

# INPUT:      <_label_return>:
# INPUT-NEXT:   dac1a3fe paciasppc
# INPUT:        5500005f retaasppc
# INPUT:      <_label_check>:
# INPUT-NEXT:   dac1a7fe pacibsppc
# INPUT:        f3a0005f autibsppc
# INPUT:      <_hint_form>:
# INPUT-NEXT:   d50324ff pacm
# INPUT-NEXT:   [[#%x,SIGN:]]: d503233f
# INPUT:        adr x16, 0x[[#SIGN]] <
# INPUT-NEXT:   d50324ff pacm
# INPUT-NEXT:   d50323bf
# INPUT:      <_register_return>:
# INPUT:        d65f0bf0 retaasppcr x16
# INPUT:      <_register_check>:
# INPUT-NEXT:   dac183fe pacnbiasppc
# INPUT:        dac1921e autiasppcr x16
# INPUT:      <_register_values>:
# INPUT:        dac18bfe pacia171615
# INPUT:        dac1bbfe autia171615

# CHECK-DAG: BOLT-INFO: _label_return is skipped: a pac-ret+pc instruction or a pacm hint
# CHECK-DAG: BOLT-INFO: _label_check is skipped: a pac-ret+pc instruction or a pacm hint
# CHECK-DAG: BOLT-INFO: _hint_form is skipped: a pac-ret+pc instruction or a pacm hint
# CHECK-DAG: BOLT-INFO: _register_return is skipped: a pac-ret+pc instruction or a pacm hint
# CHECK-DAG: BOLT-INFO: _register_check is skipped: a pac-ret+pc instruction or a pacm hint
# CHECK-DAG: BOLT-INFO: _signs_only is skipped: a pac-ret+pc instruction or a pacm hint
# CHECK-DAG: BOLT-INFO: _checks_only is skipped: a pac-ret+pc instruction or a pacm hint
# CHECK:     BOLT-INFO: 3 out of 10 functions
# CHECK:     BOLT-INFO:   7 functions ({{.*}}% of the code) are skipped: a pac-ret+pc instruction or a pacm hint

## The functions keep their code, and the three others have a branch to
## their new code.
# CODE:      <_label_return>:
# CODE-NEXT:   paciasppc
# CODE:      <_hint_form>:
# CODE-NEXT:   pacm
# CODE:      <_register_values>:
# CODE-NEXT:   b 0x
# CODE:      <_stack_pointer_only>:
# CODE-NEXT:   b 0x
# CODE:      <_main>:
# CODE-NEXT:   b 0x

  .arch_extension pauth-lr
  .text

  .globl _label_return
  .p2align 2
_label_return:
  .cfi_startproc
Lsign1:
  paciasppc
  add w0, w0, #1
  retaasppc Lsign1
  .cfi_endproc

  .globl _label_check
  .p2align 2
_label_check:
  .cfi_startproc
Lsign2:
  pacibsppc
  add w0, w0, #1
  autibsppc Lsign2
  ret
  .cfi_endproc

  .globl _hint_form
  .p2align 2
_hint_form:
  .cfi_startproc
  pacm
Lsign3:
  paciasp
  add w0, w0, #1
  adr x16, Lsign3
  pacm
  autiasp
  ret
  .cfi_endproc

  .globl _register_return
  .p2align 2
_register_return:
  .cfi_startproc
Lsign4:
  paciasppc
  add w0, w0, #1
  adr x16, Lsign4
  retaasppcr x16
  .cfi_endproc

  .globl _register_check
  .p2align 2
_register_check:
  .cfi_startproc
Lsign5:
  pacnbiasppc
  add w0, w0, #1
  adr x16, Lsign5
  autiasppcr x16
  ret
  .cfi_endproc

## The return address is checked in the function that this one ends in.
  .globl _signs_only
  .p2align 2
_signs_only:
  .cfi_startproc
  pacibsppc
  add w0, w0, #1
  b _checks_only
  .cfi_endproc

  .globl _checks_only
  .p2align 2
_checks_only:
  .cfi_startproc
  adr x16, _signs_only
  autibsppcr x16
  ret
  .cfi_endproc

## Both operations use the same address supplied in x15.
  .globl _register_values
  .p2align 2
_register_values:
  .cfi_startproc
  mov x17, x30
  mov x16, sp
Lsign6:
  adr x15, Lsign6
  pacia171615
  add w0, w0, #1
  mov x16, sp
  adr x15, Lsign6
  autia171615
  ret x17
  .cfi_endproc

  .globl _stack_pointer_only
  .p2align 2
_stack_pointer_only:
  .cfi_startproc
  paciasp
  add w0, w0, #1
  autiasp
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
  mov w0, #0
  bl _label_return
  bl _label_check
  bl _hint_form
  bl _register_return
  bl _register_check
  bl _signs_only
  bl _register_values
  bl _stack_pointer_only
  mov w0, #0
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc
