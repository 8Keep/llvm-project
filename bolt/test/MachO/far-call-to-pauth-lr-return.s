## Check that BOLT treats a function of an arm64 Mach-O executable as a function
## that returns if its only return is one that checks its address with the
## address of an instruction (retaasppc with a label, FEAT_PAuth_LR), in code
## that it reads without disassembling it.
##
## _checked returns in this way and has a trap after the return.
## _calls_checked calls it and reads x16 after the call: it reads the x16
## that it is entered with. It is skipped for its unwind information,
## and the new code is out of the reach of a branch, so a branch to it from
## new code goes through a stub that changes x16. _to_calls_checked sets
## x16 and branches to it: it is skipped.
##
## This test checks the instruction encodings and BOLT's rewriting
## decisions. It does not execute the instructions.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: llvm-objdump -d --mattr=+pauth-lr %t.exe \
# RUN:   | FileCheck %s --check-prefix=INPUT
# RUN: llvm-bolt %t.exe -o %t.bolt -v=2 | FileCheck %s

# INPUT:      <_checked>:
# INPUT:        retaasppc
# INPUT-NEXT:   brk

# CHECK-DAG: BOLT-INFO: _checked is skipped: a pac-ret+pc instruction or a pacm hint
# CHECK-DAG: BOLT-INFO: _calls_checked is skipped: DWARF unwind information that has no compact encoding
# CHECK-DAG: BOLT-INFO: code at 0x{{.*}} (_calls_checked) can read the value that x16 has there
# CHECK-DAG: BOLT-INFO: _to_calls_checked is skipped: branch to code that can read x16
# CHECK:     BOLT-INFO: 1 out of 4 functions

  .arch_extension pauth-lr
  .text

  .globl _checked
  .p2align 2
_checked:
  .cfi_startproc
Lsign:
  paciasppc
  cbz x0, Ltrap
  retaasppc Lsign
Ltrap:
  brk #1
  .cfi_endproc

  .globl _calls_checked
  .p2align 2
_calls_checked:
  .cfi_startproc
  sub sp, sp, #32
  .cfi_def_cfa_offset 32
  str x30, [sp, #8]
  .cfi_offset w30, -24
  mov x0, #1
  bl _checked
  mov x0, x16
  ldr x30, [sp, #8]
  add sp, sp, #32
  .cfi_def_cfa_offset 0
  .cfi_restore w30
  ret
  .cfi_endproc

  .globl _to_calls_checked
  .p2align 2
_to_calls_checked:
  .cfi_startproc
  mov x16, #42
  b _calls_checked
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
  bl _to_calls_checked
  mov w0, #0
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## Keeps the new code out of the reach of a branch.
  .zerofill __DATA,__bss,_space,0x12c00000,14
