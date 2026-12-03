## Check what the unwind table of an arm64 Mach-O file without room for new
## code does with the code that an `adrp` leads to. With the `add` that
## follows it and replaces its register, the `adrp` forms one address: the
## start of a function, which is where the function is redirected. Any other
## `adrp` can lead to every address of its page: the functions of that page
## keep their entries of the table, and the functions of the other page of
## the code do not.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld_nopad -headerpad 0xc0 %t.o -o %t.raw
# RUN: %python %S/Inputs/tighten-unwind.py %t.raw %t.exe 104
# RUN: llvm-nm -n %t.exe > %t.in.txt
# RUN: llvm-objdump --macho --unwind-info %t.exe >> %t.in.txt
# RUN: FileCheck %s --check-prefix=INPUT < %t.in.txt
# RUN: llvm-bolt %t.exe -o %t.bolt | FileCheck %s
# RUN: llvm-nm -n %t.bolt > %t.out.txt
# RUN: llvm-objdump --macho --unwind-info %t.bolt >> %t.out.txt
# RUN: FileCheck %s --check-prefix=OUTPUT < %t.out.txt
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.raw && %t.bolt %}

# CHECK: BOLT-INFO: the plan of the unwind table reuses the table entries of 13 moved functions: BOLT expects their original code not to run
# CHECK: BOLT-INFO: entry redirects: 16 direct, 0 via branch islands, 0 not redirected

# INPUT:      [[#%x,NEAR:]] T _near1
# INPUT:      [[#%x,FAR:]] T _far1
# INPUT:      [[#%x,FAR2:]] T _far2
# INPUT:      [[#%x,FAR3:]] T _far3
# INPUT:      function offset=0x{{0*}}[[#NEAR - 0x100000000]], encoding[{{.*}}]=0x02001000

## The entry at the start of the table stands for the code of the first
## page, all of which is dead, and extends over the bytes of _pad, which
## have no unwind information either. The three functions of the other page
## keep their entries.
# OUTPUT:      [[#%x,NEAR:]] T _near1
# OUTPUT:      [[#%x,FAR:]] T _far1
# OUTPUT:      [[#%x,FAR2:]] T _far2
# OUTPUT:      [[#%x,FAR3:]] T _far3
# OUTPUT:      Second level index[0]
# OUTPUT:      [0]: function offset=0x{{0*}}[[#NEAR - 0x100000000]], encoding[{{.*}}]=0x00000000
# OUTPUT-NEXT: function offset=0x{{0*}}[[#FAR - 0x100000000]], encoding[{{.*}}]=0x0200b000
# OUTPUT-NEXT: function offset=0x{{0*}}[[#FAR2 - 0x100000000]], encoding[{{.*}}]=0x0200c000
# OUTPUT-NEXT: function offset=0x{{0*}}[[#FAR3 - 0x100000000]], encoding[{{.*}}]=0x0200d000
# OUTPUT-NEXT: function offset=0x{{.*}}, encoding[{{.*}}]=0x00000000

  .text

## A function without calls that moves the stack pointer by \frame bytes:
## every size is another compact encoding.
  .macro leaf name, frame
  .globl \name
  .p2align 2
\name:
  .cfi_startproc
  sub sp, sp, #\frame
  .cfi_def_cfa_offset \frame
  add w0, w0, #1
  add sp, sp, #\frame
  ret
  .cfi_endproc
  .endm

  .macro frame_begin
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  .endm

  .macro frame_end
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc
  .endm

  leaf _near1, 16
  leaf _near2, 32
  leaf _near3, 48
  leaf _near4, 64
  leaf _near5, 80
  leaf _near6, 96
  leaf _near7, 112
  leaf _near8, 128
  leaf _near9, 144
  leaf _near10, 160

## Calls _near2 through its address: one address, the start of the function.
  .globl _calls_start
  .p2align 2
_calls_start:
  frame_begin
  adrp x8, _near2@PAGE
  add x8, x8, _near2@PAGEOFF
  blr x8
  frame_end

## Calls _far2 through the address of its page and an offset that is not
## added to the register of the page: the page can be used for more.
  .globl _calls_page
  .p2align 2
_calls_page:
  frame_begin
  adrp x8, _far2@PAGE
  add x9, x8, _far2@PAGEOFF
  blr x9
  frame_end

## Returns 0 if every function added what it adds.
  .globl _main
  .p2align 2
_main:
  frame_begin
  mov w0, #0
  bl _near1
  bl _near2
  bl _near3
  bl _near4
  bl _near5
  bl _near6
  bl _near7
  bl _near8
  bl _near9
  bl _near10
  bl _calls_start
  bl _calls_page
  bl _far1
  bl _far2
  bl _far3
  sub w0, w0, #15
  frame_end

## The functions after these bytes are in the next page.
  .globl _pad
_pad:
  .space 4096

  leaf _far1, 176
  leaf _far2, 192
  leaf _far3, 208

  .subsections_via_symbols
