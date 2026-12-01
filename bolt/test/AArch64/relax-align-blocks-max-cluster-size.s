## Check that the padding that --align-blocks can put in front of basic blocks
## does not make llvm-bolt refuse a function. The loop of _start is at offset
## 16 and gets no padding. The target of the tbz is 32764 bytes away, which is
## the range of the branch. _start takes up to 32812 bytes with the 32 bytes
## that a function can be moved to align it. With the largest padding in front
## of the loop the tbz would get a trampoline, and with a trampoline _start
## would exceed a maximum cluster size of 32812 bytes. The padding is then not
## counted. llvm-bolt rewrote this input before the padding was counted; the
## test checks that counting it does not make llvm-bolt refuse the input.

# REQUIRES: system-linux

# RUN: llvm-mc -filetype=obj -triple aarch64-unknown-unknown %s -o %t.o
# RUN: link_fdata %s %t.o %t.fdata
# RUN: llvm-strip --strip-unneeded %t.o
# RUN: %clang %cflags %t.o -o %t.exe -Wl,-q
# RUN: llvm-bolt %t.exe -o %t.bolt --data %t.fdata --align-blocks \
# RUN:   --max-cluster-size=32812
# RUN: llvm-objdump -d --no-show-raw-insn --disassemble-symbols=_start \
# RUN:   %t.bolt | FileCheck %s

# CHECK:      <_start>:
# CHECK:        tbz w0, #0x0, 0x[[#%x,END:]]
# CHECK:        [[#END]]: ret

  .text
  .globl _start
  .type _start, %function
_start:
# FDATA: 0 [unknown] 0 1 _start 0 0 1
  add x2, x2, #1
  add x2, x2, #1
  add x2, x2, #1
.Tstart_tbz:
  tbz x0, #0, .Tstart_end
# FDATA: 1 _start #.Tstart_tbz# 1 _start #.Tstart_loop# 0 1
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
