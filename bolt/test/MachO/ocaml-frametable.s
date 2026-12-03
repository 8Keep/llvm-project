## Check that BOLT rejects a Mach-O image that has the frame tables of the
## OCaml runtime: they describe return addresses, and the code that BOLT
## emits has other return addresses.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: not llvm-bolt %t.exe -o %t.bolt 2>&1 | FileCheck %s

# CHECK: BOLT-ERROR: the input has frame tables of the OCaml runtime, which describe code by its address

  .text
  .globl _main
  .p2align 2
_main:
  .cfi_startproc
  mov w0, #0
  ret
  .cfi_endproc

  .data
  .globl _caml_frametable
  .p2align 3
_caml_frametable:
  .quad 0
