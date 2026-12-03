## Check what llvm-bolt does with a function of an instrumented arm64 Mach-O
## executable that other code enters after its first instruction. A profile
## counts what the new code does. Code that stays in place is not counted, and
## neither is the input code of a function that has new code when other code
## enters it after its first instruction: the branch to the new code is at the
## first instruction. llvm-bolt does not check such entries for the completeness
## of the profile, and it reports no incomplete profile.
##
## _old is skipped: the data has a pointer to its second instruction. _main
## calls _old, which calls the second instruction of _leaf; then _main calls the
## second instruction of _leaf itself, and then _leaf. The second instruction of
## _leaf runs three times. Two of them are the calls from _main, which go to the
## new code, where the counter is; the call from _old runs the code of the
## input. The instrumented program does what the input does.

# REQUIRES: bolt-runtime-darwin-arm64
# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: %macho_bolt %t.exe -o %t.out -instrument \
# RUN:   --instrumentation-file=%t.fdata > %t.log 2>&1
# RUN: FileCheck %s --implicit-check-not=incomplete \
# RUN:   --implicit-check-not=BOLT-ERROR < %t.log
# CHECK: BOLT-INFO: 2 out of 3 functions ({{.*}}) were optimized
# CHECK: BOLT-INFO:   1 functions ({{.*}}) are skipped: pointer in data to an address inside the function
# CHECK: BOLT-INFO: entry redirects: 2 direct, 0 via branch islands, 0 not redirected

## The code of the input of _leaf after its first instruction is as it was,
## without a counter, and _old calls it.
# RUN: llvm-objdump -d --no-show-raw-insn %t.out | FileCheck %s --check-prefix=CODE
# CODE:      {{0*}}[[#%x,LEAF:]] <_leaf>:
# CODE-NEXT: b 0x[[#%x,NEW:]]
# CODE-NEXT: add w0, w0, #0x2
# CODE-NEXT: ret
# CODE:      <_old>:
# CODE:      bl 0x[[#LEAF+4]]
## The new code of _main calls _old, and the new code of _leaf twice.
# CODE:      {{0*}}[[#NEW]] <_leaf>:
# CODE:      <_main>:
# CODE:      bl 0x[[#LEAF+12]] <_old>
# CODE-NEXT: bl 0x[[#NEW+4]] <_leaf+0x4>
# CODE-NEXT: bl 0x[[#NEW]] <_leaf>

## Both programs end with the status 0. The profile has the count 2 for the
## second instruction of _leaf and the three calls from _main, and no count
## of _old, which has no counters. For the call to the second instruction of
## _leaf the profile names the start of _leaf; the check accepts both.
# DEFINE: %{profile} = env LC_ALL=C sort %t.fdata | FileCheck %s \
# DEFINE:   --check-prefix=PROFILE --implicit-check-not="{{^}}1 _old "
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ \
# RUN:   rm -f %t.fdata && %t.exe && %t.out && %{profile} %}
# PROFILE: {{^}}0 [unknown] 0 1 _leaf 4 0 2{{$}}
# PROFILE: {{^}}1 _main 10 1 _leaf {{[04]}} 0 1{{$}}
# PROFILE: {{^}}1 _main 14 1 _leaf 0 0 1{{$}}
# PROFILE: {{^}}1 _main c 1 _old 0 0 1{{$}}

  .text
  .globl _leaf
  .p2align 2
_leaf:
  .cfi_startproc
  add w0, w0, #1
  add w0, w0, #2
  ret
  .cfi_endproc

  .globl _old
  .p2align 2
_old:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w29, -16
  .cfi_offset w30, -8
  bl _leaf + 4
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
  .cfi_offset w29, -16
  .cfi_offset w30, -8
  mov w0, #0
  bl _old
  bl _leaf + 4
  bl _leaf
  sub w0, w0, #7
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

  .data
  .p2align 3
  .quad _old + 4

.subsections_via_symbols
