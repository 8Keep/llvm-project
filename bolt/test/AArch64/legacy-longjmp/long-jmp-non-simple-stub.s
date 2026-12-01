## Check what the stub-insertion pass does for a branch of a non-simple
## function that cannot reach its stub. A non-simple function gets its stubs
## at its end. F and N have a conditional tail call of Far. The stub at the end
## of N is 32768 bytes after the TBZ of N, 4 bytes out of its range. The stub
## of F is 32768 bytes before that TBZ, which is in its range.

# RUN: llvm-mc -filetype=obj -triple=aarch64-linux %s -o %t.o
# RUN: ld.lld %t.o -o %t.exe -q --entry=F

## The TBZ uses the stub of F.

# RUN: llvm-bolt %t.exe -o %t.bolt --lite=0 --skip-funcs=Far \
# RUN:   --align-functions=4
# RUN: llvm-objdump -d --no-show-raw-insn --disassemble-symbols=N %t.bolt \
# RUN:   | FileCheck %s

# CHECK: tbz w0, #0x0, 0x{{[0-9a-f]+}} <F+0x10>

## Without stubs of other functions no stub for Far is in range of the TBZ.

# RUN: not llvm-bolt %t.exe -o %t.bolt --lite=0 --skip-funcs=Far \
# RUN:   --align-functions=4 --group-stubs=false 2>&1 \
# RUN:   | FileCheck %s --check-prefix=CHECK-ERROR

## The same with a function of 4 bytes between F and N.

# RUN: llvm-mc -filetype=obj -triple=aarch64-linux --defsym GAP=1 %s \
# RUN:   -o %t.gap.o
# RUN: ld.lld %t.gap.o -o %t.gap.exe -q --entry=F
# RUN: not llvm-bolt %t.gap.exe -o %t.gap.bolt --lite=0 --skip-funcs=Far \
# RUN:   --align-functions=4 2>&1 | FileCheck %s --check-prefix=CHECK-ERROR

# CHECK-ERROR:      BOLT-ERROR: cannot relax branch in non-simple function N:
# CHECK-ERROR-SAME: no stub for Far is in range

  .text
  .globl F
  .type F, %function
F:
  tbz x0, #0, Far
  cbz x1, 1f
  ret
## The unresolved indirect branch makes the function non-simple.
1:
  br x4
  .size F, .-F

.ifdef GAP
  .globl Gap
  .type Gap, %function
Gap:
  ret
  .size Gap, .-Gap
.endif

  .globl Far
  .type Far, %function
Far:
  ret
  .size Far, .-Far

  .globl N
  .type N, %function
N:
  .rept 8191
    add x2, x2, #1
  .endr
  tbz x0, #0, Far
  .rept 8188
    add x2, x2, #1
  .endr
  cbz x3, 2f
  ret
2:
  br x4
  .size N, .-N

## Force relocation mode.
  .reloc 0, R_AARCH64_NONE
