## Check that a function of a Mach-O executable is skipped if data has a
## pointer to an address inside it, like the address that a call returns to
## or the address of a label. The program can compare such a pointer with a
## return address or branch to it, and the new code has other addresses. A
## pointer to the start of a function is the value of a function pointer:
## the original entry of the function stays valid.

# RUN: %clang %macho_cflags -c %s -o %t.o

## Pointers that the dynamic linker finds through chained fixups.
# RUN: %macho_lld -fixup_chains %t.o -o %t.exe
# RUN: llvm-objdump --macho --chained-fixups %t.exe | FileCheck %s --check-prefix=CHAINED
# RUN: llvm-bolt %t.exe -o %t.bolt -v=2 | FileCheck %s
# RUN: llvm-objdump -d --no-show-raw-insn %t.bolt \
# RUN:   | FileCheck %s --check-prefix=CODE
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

## Pointers that the dynamic linker finds through rebase opcodes.
# RUN: %macho_lld -no_fixup_chains %t.o -o %t.rebase.exe
# RUN: llvm-objdump --macho --rebase %t.rebase.exe | FileCheck %s --check-prefix=REBASE
# RUN: llvm-bolt %t.rebase.exe -o %t.rebase.bolt -v=2 | FileCheck %s
# RUN: llvm-objdump -d --no-show-raw-insn %t.rebase.bolt \
# RUN:   | FileCheck %s --check-prefix=CODE
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.rebase.exe && %t.rebase.bolt %}

## The same with data that the linker places after a gap at the start of
## its segment: the location of a pointer is relative to the segment.
# RUN: %clang %macho_cflags -c %s -o %t.gap.o -Wa,--defsym,GAP=1
# RUN: %macho_lld -no_fixup_chains %t.gap.o -o %t.gap.exe
# RUN: llvm-bolt %t.gap.exe -o %t.gap.bolt -v=2 | FileCheck %s
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.gap.exe && %t.gap.bolt %}

## A pointer to a symbol that another image can replace is bound by name,
## with the offset of the address: a weak definition.
# RUN: %clang %macho_cflags -c %s -o %t.weak.o -Wa,--defsym,WEAK=1
# RUN: %macho_lld -fixup_chains %t.weak.o -o %t.weak.exe
# RUN: llvm-objdump --macho --chained-fixups %t.weak.exe | FileCheck %s --check-prefix=CHAINED
# RUN: llvm-bolt %t.weak.exe -o %t.weak.bolt -v=2 | FileCheck %s
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.weak.exe && %t.weak.bolt %}
## The same with bind opcodes, which have an entry for the weak definition.
# RUN: %macho_lld -no_fixup_chains %t.weak.o -o %t.weak.rebase.exe
# RUN: llvm-objdump --macho --weak-bind %t.weak.rebase.exe \
# RUN:   | FileCheck %s --check-prefix=WEAK-BIND
# RUN: llvm-bolt %t.weak.rebase.exe -o %t.weak.rebase.bolt -v=2 | FileCheck %s
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ \
# RUN:   %t.weak.rebase.exe && %t.weak.rebase.bolt %}

# WEAK-BIND: _caller

# CHAINED: chained fixups header
# REBASE:  __DATA   __data {{.*}} pointer

# CHECK-DAG: BOLT-INFO: _caller is skipped: pointer in data to an address inside the function
# CHECK-DAG: BOLT-INFO: _dispatch is skipped: pointer in data to an address inside the function
# CHECK:     BOLT-INFO: 3 out of 5 functions ({{.*}}% of the code) were optimized

# CODE:      <_lookup>:
# CODE-NEXT:   b 0x{{.*}} <_lookup>
# CODE:      <_caller>:
# CODE-NEXT:   stp x29, x30, [sp, #-0x10]!
# CODE:      <_dispatch>:
# CODE-NEXT:   adrp x8, 0x
# CODE:      <_pointed>:
# CODE-NEXT:   b 0x{{.*}} <_pointed>
# CODE:      <_main>:
# CODE-NEXT:   b 0x{{.*}} <_main>


  .text

## Returns 0 if the address that it returns to is the one in _site.
  .globl _lookup
  .p2align 2
_lookup:
  .cfi_startproc
  adrp x8, _site@PAGE
  ldr x8, [x8, _site@PAGEOFF]
  cmp x30, x8
  cset w0, ne
  ret
  .cfi_endproc

  .globl _caller
.ifdef WEAK
  .weak_definition _caller
.endif
  .p2align 2
_caller:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  bl _lookup
Lsite:
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## Branches to a label of the table _labels.
  .globl _dispatch
  .p2align 2
_dispatch:
  .cfi_startproc
  adrp x8, _labels@PAGE
  add x8, x8, _labels@PAGEOFF
  ldr x8, [x8, w0, uxtw #3]
  br x8
Lzero:
  mov w0, #10
  ret
Lone:
  mov w0, #11
  ret
  .cfi_endproc

## Called through the pointer _function.
  .globl _pointed
  .p2align 2
_pointed:
  .cfi_startproc
  mov w0, #12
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
  bl _caller
  cbnz w0, Lexit
  mov w19, #2
  mov w0, #1
  bl _dispatch
  cmp w0, #11
  b.ne Lexit
  mov w19, #3
  adrp x8, _function@PAGE
  ldr x8, [x8, _function@PAGEOFF]
  blr x8
  cmp w0, #12
  b.ne Lexit
  mov w19, #0
Lexit:
  mov w0, w19
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc

  .data
.ifdef GAP
  .p2align 15
.else
  .p2align 3
.endif
_site:
  .quad Lsite
_labels:
  .quad Lzero
  .quad Lone
_function:
  .quad _pointed
.ifdef GAP
  .space 0x8000, 1
.endif
