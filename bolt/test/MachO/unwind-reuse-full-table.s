## Check the unwind table of the output of an arm64 Mach-O file whose table
## has no room even for the entry that ends the original code. _bare has no
## unwind information, as a function of an assembly source can: BOLT moves it
## whatever the table has room for, and the table of the output then needs
## one entry more than the page of the input has. Without reused entries the
## output keeps the table of the input and the functions with unwind
## information are skipped. With reused entries the table has room for new
## code, and the output gets a table that describes it.
##
## The input is used exactly as ld64.lld writes it. The 979 functions that
## --skip-funcs keeps out fill the one page of the table to its last byte:
## it has 1021 entries. The constants after the code put the table at the
## end of __TEXT, so that no room follows it.
# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld_nopad -headerpad 0x200 %t.o -o %t.exe
# RUN: llvm-objdump --macho --unwind-info %t.exe \
# RUN:   | FileCheck %s --check-prefix=INPUT
# DEFINE: %{bolt} = %macho_bolt '--skip-funcs=_held.*'
# RUN: %{bolt} %t.exe -o %t.keep --macho-reuse-unwind-entries=0 \
# RUN:   | FileCheck %s --check-prefix=KEEP
# RUN: %{bolt} %t.exe -o %t.bolt | FileCheck %s
# RUN: llvm-nm -n %t.bolt > %t.out.txt
# RUN: llvm-objdump --macho --unwind-info %t.bolt >> %t.out.txt
# RUN: FileCheck %s --check-prefix=OUTPUT < %t.out.txt
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

# INPUT:     Second level index[0]
# INPUT:     [1020]: function offset=
# INPUT-NOT: function offset=

# KEEP:     BOLT-INFO: the unwind table has room for the new code of 0 out of 41 functions that have unwind information.
# KEEP-NOT: reuses the table entries

# CHECK: BOLT-INFO: the unwind table has room for the new code of 29 out of 41 functions that have unwind information.
# CHECK: BOLT-INFO: {{.*}} reuses the table entries of 30 moved functions
# CHECK: BOLT-INFO: entry redirects: 30 direct, 0 via branch islands, 0 not redirected

## The table of the output: one entry without unwind information for the
## original code of the functions at the start of the image, and the entries
## of the new code after the entry that ends the original code.
# OUTPUT:      [[#%x,OLD:]] t _liveleaf0
# OUTPUT:      [[#%x,NEW:]] s _liveleaf0
# OUTPUT-NEXT: [[#%x,NEWFRAME:]] s _liveframe1
# OUTPUT:      [[#%x,NEWBARE:]] s _bare
# OUTPUT-NEXT: [[#%x,NEWMAIN:]] s _main
# OUTPUT:      Second level index[0]
# OUTPUT:      [0]: function offset=0x{{0*}}[[#OLD - 0x100000000]], encoding[{{.*}}]=0x00000000
# OUTPUT:      function offset=0x{{0*}}[[#NEW - 0x100000000]], encoding[{{.*}}]=0x02000000
# OUTPUT-NEXT: function offset=0x{{0*}}[[#NEWFRAME - 0x100000000]], encoding[{{.*}}]=0x04000000
# OUTPUT:      function offset=0x{{0*}}[[#NEWBARE - 0x100000000]], encoding[{{.*}}]=0x00000000
# OUTPUT-NEXT: function offset=0x{{0*}}[[#NEWMAIN - 0x100000000]], encoding[{{.*}}]=0x04000000

  .text
  .macro leaf prefix
  .p2align 2
_\prefix\()leaf\@:
  .cfi_startproc
  add w0, w0, #1
  ret
  .cfi_endproc
  .endm
  .macro frame prefix
  .p2align 2
_\prefix\()frame\@:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  add w0, w0, #2
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc
  .endm

## The functions that BOLT moves: 40 with unwind information, each with an
## entry of its own, the one without, and _main.
  .rept 20
  leaf live
  frame live
  .endr

  .globl _bare
  .p2align 2
_bare:
  add w0, w0, #3
  ret

## Returns 0 if _bare added what it adds.
  .globl _main
  .p2align 2
_main:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  mov w0, #0
  bl _bare
  sub w0, w0, #3
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

  .rept 489
  leaf held
  frame held
  .endr
  leaf held

  .section __TEXT,__const
  .space 0x32a0
  .subsections_via_symbols
