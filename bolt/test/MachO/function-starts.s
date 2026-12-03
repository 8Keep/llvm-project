## Check that a symbol of a code section that the list of function starts of an
## arm64 Mach-O executable does not have, and that the unwind table does not
## describe as a function, is not treated as a function. Apple's ld lists the
## starts of the pieces of code that it places on their own. BOLT treats a
## symbol that is not in the list as the name of an address inside such a piece:
## an alternate entry of a function, or data in it, which BOLT must not
## overwrite with a branch to new code.
##
## ld64.lld lists the symbols of the code section of this test, so a script
## removes the address of the alternate entry symbol from the list.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: %python %S/Inputs/drop-function-start.py %t.exe %t.patched 1
# RUN: llvm-objdump --macho --function-starts %t.exe \
# RUN:   | FileCheck %s --check-prefix=STARTS-LLD
# RUN: llvm-objdump --macho --function-starts %t.patched \
# RUN:   | FileCheck %s --check-prefix=STARTS

# STARTS-LLD: {{^}}[[#%x,LOAD:]]
# STARTS-LLD-NEXT: {{^0*}}[[#%x,LOAD + 16]]
# STARTS-LLD-NEXT: {{^0*}}[[#%x,LOAD + 24]]

# STARTS: {{^}}[[#%x,LOAD:]]
# STARTS-NEXT: {{^0*}}[[#%x,LOAD + 24]]
# STARTS-NOT: {{^[0-9a-f]+$}}

## The user says that every symbol of a code section is a function.
# RUN: llvm-bolt %t.patched -o %t.bolt --macho-no-unwind-functions=all \
# RUN:   | FileCheck %s
# RUN: llvm-objdump -d --no-show-raw-insn %t.bolt \
# RUN:   | FileCheck %s --check-prefix=CODE
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

## _words is not one of the functions: it is an address inside _load_word,
## which is skipped because of the pointer.
# CHECK: BOLT-INFO: 1 out of 2 functions ({{.*}}% of the code) were optimized
# CHECK: BOLT-INFO:   1 functions ({{.*}}% of the code) are skipped: pointer in data to an address inside the function

# CODE:      <_load_word>:
# CODE-NEXT:   adrp x8, 0x
# CODE:      <_words>:
# CODE-NEXT:   nop
# CODE-NEXT:   ret
# CODE:      <_main>:
# CODE-NEXT:   b 0x{{.*}} <_main>

## With the list of ld64.lld, _words is treated as a function, as the user says
## it is: its first word is overwritten.
# RUN: llvm-bolt %t.exe -o %t.all.bolt --macho-no-unwind-functions=all \
# RUN:   | FileCheck %s --check-prefix=ALL
# RUN: llvm-objdump -d --no-show-raw-insn %t.all.bolt \
# RUN:   | FileCheck %s --check-prefix=ALL-CODE

# ALL: BOLT-INFO: 3 out of 3 functions (100.0% of the code) were optimized

# ALL-CODE:      <_words>:
# ALL-CODE-NEXT:   b 0x{{.*}} <_words>

  .text

## Reads the first of the two words that follow its code, through a pointer in
## data. The words are the encodings of nop and ret.
  .globl _load_word
  .p2align 2
_load_word:
  .cfi_startproc
  adrp x8, _words_pointer@PAGE
  ldr x8, [x8, _words_pointer@PAGEOFF]
  ldr w0, [x8]
  ret
  .globl _words
  .alt_entry _words
_words:
  .long 0xd503201f
  .long 0xd65f03c0
  .cfi_endproc

## Return 0 if the word is what it is in the input.
  .globl _main
  .p2align 2
_main:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  bl _load_word
  mov w1, #0x201f
  movk w1, #0xd503, lsl #16
  cmp w0, w1
  cset w0, ne
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

  .data
  .p2align 3
_words_pointer:
  .quad _words

.subsections_via_symbols
