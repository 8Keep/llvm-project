## Check what BOLT assumes about a return that checks its address with the
## address of an instruction (retaasppc with a label, FEAT_PAuth_LR), in code of
## an arm64 Mach-O executable that it reads without disassembling it. At the
## return the code continues to code that BOLT does not know, as at a branch
## through a register, and the instructions after it are not what the code does
## next.
##
## The new code is out of the reach of a branch here. A branch from new code to
## code that stays in place goes through a stub that changes x16, so a function
## with such a branch is skipped if the code that it branches to can read the
## x16 that it is entered with. The two functions that --skip-funcs skips return
## at once; after the return, one has a read of x16 and the other one a write.
## By default BOLT assumes that the code that a return of this kind goes to
## follows the rules for calls, so neither function reads x16. With
## --macho-indirect-targets-read-x16=branches that code can read x16, so both
## do.
##
## This test checks the instruction encodings and BOLT's rewriting
## decisions. It does not execute the instructions.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: llvm-objdump -d --mattr=+pauth-lr %t.exe | FileCheck %s --check-prefix=INPUT
# DEFINE: %{bolt} = not llvm-bolt %t.exe -v=2 \
# DEFINE:   --skip-funcs=_reads_after,_writes_after
# RUN: %{bolt} -o %t.bolt 2> %t.err | FileCheck %s --check-prefix=NONE
# RUN: FileCheck %s --check-prefix=ENTRY < %t.err
# RUN: %{bolt} -o %t.branches.bolt \
# RUN:   --macho-indirect-targets-read-x16=branches \
# RUN:   | FileCheck %s --check-prefix=BRANCHES

# INPUT:      <_reads_after>:
# INPUT-NEXT:   5500001f retaasppc
# INPUT:      <_writes_after>:
# INPUT-NEXT:   5520001f retabsppc

# NONE-NOT: can read
# NONE:     BOLT-INFO: 3 out of 5 functions
# NONE-NOT: can read

# BRANCHES-DAG: BOLT-INFO: code at 0x{{.*}} (_reads_after) can read the value that x16 has there
# BRANCHES-DAG: BOLT-INFO: code at 0x{{.*}} (_writes_after) can read the value that x16 has there
# BRANCHES-DAG: BOLT-INFO: _to_reads_after is skipped: branch to code that can read x16
# BRANCHES-DAG: BOLT-INFO: _to_writes_after is skipped: branch to code that can read x16
# BRANCHES:     BOLT-INFO: 1 out of 5 functions

## A direct branch does not reach the new code from the entries of this
## image, so BOLT writes no output for it.
# ENTRY: BOLT-ERROR: the new code of {{.*}} is outside the range of a direct branch

  .text

## The words of retaasppc and retabsppc with the address of the instruction
## itself: the assembler does not have the feature on.
  .globl _reads_after
  .p2align 2
_reads_after:
  .long 0x5500001f
  mov x0, x16
  ret

  .globl _writes_after
  .p2align 2
_writes_after:
  .long 0x5520001f
  mov x16, #0
  ret

  .globl _to_reads_after
  .p2align 2
_to_reads_after:
  .cfi_startproc
  mov x16, #42
  b _reads_after
  .cfi_endproc

  .globl _to_writes_after
  .p2align 2
_to_writes_after:
  .cfi_startproc
  mov x16, #42
  b _writes_after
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
  bl _to_reads_after
  bl _to_writes_after
  mov w0, #0
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## Keeps the new code out of the reach of a branch.
  .zerofill __DATA,__bss,_space,0x12c00000,14
