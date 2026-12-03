## Check that llvm-bolt writes an output for an arm64 Mach-O executable
## with a function that returns with a check of its address against the
## address of an instruction (retaasppc with a label, FEAT_PAuth_LR), when
## the new code is out of the reach of a branch and that function branches,
## with a value in x16, to code that stays in place.
##
## _caller has such a return on one of its paths and branches to _leaf in
## another one. _leaf is skipped for its unwind information; it returns
## in the same way, and a read of x16 follows its return. _caller is
## skipped for its return, whatever is concluded for its branch, and _main
## moves.
##
## This test checks the instruction encodings and BOLT's rewriting
## decisions. It does not execute the instructions.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: llvm-bolt %t.exe -o %t.bolt -v=2 | FileCheck %s
# RUN: llvm-objdump -d --mattr=+pauth-lr -j __text %t.bolt \
# RUN:   | FileCheck %s --check-prefix=CODE

# CHECK-DAG: BOLT-INFO: _leaf is skipped: DWARF unwind information that has no compact encoding
# CHECK-DAG: BOLT-INFO: _caller is skipped: a pac-ret+pc instruction or a pacm hint
# CHECK:     BOLT-INFO: 1 out of 3 functions

# CODE:      <_caller>:
# CODE-NEXT:   cbz w0
# CODE:      <_main>:
# CODE-NEXT:   b 0x

  .arch_extension pauth-lr
  .text

  .globl _leaf
  .p2align 2
_leaf:
  .cfi_startproc
Lleaf_sign:
  paciasppc
  sub sp, sp, #32
  .cfi_def_cfa_offset 32
  str x30, [sp, #8]
  .cfi_offset w30, -24
  ldr x30, [sp, #8]
  add sp, sp, #32
  .cfi_def_cfa_offset 0
  .cfi_restore w30
  retaasppc Lleaf_sign
  mov x0, x16
  ret
  .cfi_endproc

  .globl _caller
  .p2align 2
_caller:
  .cfi_startproc
  cbz w0, Ltail
  tbz w0, #1, Lplain
Lcaller_sign:
  paciasppc
  mov w0, #1
  retaasppc Lcaller_sign
Lplain:
  mov w0, #2
  ret
Ltail:
  mov x16, #42
  b _leaf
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
  mov w0, #2
  bl _caller
  mov w0, #0
  bl _caller
  mov w0, #0
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## Keeps the new code out of the reach of a branch.
  .zerofill __DATA,__bss,_space,0x12c00000,14
