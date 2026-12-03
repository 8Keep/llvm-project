## Check what BOLT does with a symbol of a Mach-O executable whose name
## starts with .L. The assemblers for other object formats keep such a label
## to themselves. The one for Mach-O does that with a name that starts with
## L, and gives this one a symbol: it is an address inside a function, and
## no function of its own. The linker starts a new entry of the unwind table
## at the symbol, so the function is skipped.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: llvm-nm %t.exe | FileCheck %s --check-prefix=SYMBOLS
# RUN: llvm-bolt %t.exe -o %t.bolt -v=2 | FileCheck %s
# RUN: llvm-objdump -d --no-show-raw-insn %t.bolt \
# RUN:   | FileCheck %s --check-prefix=CODE
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

# SYMBOLS: t .Lzero

# CHECK: BOLT-INFO: _select is skipped: several unwind entries
# CHECK: BOLT-INFO: 1 out of 2 functions ({{.*}}% of the code) were optimized

## The code that stays in place is not changed.
# CODE:      <_select>:
# CODE-NEXT:   cbz w0, 0x
# CODE-NEXT:   mov w0, #0x1
# CODE-NEXT:   ret
# CODE:      <.Lzero>:
# CODE-NEXT:   mov w0, #0x7
# CODE-NEXT:   ret

  .text
  .globl _select
  .p2align 2
_select:
  .cfi_startproc
  cbz w0, .Lzero
  mov w0, #1
  ret
.Lzero:
  mov w0, #7
  ret
  .cfi_endproc

## Return 0 if _select returned what it returns in the input.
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
  bl _select
  sub w0, w0, #7
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc
