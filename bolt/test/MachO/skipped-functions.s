## Check which code of an arm64 Mach-O executable BOLT leaves at its address.
## Nothing in the file says that a symbol of a code section is a function, and
## there are no relocations that show where control can go. BOLT emits a
## function at a new address only if there is evidence that it is a function,
## if its unwind information can describe the new code and if all of its
## control flow is known.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: llvm-bolt %t.exe -o %t.bolt | FileCheck %s
# RUN: llvm-objdump -d --no-show-raw-insn %t.bolt \
# RUN:   | FileCheck %s --check-prefix=CODE
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

# CHECK:     BOLT-INFO: 3 out of 9 functions ({{.*}}% of the code) were optimized
# CHECK-DAG: BOLT-INFO:   1 functions ({{.*}}% of the code) are skipped: no unwind information and a load of its bytes
# CHECK-DAG: BOLT-INFO:   1 functions ({{.*}}% of the code) are skipped: DWARF unwind information that has no compact encoding
# CHECK-DAG: BOLT-INFO:   1 functions ({{.*}}% of the code) are skipped: PC-relative load of a variable
# CHECK-DAG: BOLT-INFO:   1 functions ({{.*}}% of the code) are skipped: unsupported control flow
# CHECK-DAG: BOLT-INFO:   2 functions ({{.*}}% of the code) are skipped: no instruction that ends the function
# CHECK:     BOLT-INFO: 3 functions were emitted

## The code that stays in place is not changed.
# CODE:      <_table>:
# CODE-NEXT:   ret
# CODE:      <_no_unwind_info>:
# CODE-NEXT:   b 0x{{.*}} <_no_unwind_info>
# CODE:      <_dwarf>:
# CODE-NEXT:   str x19, [sp, #-0x10]!
# CODE:      <_load_variable>:
# CODE-NEXT:   nop
# CODE-NEXT:   ldr d0, 0x
# CODE:      <_computed_goto>:
# CODE-NEXT:   adr x8, 0x
# CODE:      <_falls_through>:
# CODE-NEXT:   add w0, w0, #0x1
# CODE:      <_conditional>:
# CODE-NEXT:   cbz w0, 0x
# CODE:      <_good>:
# CODE-NEXT:   b 0x{{.*}} <_good>
# CODE:      <_main>:
# CODE-NEXT:   b 0x{{.*}} <_main>
# CODE:      Disassembly of section __BOLT,__text:
# CODE:      <_no_unwind_info>:
# CODE:      <_good>:
# CODE:      <_main>:
## The code that BOLT emits reaches the code that stays in place at its
## address.
# CODE:        bl 0x{{.*}} <_dwarf>

  .text

## Data that code reads. Its first word is the encoding of ret.
  .p2align 2
_table:
  .long 0xd65f03c0
  .long 20

  .p2align 2
_no_unwind_info:
  mov w0, #1
  ret

## The unwinder looks up DWARF CFI in a section of the input, which has no
## room for the CFI of new code. This frame has no compact encoding.
  .p2align 2
_dwarf:
  .cfi_startproc
  str x19, [sp, #-16]!
  .cfi_def_cfa_offset 16
  .cfi_offset w19, -16
  mov w0, #2
  ldr x19, [sp], #16
  .cfi_def_cfa_offset 0
  .cfi_restore w19
  ret
  .cfi_endproc

## The linker turns this into a PC-relative load. Its register
## cannot hold an address, and the new code cannot load a copy of a variable.
  .p2align 2
_load_variable:
  .cfi_startproc
Lloh0:
  adrp x8, _variable@PAGE
Lloh1:
  ldr d0, [x8, _variable@PAGEOFF]
  .loh AdrpLdr Lloh0, Lloh1
  fcvtzs w0, d0
  ret
  .cfi_endproc

  .p2align 2
_computed_goto:
  .cfi_startproc
  adr x8, Ltarget
  cbz w0, Lskip
  br x8
Lskip:
  mov w0, #0
  ret
Ltarget:
  mov w0, #4
  ret
  .cfi_endproc

## Returns its argument plus 6: continues with the code of the functions that
## follow it. The code there can expect any register to have the value it has
## here, which a branch that has to reach far would not preserve.
  .p2align 2
_falls_through:
  .cfi_startproc
  add w0, w0, #1
  .cfi_endproc

## Execution continues past a conditional branch that is the last instruction
## of a function.
  .p2align 2
_conditional:
  .cfi_startproc
Lagain:
  cbz w0, Lagain
  .cfi_endproc

  .p2align 2
_good:
  .cfi_startproc
  add w0, w0, #5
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
  mov w19, #0
  bl _no_unwind_info
  add w19, w19, w0
  bl _dwarf
  add w19, w19, w0
  bl _load_variable
  add w19, w19, w0
  mov w0, #1
  bl _computed_goto
  add w19, w19, w0
  mov w0, #0
  bl _falls_through
  add w19, w19, w0
  adrp x8, _table@PAGE
  add x8, x8, _table@PAGEOFF
  ldr w0, [x8, #4]
  add w19, w19, w0
  subs w0, w19, #36
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc

  .data
  .p2align 3
_variable:
  .double 3.0

.subsections_via_symbols
