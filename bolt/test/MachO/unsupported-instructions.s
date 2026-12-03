## Check what BOLT does with instructions of a Mach-O executable that refer
## to an address relative to themselves and have no register that can hold
## that address in the new code, and with an instruction that it cannot
## emit: the function is skipped.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: llvm-bolt %t.exe -o /dev/null -v=2 | FileCheck %s
# CHECK-DAG: BOLT-INFO: _load_zero is skipped: unsupported instruction
# CHECK-DAG: BOLT-INFO: _hinted_branch is skipped: unsupported instruction
# CHECK-DAG: BOLT-INFO: _compare_branch is skipped: unsupported instruction
# CHECK-DAG: BOLT-INFO: _debugger_trap is skipped: debugger trap (brk #0xf000)
# CHECK-DAG: BOLT-INFO: _address_zero is skipped: PC-relative address with the zero register as destination
# CHECK-DAG: BOLT-INFO: _page_zero is skipped: PC-relative address with the zero register as destination
# CHECK:      BOLT-INFO:   3 functions ({{.*}}% of the code) are skipped: unsupported instruction
# CHECK-NEXT: BOLT-INFO:   1 functions ({{.*}}% of the code) are skipped: debugger trap (brk #0xf000)
# CHECK-NEXT: BOLT-INFO:   2 functions ({{.*}}% of the code) are skipped: PC-relative address with the zero register as destination
# CHECK-NOT:  are skipped
  .text

## The load is done, and its result is not used.
  .globl _load_zero
  .p2align 2
_load_zero:
  .cfi_startproc
  ldr xzr, Lconstant
  mov w0, #1
  ret
  .cfi_endproc

  .p2align 3
Lconstant:
  .quad 0x1122334455667788

## The word is the encoding of bc.eq, a conditional branch with a hint, to
## the instruction after the next one. Processors without the instruction
## cannot execute it: nothing calls this function.
  .globl _hinted_branch
  .p2align 2
_hinted_branch:
  .cfi_startproc
  cmp w0, #3
  .long 0x54000050
  mov w0, #0
  ret
  .cfi_endproc

## The word is the encoding of cbgt w1, w2, a branch that compares two
## registers, to the instruction after the next one. Nothing calls this
## function either.
  .globl _compare_branch
  .p2align 2
_compare_branch:
  .cfi_startproc
  .long 0x74020041
  mov w0, #0
  ret
  .cfi_endproc

## The trap of __builtin_debugtrap(): execution continues after it when a
## debugger is attached. Nothing calls this function.
  .globl _debugger_trap
  .p2align 2
_debugger_trap:
  .cfi_startproc
  brk #0xf000
  mov w0, #5
  ret
  .cfi_endproc

## The instruction has no effect. The two instructions that BOLT emits for
## an adr name the register twice, and in the second one the encoding of
## the zero register stands for the stack pointer.
  .globl _address_zero
  .p2align 2
_address_zero:
  .cfi_startproc
  adr xzr, Lconstant
  mov w0, #4
  ret
  .cfi_endproc

  .globl _page_zero
  .p2align 2
_page_zero:
  .cfi_startproc
  adrp xzr, Lconstant@PAGE
  mov w0, #8
  ret
  .cfi_endproc

## Return 0 if every function returned what it returns in the input.
  .globl _main
  .p2align 2
_main:
  .cfi_startproc
  stp x20, x19, [sp, #-32]!
  stp x29, x30, [sp, #16]
  add x29, sp, #16
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  .cfi_offset w19, -24
  .cfi_offset w20, -32
  bl _load_zero
  mov w19, w0
  bl _address_zero
  add w19, w19, w0
  bl _page_zero
  add w19, w19, w0
  subs w0, w19, #13
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc
