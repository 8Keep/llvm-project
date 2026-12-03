## Check what BOLT assumes that code that is reached through a register does
## with x16, in a Mach-O executable where the new code is out of the reach of a
## branch. A branch from new code to code that stays in place goes through a
## stub that changes x16 there, so a function with such a branch is skipped if
## the code that it branches to can read the x16 that it is entered with. Where
## that code continues with a branch or a call through a register, BOLT does not
## know what follows. By default it assumes that what follows obeys the rules
## for calls, by which a linker may change x16 on any branch between functions.
## With --macho-indirect-targets-read-x16=branches it assumes that the code that
## a branch through a register goes to can read x16, and with =all the code that
## a call through a register goes to as well.
##
## The functions here pass a value in x16 in this way, as only an assembly
## source can. --skip-funcs makes BOLT skip the functions that they branch to.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# DEFINE: %{bolt} = llvm-bolt %t.exe -v=2 \
# DEFINE:   --skip-funcs=_consumer,_dispatch,_calls
# RUN: %{bolt} -o %t.bolt | FileCheck %s --check-prefix=NONE
# RUN: %{bolt} -o %t.none.bolt --macho-indirect-targets-read-x16=none \
# RUN:   | FileCheck %s --check-prefix=NONE
# RUN: cmp %t.bolt %t.none.bolt
# RUN: llvm-objdump -d --no-show-raw-insn %t.bolt \
# RUN:   | FileCheck %s --check-prefix=NONE-CODE
# RUN: %{bolt} -o %t.branches.bolt \
# RUN:   --macho-indirect-targets-read-x16=branches \
# RUN:   | FileCheck %s --check-prefix=BRANCHES
# RUN: %{bolt} -o %t.all.bolt --macho-indirect-targets-read-x16=all \
# RUN:   | FileCheck %s --check-prefix=ALL
# RUN: llvm-objdump -d --no-show-raw-insn %t.all.bolt \
# RUN:   | FileCheck %s --check-prefix=ALL-CODE
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.all.bolt %}

## The rules for calls: both functions are emitted, and their branches go
## through a stub that changes x16. The value does not get to _consumer.
# NONE-NOT: can read x16
# NONE:     BOLT-INFO: 3 out of 6 functions
# NONE-NOT: can read x16

# NONE-CODE:      Disassembly of section __BOLT,__text:
# NONE-CODE:      <_to_dispatch>:
# NONE-CODE-NEXT:   mov x16, #0x2a
# NONE-CODE-NEXT:   b 0x
# NONE-CODE-NEXT:   adrp x16, 0x
# NONE-CODE-NEXT:   add x16, x16, #0x
# NONE-CODE-NEXT:   br x16

# BRANCHES:     BOLT-INFO: code at 0x{{.*}} (_dispatch) can read the value that x16 has there
# BRANCHES:     BOLT-INFO: _to_dispatch is skipped: branch to code that can read x16
# BRANCHES-NOT: BOLT-INFO: _to_calls is skipped
# BRANCHES:     BOLT-INFO: 2 out of 6 functions

# ALL-DAG: BOLT-INFO: _to_dispatch is skipped: branch to code that can read x16
# ALL-DAG: BOLT-INFO: _to_calls is skipped: branch to code that can read x16
# ALL:     BOLT-INFO: 1 out of 6 functions

## The two functions keep their code, which the new code of _main calls.
# ALL-CODE:      <_to_dispatch>:
# ALL-CODE-NEXT:   mov x16, #0x2a
# ALL-CODE-NEXT:   b 0x{{.*}} <_dispatch>
# ALL-CODE:      <_to_calls>:
# ALL-CODE-NEXT:   mov x16, #0x2a
# ALL-CODE-NEXT:   b 0x{{.*}} <_calls>
# ALL-CODE:      Disassembly of section __BOLT,__text:
# ALL-CODE-NOT:  <_to_dispatch>:
# ALL-CODE-NOT:  <_to_calls>:
# ALL-CODE:      <_main>:

## With only this function selected, skipping it leaves no entry to redirect.
## This run writes a file without moving any code.
# RUN: %macho_bolt %t.exe -o %t.selected --funcs-no-regex=_to_dispatch \
# RUN:   -v=2 --macho-indirect-targets-read-x16=branches > %t.selected.log 2>&1
# RUN: FileCheck %s --check-prefix=SELECTED < %t.selected.log
# RUN: llvm-readobj --file-headers %t.selected | FileCheck %s --check-prefix=IMAGE
# SELECTED: _to_dispatch is skipped: branch to code that can read x16
# SELECTED: 0 functions were emitted, 0 of them are redirected from their original code{{$}}
# IMAGE: Format: Mach-O arm64

  .text

## x0 = the x16 that the function is entered with.
  .globl _consumer
  .p2align 2
_consumer:
  mov x0, x16
  ret

## Branches to _consumer through a register.
  .globl _dispatch
  .p2align 2
_dispatch:
  adrp x9, _consumer@PAGE
  add x9, x9, _consumer@PAGEOFF
  br x9

## Calls _consumer through a register.
  .globl _calls
  .p2align 2
_calls:
  stp x29, x30, [sp, #-16]!
  adrp x9, _consumer@PAGE
  add x9, x9, _consumer@PAGEOFF
  blr x9
  ldp x29, x30, [sp], #16
  ret

## Pass a value in x16 to the code that they branch to.
  .globl _to_dispatch
  .p2align 2
_to_dispatch:
  .cfi_startproc
  mov x16, #42
  b _dispatch
  .cfi_endproc

  .globl _to_calls
  .p2align 2
_to_calls:
  .cfi_startproc
  mov x16, #42
  b _calls
  .cfi_endproc

## Returns 0 if the value got to _consumer both times.
  .globl _main
  .p2align 2
_main:
  .cfi_startproc
  stp x20, x19, [sp, #-32]!
  stp x29, x30, [sp, #16]
  add x29, sp, #16
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  .cfi_offset w19, -24
  .cfi_offset w20, -32
  bl _to_dispatch
  cmp x0, #42
  cset w19, ne
  bl _to_calls
  cmp x0, #42
  cset w8, ne
  orr w0, w19, w8, lsl #1
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc

## Keeps the new code out of the reach of a branch.
  .zerofill __DATA,__bss,_space,0x12c00000,14
