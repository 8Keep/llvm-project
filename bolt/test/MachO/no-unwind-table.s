## Check that BOLT emits the functions of an arm64 Mach-O executable that has no
## unwind table, like a program that is compiled without unwind tables. There is
## nothing to describe the new code with, and nothing that the unwinder could
## mistake for a description of it: no table is built.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: llvm-readobj --sections %t.exe | FileCheck %s --check-prefix=SECTIONS
# RUN: llvm-bolt %t.exe -o %t.bolt | FileCheck %s
# RUN: llvm-objdump -d --no-show-raw-insn %t.bolt \
# RUN:   | FileCheck %s --check-prefix=CODE
# RUN: llvm-readobj --sections %t.bolt | FileCheck %s --check-prefix=SECTIONS
# RUN: llvm-objdump --macho --unwind-info %t.bolt \
# RUN:   | FileCheck %s --check-prefix=UNWIND --allow-empty
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

# SECTIONS-NOT: __unwind_info

## The entry point is known to be code, and so is what it calls.
# CHECK: BOLT-INFO: 3 out of 4 functions ({{.*}}% of the code) were optimized
# CHECK: BOLT-INFO:   1 functions ({{.*}}% of the code) are skipped: no unwind information and no call to it

# CODE:      <_helper>:
# CODE-NEXT:   b 0x{{.*}} <_helper>
# CODE:      <_leaf>:
# CODE-NEXT:   b 0x{{.*}} <_leaf>
# CODE:      <_words>:
# CODE-NEXT:   nop
# CODE:      <_main>:
# CODE-NEXT:   b 0x{{.*}} <_main>
# CODE:      Disassembly of section __BOLT,__text:
# CODE:      <_helper>:
# CODE:      <_leaf>:
# CODE:      <_main>:

# UNWIND-NOT: Second level indices

  .text

  .p2align 2
_helper:
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  bl _leaf
  add w0, w0, #1
  ldp x29, x30, [sp], #16
  ret

  .p2align 2
_leaf:
  mov w0, #2
  ret

## Data that is made of the encodings of nop and ret, which the code reads
## through a pointer in data.
  .p2align 2
_words:
  .long 0xd503201f
  .long 0xd65f03c0

## Return 0 if the functions returned what they return in the input and the
## data is what it is in the input.
  .globl _main
  .p2align 2
_main:
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  bl _helper
  adrp x8, _words_pointer@PAGE
  ldr x8, [x8, _words_pointer@PAGEOFF]
  ldr w9, [x8]
  mov w8, #0x201f
  movk w8, #0xd503, lsl #16
  cmp w9, w8
  ccmp w0, #3, #0, eq
  cset w0, ne
  ldp x29, x30, [sp], #16
  ret

  .data
  .p2align 3
_words_pointer:
  .quad _words

.subsections_via_symbols
