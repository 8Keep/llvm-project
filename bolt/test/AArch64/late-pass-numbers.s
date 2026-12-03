## The standard pipeline has a slot for a pass of a rewriter after the
## final assignment of sections. Check that the slot takes no number when
## no rewriter fills it: in the names of the files of --dump-dot-all, the
## number of the pass after the slot follows the number of the pass before
## it.

# RUN: %clang %cflags %s -o %t.exe -nostdlib -Wl,-q
# RUN: rm -rf %t.dir && mkdir %t.dir && cd %t.dir
# RUN: llvm-bolt %t.exe -o %t.bolt --dump-dot-all > /dev/null
# RUN: ls %t.dir | grep -E 'assign-sections|aarch64-relaxation' \
# RUN:   | sort -t- -k2,2n | FileCheck %s

## The files of three passes, in the order of their numbers. Sections are
## assigned twice. The place is after the second time.
# CHECK:      _start-[[#%u,FIRST:]]_assign-sections.dot
# CHECK-NEXT: _start-[[#%u,LAST:]]_assign-sections.dot
# CHECK-NEXT: _start-[[#LAST+1]]_aarch64-relaxation.dot

  .text
  .globl _start
  .type _start, %function
_start:
  cbz x0, 1f
  add x0, x0, #1
1:
  ret
  .size _start, .-_start
