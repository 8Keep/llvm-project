## Check that the code BOLT emits refers to the addresses the input refers to.
## The data objects that the test refers to keep their addresses, and a function
## whose address is taken is known to the rest of the image by its original
## address.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: llvm-bolt %t.exe -o %t.bolt | FileCheck %s --check-prefix=BOLT
# RUN: llvm-objdump -d --no-show-raw-insn %t.exe \
# RUN:   | FileCheck %s --check-prefix=INPUT
# RUN: llvm-nm -n %t.exe > %t.code
# RUN: llvm-objdump -d --no-show-raw-insn %t.bolt >> %t.code
# RUN: FileCheck %s < %t.code
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

# BOLT: BOLT-INFO: 6 out of 6 functions (100.0% of the code) were optimized

# INPUT:      <_get_literal>:
# INPUT-NEXT:   nop
# INPUT-NEXT:   ldr w0, 0x
# INPUT:      <_get_fp>:
# INPUT-NEXT:   nop
# INPUT-NEXT:   ldr d0, 0x
# INPUT:      <_get_string>:
# INPUT-NEXT:   adr x0, 0x
# INPUT-NEXT:   nop

# CHECK:      [[#%x,STRING:]] {{[sS]}} _string{{$}}
# CHECK:      {{^0*}}[[#%x,SELF:]] <_self>:
# CHECK:      Disassembly of section __BOLT,__text:

## A function that takes its own address gets the address of its original
## code, which is what a pointer to the function in data holds.
# CHECK:      <_self>:
# CHECK-NEXT:   adrp x0, 0x[[#%x,PAGE:]]
# CHECK-NEXT:   add x0, x0, #0x[[#%x,SELF - PAGE]]
# CHECK-NEXT:   ret

# CHECK:      <_get_data>:
# CHECK-NEXT:   adrp x0, 0x[[#%x,DATA_PAGE:]] <_var>
# CHECK-NEXT:   add x0, x0, #0x0
# CHECK-NEXT:   ldr w0, [x0]

## The linker turned the following references into instructions that reach
## their target with a short offset from the instruction. Such a load reaches
## the same address from the new code if its register can hold the address.
# CHECK:      <_get_literal>:
# CHECK-NEXT:   adrp x0, 0x[[#%x,]]
# CHECK-NEXT:   ldr w0, [x0, #0x[[#%x,]]]
# CHECK-NEXT:   ret

## Otherwise the new code loads a copy of the constant.
# CHECK:      {{^0*}}[[#%x,GET_FP:]] <_get_fp>:
# CHECK-NEXT:   ldr d0, 0x[[#%x,GET_FP + 8]] <_get_fp+0x8>
# CHECK-NEXT:   ret

# CHECK:      <_get_string>:
# CHECK-NEXT:   adrp x0, 0x[[#%x,STRING_PAGE:]]
# CHECK-NEXT:   add x0, x0, #0x[[#STRING - STRING_PAGE]]
# CHECK-NEXT:   ret

  .text
  .p2align 2
_self:
  .cfi_startproc
  adr x0, _self
  ret
  .cfi_endproc

  .p2align 2
_get_data:
  .cfi_startproc
  adrp x0, _var@PAGE
  add x0, x0, _var@PAGEOFF
  ldr w0, [x0]
  ret
  .cfi_endproc

  .p2align 2
_get_literal:
  .cfi_startproc
Lloh0:
  adrp x8, _literal@PAGE
Lloh1:
  ldr w0, [x8, _literal@PAGEOFF]
  .loh AdrpLdr Lloh0, Lloh1
  ret
  .cfi_endproc

  .p2align 2
_get_fp:
  .cfi_startproc
Lloh2:
  adrp x8, _fp_literal@PAGE
Lloh3:
  ldr d0, [x8, _fp_literal@PAGEOFF]
  .loh AdrpLdr Lloh2, Lloh3
  ret
  .cfi_endproc

  .p2align 2
_get_string:
  .cfi_startproc
Lloh4:
  adrp x0, _string@PAGE
Lloh5:
  add x0, x0, _string@PAGEOFF
  .loh AdrpAdd Lloh4, Lloh5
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
  mov w19, #1
  bl _self
  adrp x8, _self_pointer@PAGE
  ldr x8, [x8, _self_pointer@PAGEOFF]
  cmp x0, x8
  b.ne Lexit
  mov w19, #2
  bl _get_data
  cmp w0, #42
  b.ne Lexit
  mov w19, #3
  bl _get_literal
  mov w8, #0x1234
  cmp w0, w8
  b.ne Lexit
  mov w19, #4
  bl _get_fp
  fmov x0, d0
  mov x8, #0x4004000000000000
  cmp x0, x8
  b.ne Lexit
  mov w19, #5
  bl _get_string
  ldrb w0, [x0]
  cmp w0, #79
  b.ne Lexit
  mov w19, #0
Lexit:
  mov w0, w19
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc

  .section __TEXT,__const
  .p2align 3
_fp_literal:
  .quad 0x4004000000000000
_literal:
  .long 0x1234

  .section __TEXT,__cstring,cstring_literals
_string:
  .asciz "OK"

  .data
  .p2align 3
_var:
  .long 42
  .p2align 3
_self_pointer:
  .quad _self

.subsections_via_symbols
