## Check that the clustered relaxation counts the padding that --align-blocks
## puts in front of basic blocks. Each function has 276 bytes of code, and the
## loop of f_0 and of f_1 gets up to 12 bytes of padding. With the 32 bytes
## that a function can be moved to align it, f_0 and f_1 take up to 320 bytes
## and f_2 takes up to 308.

# REQUIRES: system-linux

# RUN: llvm-mc -filetype=obj -triple aarch64-unknown-unknown %s -o %t.o
# RUN: link_fdata %s %t.o %t.fdata
# RUN: llvm-strip --strip-unneeded %t.o
# RUN: %clang %cflags %t.o -o %t.exe -Wl,-q

## f_0 and f_1 do not fit into one cluster of 624 bytes, and the call of f_2
## is exactly 624 bytes away from it.

# RUN: llvm-bolt %t.exe -o %t.bolt --data %t.fdata --align-blocks \
# RUN:   --max-cluster-size=624 | FileCheck %s --check-prefix=CHECK-BOLT
# RUN: llvm-objdump -d --no-show-raw-insn --disassemble-symbols=f_0 %t.bolt \
# RUN:   | FileCheck %s --check-prefix=CHECK-DIRECT

# CHECK-BOLT:      BOLT-INFO: built 3 function fragment cluster(s)
# CHECK-BOLT:      BOLT-INFO: cluster: 0
# CHECK-BOLT-NEXT: BOLT-INFO:   1 fragment(s)
# CHECK-BOLT-NEXT: BOLT-INFO:   320 estimated bytes without thunks
# CHECK-BOLT-NOT:  thunks created

# CHECK-DIRECT: bl {{.*}} <f_2>

## The padding is an upper bound, and with it a branch can get a trampoline
## that it does not need. The estimate reserves 12 bytes for the conditional
## branch of f_0. With them and the padding f_0 is estimated at 332 bytes, more
## than a cluster of 328. The padding is then not counted.

# RUN: llvm-bolt %t.exe -o %t.fit.bolt --data %t.fdata --align-blocks \
# RUN:   --max-cluster-size=328 | FileCheck %s --check-prefix=CHECK-FIT

# CHECK-FIT:      BOLT-INFO: built 3 function fragment cluster(s)
# CHECK-FIT:      BOLT-INFO: cluster: 0
# CHECK-FIT-NEXT: BOLT-INFO:   1 fragment(s)
# CHECK-FIT-NEXT: BOLT-INFO:   308 estimated bytes without thunks

  .text
  .globl f_0
  .type f_0, %function
f_0:
# FDATA: 0 [unknown] 0 1 f_0 0 0 1
  mov x1, #0
.Tloop_0:
.Tcall:
  bl f_2
# FDATA: 1 f_0 #.Tcall# 1 f_2 0 0 1000
  .rept 64
    add x1, x1, #1
  .endr
  cmp x1, #100
.Tback_0:
  b.ne .Tloop_0
# FDATA: 1 f_0 #.Tback_0# 1 f_0 #.Tloop_0# 0 1000
.Tend_0:
  ret
# FDATA: 1 f_0 #.Tback_0# 1 f_0 #.Tend_0# 0 1
.size f_0, .-f_0

  .globl f_1
  .type f_1, %function
f_1:
# FDATA: 0 [unknown] 0 1 f_1 0 0 1
  mov x1, #0
.Tloop_1:
  add x1, x1, #1
  .rept 64
    add x1, x1, #1
  .endr
  cmp x1, #100
.Tback_1:
  b.ne .Tloop_1
# FDATA: 1 f_1 #.Tback_1# 1 f_1 #.Tloop_1# 0 1000
.Tend_1:
  ret
# FDATA: 1 f_1 #.Tback_1# 1 f_1 #.Tend_1# 0 1
.size f_1, .-f_1

  .globl f_2
  .type f_2, %function
f_2:
# FDATA: 0 [unknown] 0 1 f_2 0 0 1
  mov x1, #0
.Tloop_2:
  add x1, x1, #1
  .rept 64
    add x1, x1, #1
  .endr
  cmp x1, #100
.Tback_2:
  b.ne .Tloop_2
# FDATA: 1 f_2 #.Tback_2# 1 f_2 #.Tloop_2# 0 1000
.Tend_2:
  ret
# FDATA: 1 f_2 #.Tback_2# 1 f_2 #.Tend_2# 0 1
.size f_2, .-f_2

## Force relocation mode.
  .reloc 0, R_AARCH64_NONE
