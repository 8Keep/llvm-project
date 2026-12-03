## Check that BOLT follows the code that a linker inserts for a call that does
## not reach its target when it looks for calls that do not return. ld64.lld
## puts such code after a function and does not list it as a function, so that
## the call goes to an address inside another function. The control flow graph
## of the caller has no successor after a call that does not return.

# REQUIRES: bolt-runtime-darwin-arm64
# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: %macho_bolt %t.exe -instrument -o %t.instr \
# RUN:   --instrumentation-file=%t.fdata --print-finalized \
# RUN:   --print-only=_caller | FileCheck %s
# DEFINE: %{profile} = env LC_ALL=C sort %t.fdata | FileCheck %s \
# DEFINE:   --check-prefix=PROFILE --implicit-check-not="_caller 14 "
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ \
# RUN:   rm -f %t.fdata && %t.exe && %t.instr && %{profile} %}

## The block with the call to _returns continues with the next one. The block
## with the call that goes to _fail through the thunk has no successor.
# CHECK:      Binary Function "_caller" after finalize-functions
# CHECK:      bl _returns
# CHECK-NEXT: Successors: .Ltmp0
# CHECK:      bl FUNCat
# CHECK-NOT:  Successors
# CHECK:      {{^}}.Ltmp1 (

## The run takes both branches around the calls. Its profile has the two
## branches and no count from or to the block with the call that does not
## return, which is at 0x14 in _caller.
# PROFILE: {{^}}1 _caller 10 1 _caller 18 0 1{{$}}
# PROFILE: {{^}}1 _caller 8 1 _caller 10 0 1{{$}}
# PROFILE: {{^}}1 _main c 1 _caller 0 0 1{{$}}

  .text

  .globl _returns
  .p2align 2
_returns:
  .cfi_startproc
  add x0, x0, #1
  ret
  .cfi_endproc

## The code of a thunk follows the function. It has no symbol.
  .globl _filler
  .p2align 2
_filler:
  .cfi_startproc
  ret
Lthunk:
  adrp x16, _fail@PAGE
  add x16, x16, _fail@PAGEOFF
  br x16
  .cfi_endproc

  .globl _fail
  .p2align 2
_fail:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  brk #0x1
  .cfi_endproc

## Returns x0 + 2 if x0 is not 0.
  .globl _caller
  .p2align 2
_caller:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  cbnz x0, Lcontinue
  bl _returns
Lcontinue:
  cbnz x0, Ldone
  bl Lthunk
Ldone:
  add x0, x0, #2
  ldp x29, x30, [sp], #16
  ret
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
  mov x0, #5
  bl _caller
  cmp x0, #7
  cset w0, ne
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc
