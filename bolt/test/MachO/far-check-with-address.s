## Check that BOLT finds the read of x16 by pacm before an instruction
## that checks the return address (FEAT_PAuth_LR, in the form for a
## processor that may not have the feature), in code of an arm64 Mach-O
## executable that it reads without disassembling it: the instruction
## checks the return address with the address that x16 has, and neither
## word names the register.
##
## The new code is out of the reach of a branch here, so a branch from new
## code to code that stays in place goes through a stub that changes x16.
## _signs signs its return address, puts the address of the instruction
## that signs into x16 and branches to _fwd, which branches to _checks.
## _checks is skipped, as a function with pacm. It checks with the x16
## that it is entered with, so _fwd is skipped and keeps its branch.
## _signs_and_checks sets the register for its check, as compiled code
## does: _to_signs_and_checks, which branches to it, moves.
##
## _signs17, _fwd17 and _checks17 do the same with the instructions that
## sign and check x17 with x16 and x15, whose words do not name x16.
## _checks17 is skipped for its unwind information, and _fwd17 for the
## x16 that _checks17 reads.
##
## This test checks the instruction encodings and BOLT's rewriting
## decisions. It does not execute the instructions.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: llvm-bolt %t.exe -o %t.bolt -v=2 > %t.log
# RUN: FileCheck %s --input-file=%t.log
# RUN: FileCheck %s --input-file=%t.log --check-prefix=NOREAD
# RUN: llvm-objdump -d --no-show-raw-insn -j __text %t.bolt \
# RUN:   | FileCheck %s --check-prefix=CODE

# CHECK-DAG: BOLT-INFO: _checks is skipped: a pac-ret+pc instruction or a pacm hint
# CHECK-DAG: BOLT-INFO: _signs_and_checks is skipped: a pac-ret+pc instruction or a pacm hint
# CHECK-DAG: BOLT-INFO: code at 0x{{.*}} (_checks) can read the value that x16 has there
# CHECK-DAG: BOLT-INFO: _fwd is skipped: branch to code that can read x16
# CHECK-DAG: BOLT-INFO: _checks17 is skipped: DWARF unwind information that has no compact encoding
# CHECK-DAG: BOLT-INFO: code at 0x{{.*}} (_checks17) can read the value that x16 has there
# CHECK-DAG: BOLT-INFO: _fwd17 is skipped: branch to code that can read x16
# CHECK:     BOLT-INFO: 1 out of 7 functions

## No line of the run says that _signs_and_checks can read the register.
# NOREAD-NOT: (_signs_and_checks) can read

## _fwd and _fwd17 branch to _checks and _checks17 themselves.
## _to_signs_and_checks has a branch to its new code.
# CODE:      <_fwd>:
# CODE-NEXT:   add w0, w0, #0x1
# CODE-NEXT:   b 0x{{[0-9a-f]+}} <_checks>
# CODE:      <_to_signs_and_checks>:
# CODE-NEXT:   b 0x
# CODE:      <_fwd17>:
# CODE-NEXT:   add w0, w0, #0x1
# CODE-NEXT:   b 0x{{[0-9a-f]+}} <_checks17>

  .arch_extension pauth-lr
  .text

  .globl _fwd
  .p2align 2
_fwd:
  .cfi_startproc
  add w0, w0, #1
  b _checks
  .cfi_endproc

  .globl _checks
  .p2align 2
_checks:
  .cfi_startproc
  pacm
  autiasp
  ret
  .cfi_endproc

  .globl _signs_and_checks
  .p2align 2
_signs_and_checks:
  .cfi_startproc
  pacm
Lsign_and_check:
  paciasp
  add w0, w0, #1
  adr x16, Lsign_and_check
  pacm
  autiasp
  ret
  .cfi_endproc

  .globl _to_signs_and_checks
  .p2align 2
_to_signs_and_checks:
  .cfi_startproc
  mov x16, #42
  b _signs_and_checks
  .cfi_endproc

  .globl _fwd17
  .p2align 2
_fwd17:
  .cfi_startproc
  add w0, w0, #1
  b _checks17
  .cfi_endproc

## Its frame has no compact encoding: it is skipped.
  .globl _checks17
  .p2align 2
_checks17:
  .cfi_startproc
  autia171615
  mov x30, x17
  sub sp, sp, #32
  .cfi_def_cfa_offset 32
  str x30, [sp, #8]
  .cfi_offset w30, -24
  ldr x30, [sp, #8]
  add sp, sp, #32
  .cfi_def_cfa_offset 0
  .cfi_restore w30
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
  bl _signs
## The code of a section that is not declared as code is assumed to read x16.
## Nothing reads the register after the return of _checks: it is set
## here.
  mov x16, #0
  bl _signs17
  bl _to_signs_and_checks
  mov w0, #0
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## Code in a section that is not declared as code: BOLT makes no function
## of it, and it stays where it is.
  .section __TEXT,__sother,regular
  .globl _signs
  .p2align 2
_signs:
  pacm
Lsign:
  paciasp
  adr x16, Lsign
  b _fwd

  .globl _signs17
  .p2align 2
_signs17:
  mov x17, x30
  mov x16, sp
Lsign17:
  adr x15, Lsign17
  pacia171615
  b _fwd17

## Keeps the new code out of the reach of a branch.
  .zerofill __DATA,__bss,_space,0x12c00000,14
