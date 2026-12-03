## Check that a function keeps its name if it has a symbol and an entry of the
## unwind table but is not among the function starts of the file, as Apple's ld
## can leave out a function that initializes the static objects of a file. The
## test removes a function from the function starts of an image that LLD links.
## Options that name functions have to reach such a function, and its new code
## has its name.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.plain
# RUN: %python %S/Inputs/drop-function-start.py %t.plain %t.exe 1
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ codesign -f -s - %t.exe %}
# RUN: llvm-objdump --macho --function-starts %t.exe \
# RUN:   | FileCheck %s --check-prefix=STARTS --implicit-check-not={{^[0-9a-f]+$}}
# RUN: llvm-bolt %t.exe -o %t.bolt | FileCheck %s
# RUN: llvm-nm %t.bolt | FileCheck %s --check-prefix=NAMES
# RUN: llvm-bolt %t.exe -o %t.skip --skip-funcs=_unlisted -v=2 \
# RUN:   | FileCheck %s --check-prefix=SKIP
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ \
# RUN:   %t.exe && %t.bolt && %t.skip %}

## Two of the three functions are function starts.
# STARTS: {{^[0-9a-f]+$}}
# STARTS: {{^[0-9a-f]+$}}

# CHECK: BOLT-INFO: 3 out of 3 functions

## The original function and its new code.
# NAMES-NOT: __BOLT_FUNCat
# NAMES:     T _unlisted
# NAMES-NOT: __BOLT_FUNCat
# NAMES:     s _unlisted
# NAMES-NOT: __BOLT_FUNCat

# SKIP: BOLT-INFO: _unlisted is skipped: excluded
# SKIP: BOLT-INFO: 2 out of 3 functions

  .text
  .globl _main
  .p2align 2
_main:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  mov x0, #5
  bl _unlisted
  bl _listed
  cmp x0, #13
  cset w0, ne
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## x0 = x0 + 7. Its stack has another size than the stack of the functions
## next to it, so that the unwind table has an entry of its own for it.
  .globl _unlisted
  .p2align 2
_unlisted:
  .cfi_startproc
  sub sp, sp, #16
  .cfi_def_cfa_offset 16
  str x0, [sp]
  ldr x0, [sp]
  add x0, x0, #7
  add sp, sp, #16
  ret
  .cfi_endproc

  .globl _listed
  .p2align 2
_listed:
  .cfi_startproc
  add x0, x0, #1
  ret
  .cfi_endproc
