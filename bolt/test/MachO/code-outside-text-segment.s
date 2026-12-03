## Check what llvm-bolt does with code in a segment other than __TEXT. The
## functions of a code section of such a segment are skipped, with the
## protections of their segment, and they are read like the other functions that
## are skipped. _main and _jumps, which move, call and branch to _other and
## _inside at their addresses in the input. _other calls _callee through the
## entry that _callee has in the input. _inside returns 0 if it runs between the
## bounds that the linker gives the program for the segment. An image whose code
## the program can write is rejected: the code in the file is not necessarily
## the code that runs. The linker gives a segment that it does not know the
## protections rw-.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld -segprot __CODE2 rx rx %t.o -o %t.exe
# RUN: llvm-objdump --macho --private-headers %t.exe \
# RUN:   | FileCheck %s --check-prefix=SEGMENT
# RUN: llvm-bolt %t.exe -o %t.bolt -v=2 | FileCheck %s
# RUN: llvm-objdump -d --no-show-raw-insn %t.bolt \
# RUN:   | FileCheck %s --check-prefix=CODE
# RUN: llvm-objdump --macho --private-headers %t.bolt \
# RUN:   | FileCheck %s --check-prefix=SEGMENT
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

# SEGMENT:      segname __CODE2
# SEGMENT:      maxprot r-x
# SEGMENT-NEXT: initprot r-x
# SEGMENT:      sectname __text
# SEGMENT-NEXT: segname __CODE2
# SEGMENT:      attributes PURE_INSTRUCTIONS SOME_INSTRUCTIONS

# CHECK-DAG:  BOLT-INFO: _other is skipped: code outside the __TEXT segment
# CHECK-DAG:  BOLT-INFO: _inside is skipped: code outside the __TEXT segment
# CHECK:      BOLT-INFO: 4 out of 6 functions ({{.*}}% of the code) were optimized
# CHECK-NEXT: BOLT-INFO:   2 functions ({{.*}}% of the code) are skipped: code outside the __TEXT segment
# CHECK-NOT:  are skipped

# CODE:      <_callee>:
# CODE-NEXT:   b 0x{{.*}} <_callee>
# CODE:      <_main>:
# CODE-NEXT:   b 0x{{.*}} <_main>
# CODE:      [[#%x,OTHER:]] <_other>:
# CODE-NEXT:   stp x29, x30, [sp, #-0x10]!
# CODE-NEXT:   mov x29, sp
# CODE-NEXT:   bl 0x{{.*}} <_callee>
# CODE:      [[#%x,INSIDE:]] <_inside>:
# CODE-NEXT:   stp x29, x30, [sp, #-0x10]!
# CODE:      <_jumps>:
# CODE-NEXT:   b 0x[[#OTHER]] <_other>
# CODE:      <_main>:
# CODE-NEXT:   stp x29, x30, [sp, #-0x10]!
# CODE:        bl 0x[[#OTHER]] <_other>
# CODE:        bl 0x[[#INSIDE]] <_inside>

## A segment that the program cannot execute: its functions are skipped as well.
# RUN: %macho_lld -segprot __CODE2 r r %t.o -o %t.r.exe
# RUN: llvm-bolt %t.r.exe -o %t.r.bolt -v=2 | FileCheck %s

## A function of the other segment can be the function that writes the
## profile, like a function of __TEXT that is skipped: its first
## instruction becomes a branch to the code that writes the profile.
# RUN: %if bolt-runtime-darwin-arm64 %{ %macho_bolt %t.exe -o %t.dump.bolt \
# RUN:   -instrument --instrumentation-file=%t.fdata -v=2 \
# RUN:   --instrumentation-dump-function=_other \
# RUN:   | FileCheck %s --check-prefix=DUMP %}
# RUN: %if bolt-runtime-darwin-arm64 %{ llvm-objdump -d --no-show-raw-insn \
# RUN:   %t.dump.bolt | FileCheck %s --check-prefix=DUMP-CODE %}

# DUMP-DAG: BOLT-INFO: _other is skipped: replaced by the requested profile dump function
# DUMP-DAG: BOLT-INFO: _inside is skipped: code outside the __TEXT segment
# DUMP:     BOLT-INFO: Mach-O manual dump function _other at 0x{{[0-9a-f]+}} redirects directly

# DUMP-CODE:      <_other>:
# DUMP-CODE-NEXT:   b 0x{{.*}} <__bolt_instr_dump_hook>
# DUMP-CODE-NEXT:   mov x29, sp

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

## An executable that starts in the other segment.
# RUN: %macho_lld -segprot __CODE2 rx rx -e _other %t.o -o %t.entry.exe
# RUN: not llvm-bolt %t.entry.exe -o %t.bolt 2>&1 \
# RUN:   | FileCheck %s --check-prefix=ENTRY
# RUN: not ls %t.bolt

# ENTRY: LC_MAIN entryoff is not in __TEXT contents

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
