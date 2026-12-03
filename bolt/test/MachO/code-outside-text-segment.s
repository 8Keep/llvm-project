## Reject a code section if the program can write its segment or can
## make the segment writable. A second read-only code segment is valid.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld -segprot __CODE2 rx rx %t.o -o %t.exe
# RUN: llvm-objdump --macho --private-headers %t.exe \
# RUN:   | FileCheck %s --check-prefix=SEGMENT
# RUN: %macho_bolt %t.exe --print-sections -o /dev/null | FileCheck %s --check-prefix=READONLY
# SEGMENT:      segname __CODE2
# SEGMENT:      maxprot r-x
# SEGMENT-NEXT: initprot r-x
# SEGMENT:      sectname __text
# SEGMENT-NEXT: segname __CODE2
# SEGMENT:      attributes PURE_INSTRUCTIONS SOME_INSTRUCTIONS

# READONLY: BOLT-INFO: __CODE2,__text,

## The segment as the linker makes it, with the initial protections rwx, and
## with protections that the program can change to rwx. The same for __TEXT.
# RUN: rm -f %t.bolt
# RUN: %macho_lld %t.o -o %t.rw.exe
# RUN: not llvm-bolt %t.rw.exe -o %t.bolt 2>&1 \
# RUN:   | FileCheck %s --check-prefix=REJECTED -DSEGMENT=__CODE2
# RUN: %macho_lld -segprot __CODE2 rwx rwx %t.o -o %t.rwx.exe
# RUN: not llvm-bolt %t.rwx.exe -o %t.bolt 2>&1 \
# RUN:   | FileCheck %s --check-prefix=REJECTED -DSEGMENT=__CODE2
# RUN: %macho_lld -segprot __CODE2 rwx rx %t.o -o %t.max.exe
# RUN: not llvm-bolt %t.max.exe -o %t.bolt 2>&1 \
# RUN:   | FileCheck %s --check-prefix=REJECTED -DSEGMENT=__CODE2
# RUN: %macho_lld -segprot __CODE2 rx rx -segprot __TEXT rwx rx %t.o \
# RUN:   -o %t.text.exe
# RUN: not llvm-bolt %t.text.exe -o %t.bolt 2>&1 \
# RUN:   | FileCheck %s --check-prefix=REJECTED -DSEGMENT=__TEXT

# REJECTED:     BOLT-INFO: Target architecture: aarch64
# REJECTED:     {{^}}BOLT-ERROR: the code section [[SEGMENT]],__text is in a segment that the program can write, so its code in the file is not necessarily the code that runs
# REJECTED-NOT: BOLT-

# RUN: not ls %t.bolt

  .text
  .globl _callee
  .p2align 2
_callee:
  .cfi_startproc
  add w0, w0, #1
  ret
  .cfi_endproc

## x0 and x1 are bounds. Returns 0 if the address that the function returns
## to is between them, and 1 otherwise.
  .globl _returns_inside
  .p2align 2
_returns_inside:
  .cfi_startproc
  cmp x30, x0
  ccmp x30, x1, #2, hs
  cset w0, hs
  ret
  .cfi_endproc

  .globl _jumps
  .p2align 2
_jumps:
  .cfi_startproc
  b _other
  .cfi_endproc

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
  bl _other
  bl _jumps
  cmp w0, #2
  b.ne Lfailed
  bl _inside
  b Ldone
Lfailed:
  mov w0, #1
Ldone:
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## The linker does not write unwind information for code outside of __TEXT.
  .section __CODE2,__text,regular,pure_instructions
  .globl _other
  .p2align 2
_other:
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  bl _callee
  ldp x29, x30, [sp], #16
  ret

  .globl _inside
  .p2align 2
_inside:
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  adrp x0, "segment$start$__CODE2"@PAGE
  add x0, x0, "segment$start$__CODE2"@PAGEOFF
  adrp x1, "segment$end$__CODE2"@PAGE
  add x1, x1, "segment$end$__CODE2"@PAGEOFF
  bl _returns_inside
  ldp x29, x30, [sp], #16
  ret
