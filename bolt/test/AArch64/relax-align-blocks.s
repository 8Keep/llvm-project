## Check that llvm-bolt counts the padding that --align-blocks puts in front of
## basic blocks when it relaxes branches inside a function. In both functions
## the first branch does not reach its target with the padding that this run
## puts in front of the loop.

# REQUIRES: system-linux

# RUN: llvm-mc -filetype=obj -triple aarch64-unknown-unknown -mattr=+cmpbr \
# RUN:   %s -o %t.o
# RUN: link_fdata %s %t.o %t.fdata
# RUN: llvm-strip --strip-unneeded %t.o
# RUN: %clang %cflags %t.o -o %t.exe -Wl,-q
# RUN: llvm-bolt %t.exe -o %t.bolt --data %t.fdata --align-blocks
# RUN: llvm-objdump -d --no-show-raw-insn --disassemble-symbols=foo,_start \
# RUN:   %t.bolt | FileCheck %s

## A function that is not simple is relaxed as without the padding. For its
## conditional tail call llvm-bolt puts a trampoline at the end of the
## function. That end is 32764 bytes away from the tbz, which is the range of
## the branch. The block after the nop is aligned and needs no padding.

# RUN: llvm-bolt %t.exe -o %t.pba.bolt --preserve-blocks-alignment
# RUN: llvm-objdump -d --no-show-raw-insn --disassemble-symbols=nonsimple \
# RUN:   %t.pba.bolt | FileCheck %s --check-prefix=CHECK-PBA

# CHECK-PBA:      <nonsimple>:
# CHECK-PBA-NEXT:   tbz w0, #0x0, 0x[[#%x,TRAMPOLINE:]]
# CHECK-PBA:        [[#TRAMPOLINE]]: b 0x{{[0-9a-f]+}} <foo>

  .text
  .globl nonsimple
  .type nonsimple, %function
nonsimple:
  tbz x0, #0, foo
  ldr x16, [sp]
  cbz x1, .Tnonsimple_block
  nop
.Tnonsimple_block:
  .rept 8186
    add x1, x1, #1
  .endr
## Unknown control flow.
  br x16
.size nonsimple, .-nonsimple

## The target of the cbgt is 1012 bytes away, and 1024 bytes with the padding.
## The range of the branch is 1020 bytes. The function is smaller than 1024
## bytes without the padding.

# CHECK:      <foo>:
# CHECK-NEXT:   cbge x1, x0, 0x[[#%x,LOOP:]]
# CHECK-NEXT:   b 0x[[#%x,END:]]
# CHECK:        [[#LOOP]]: add x1, x1, #0x1
# CHECK:        [[#END]]: ret

  .globl foo
  .type foo, %function
foo:
# FDATA: 0 [unknown] 0 1 foo 0 0 1
.Tfoo_entry:
  cbgt x0, x1, .Tfoo_end
# FDATA: 1 foo #.Tfoo_entry# 1 foo #.Tfoo_loop# 0 1
.Tfoo_loop:
  .rept 250
    add x1, x1, #1
  .endr
  cmp x1, #100
.Tfoo_back:
  b.ne .Tfoo_loop
# FDATA: 1 foo #.Tfoo_back# 1 foo #.Tfoo_loop# 0 1000
.Tfoo_end:
  ret
# FDATA: 1 foo #.Tfoo_back# 1 foo #.Tfoo_end# 0 1
.size foo, .-foo

## The target of the tbz is 32764 bytes away, which is the range of the branch.

# CHECK:      <_start>:
# CHECK-NEXT:   tbnz w0, #0x0, 0x[[#%x,LOOP:]]
# CHECK-NEXT:   b 0x[[#%x,END:]]
# CHECK:        [[#LOOP]]: add x1, x1, #0x1
# CHECK:        [[#END]]: ret

  .globl _start
  .type _start, %function
_start:
# FDATA: 0 [unknown] 0 1 _start 0 0 1
.Tstart_entry:
  tbz x0, #0, .Tstart_end
# FDATA: 1 _start #.Tstart_entry# 1 _start #.Tstart_loop# 0 1
.Tstart_loop:
  .rept 8188
    add x1, x1, #1
  .endr
  cmp x1, #100
.Tstart_back:
  b.ne .Tstart_loop
# FDATA: 1 _start #.Tstart_back# 1 _start #.Tstart_loop# 0 1000
.Tstart_end:
  ret
# FDATA: 1 _start #.Tstart_back# 1 _start #.Tstart_end# 0 1
.size _start, .-_start

## Force relocation mode.
  .reloc 0, R_AARCH64_NONE
