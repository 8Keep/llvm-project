## Check that the slot for a pass of a rewriter after the final assignment of
## sections takes no pass number for an ELF input. The names of the dump files
## show the numbers of the passes on either side of the slot.
# RUN: llvm-mc -triple=aarch64 -filetype=obj %s -o %t.o
# RUN: ld.lld --emit-relocs %t.o -o %t.exe
# RUN: rm -rf %t.dir && mkdir %t.dir
# RUN: cd %t.dir && llvm-bolt %t.exe --dump-dot-all --print-only=_start --no-threads -o %t.out > %t.log
# RUN: ls -1 %t.dir | FileCheck %s --match-full-lines

# CHECK: _start-38_assign-sections.dot
# CHECK-NEXT: _start-39_aligner.dot
# CHECK-NEXT: _start-40_reorder-data.dot
# CHECK-NEXT: _start-41_patch-entries.dot
# CHECK-NEXT: _start-42_assign-sections.dot
# CHECK-NEXT: _start-43_aarch64-relaxation.dot
# CHECK-NEXT: _start-44_long-jmp.dot
# CHECK-NEXT: _start-45_pointer-auth-cfi-fixup.dot
# CHECK-NEXT: _start-46_finalize-functions.dot
# CHECK-NEXT: _start-49_retpoline-insertion.dot
# CHECK-NEXT: _start-50_inst-lowering.dot
# CHECK-NEXT: _start-51_lower-annotations.dot
# CHECK-NEXT: _start-52_clean-mc-state.dot

.text
.globl _start
.type _start, %function
_start:
  bl f
  ret
.size _start, .-_start
.globl f
.type f, %function
f:
  ret
.size f, .-f
