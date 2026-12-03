## Check what BOLT treats as evidence that a symbol without unwind information
## in a code section of a Mach-O executable is a function and not data. By
## default it is a call or a tail call from code that is known to be code:
## from the entry point, from a function with unwind information, or from a
## function that is known this way, in code that execution can reach from the
## entry of the function. Bytes that have the encoding of a branch and an
## address that the code computes are not evidence, and a call to an address
## inside a symbol is none for the bytes at the start of the symbol.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: llvm-objdump --macho --unwind-info %t.exe \
# RUN:   | FileCheck %s --check-prefix=TABLE
# RUN: llvm-bolt %t.exe -o %t.bolt -v=2 | FileCheck %s
# RUN: llvm-objdump -d --no-show-raw-insn %t.bolt \
# RUN:   | FileCheck %s --check-prefix=CODE
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

## The last symbol of the code section, the entry point, has no unwind
## information. The linker ends the last page of the unwind table of such an
## image with an entry without an encoding, at the address where the range of
## the table ends.
# TABLE: [1]: function offset=[[END:0x[0-9a-f]+]], 2nd level page offset=0x00000000
# TABLE: function offset=[[END]], encoding[{{[0-9]+}}]=0x00000000

# CHECK-DAG: BOLT-INFO: _unreached{{.*}} is skipped: no unwind information and no call to it
# CHECK-DAG: BOLT-INFO: _only_from_unreached{{.*}} is skipped: no unwind information and no call to it
# CHECK-DAG: BOLT-INFO: _after_branch{{.*}} is skipped: no unwind information and no call to it
# CHECK-DAG: BOLT-INFO: _entered_inside{{.*}} is skipped: no unwind information and no call to it
# CHECK-DAG: BOLT-INFO: _only_from_start{{.*}} is skipped: no unwind information and no call to it
# CHECK-DAG: BOLT-INFO: _constant{{.*}} is skipped: no unwind information and no call to it
# CHECK-DAG: BOLT-INFO: _patterns{{.*}} is skipped: no unwind information and no call to it
# CHECK-DAG: BOLT-INFO: _marked_constant{{.*}} is skipped: data in code
# CHECK-DAG: BOLT-INFO: _marked_patterns{{.*}} is skipped: no unwind information and no call to it
# CHECK-DAG: BOLT-INFO: _never_entered{{.*}} is skipped: no unwind information and no call to it
# CHECK:     BOLT-INFO: 8 out of 19 functions ({{.*}}% of the code) were optimized

## The entry point and what it calls, directly or not.
# CODE:      <_from_unwind>:
# CODE-NEXT:   b 0x{{.*}} <_from_unwind>
# CODE:      <_first>:
# CODE-NEXT:   b 0x{{.*}} <_first>
# CODE:      <_second>:
# CODE-NEXT:   b 0x{{.*}} <_second>
# CODE:      <_third>:
# CODE-NEXT:   b 0x{{.*}} <_third>
## The data is not changed.
# CODE:      <_patterns>:
# CODE-NEXT:   nop
# CODE:      <_marked_patterns>:
# CODE-NEXT:   nop
# CODE:      <_never_entered>:
# CODE-NEXT:   nop
# CODE:      <_main>:
# CODE-NEXT:   b 0x{{.*}} <_main>

## Only the functions that have unwind information.
# RUN: llvm-bolt %t.exe -o %t.none.bolt --macho-no-unwind-functions=none \
# RUN:   | FileCheck %s --check-prefix=NONE
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.none.bolt %}

# NONE: BOLT-INFO: 3 out of 19 functions ({{.*}}% of the code) were optimized
# NONE: BOLT-INFO:   15 functions ({{.*}}% of the code) are skipped: no unwind information

## Every symbol of a code section is a function, by the word of the user. It
## is not true for this input: the data is treated as functions.
# RUN: llvm-bolt %t.exe -o %t.all.bolt --macho-no-unwind-functions=all \
# RUN:   | FileCheck %s --check-prefix=ALL
# RUN: llvm-objdump -d --no-show-raw-insn %t.all.bolt \
# RUN:   | FileCheck %s --check-prefix=ALL-CODE

# ALL:     BOLT-INFO: 17 out of 19 functions ({{.*}}% of the code) were optimized
# ALL-NOT: no call to it

# ALL-CODE: <_patterns>:
# ALL-CODE-NEXT: b 0x{{.*}} <_patterns>

  .text

## A function with unwind information calls it.
  .p2align 2
_from_unwind:
  mov w0, #5
  ret

  .p2align 2
_has_unwind:
  .cfi_startproc
  b _from_unwind
  .cfi_endproc

## The entry point calls _first, which calls _second, which continues with
## _third.
  .p2align 2
_first:
  mov x9, x30
  bl _second
  mov x30, x9
  ret

  .p2align 2
_second:
  mov w0, #1
  b _third

  .p2align 2
_third:
  add w0, w0, #2
  ret

## Nothing calls _unreached, so its call to _only_from_unreached is not known
## to be code.
  .p2align 2
_unreached:
  b _only_from_unreached

  .p2align 2
_only_from_unreached:
  mov w0, #6
  ret

## The call in this function is not executed: it follows a branch and nothing
## branches to it.
  .p2align 2
_skips_call:
  .cfi_startproc
  mov w0, #7
  b Lskip
  bl _after_branch
Lskip:
  ret
  .cfi_endproc

  .p2align 2
_after_branch:
  mov w0, #8
  ret

## A call to an address inside a symbol shows that what follows that address
## is code. It does not show that the symbol is a function: what its first
## bytes call is not known to be code.
  .p2align 2
_entered_inside:
  b _only_from_start
  mov w0, #4
  ret

  .p2align 2
_only_from_start:
  mov w0, #10
  ret

## A number that has the encoding of a branch to the address that follows
## it, which is the address of data that has the encodings of nop and ret. The
## program reads that data through the argument of a function.
  .p2align 2
_constant:
  .long 0x14000001
_patterns:
Lpatterns:
  .long 0xd503201f
  .long 0xd65f03c0

## The same, with the number described as data for the linker.
  .p2align 2
_marked_constant:
  .data_region
  .long 0x94000001
  .end_data_region
_marked_patterns:
Lmarked_patterns:
  .long 0xd503201f
  .long 0xd65f03c0

## The register no longer has the address of _never_entered when
## the branch uses it.
  .p2align 2
_returns:
  .cfi_startproc
  adr x8, Lnever_entered
  mov x8, x30
  br x8
  .cfi_endproc

  .p2align 2
_never_entered:
Lnever_entered:
  .long 0xd503201f
  .long 0xd65f03c0

  .p2align 2
_read_word:
  .cfi_startproc
  ldr w0, [x0]
  ret
  .cfi_endproc

## Call a function and compare its result with a number.
.macro CHECK
  add w19, w19, #1
  bl $0
  mov w8, #$1
  movk w8, #$2, lsl #16
  cmp w0, w8
  b.ne Lexit
.endm

## Return 0 if every function returned what it returns in the input, else the
## number of the first call that did not. The entry point has no unwind
## information either.
  .globl _main
  .p2align 2
_main:
  stp x20, x19, [sp, #-32]!
  stp x29, x30, [sp, #16]
  add x29, sp, #16
  mov w19, #0
  CHECK _has_unwind, 5, 0
  CHECK _first, 3, 0
  CHECK _skips_call, 7, 0
  CHECK _entered_inside+4, 4, 0
  mov w0, #9
  CHECK _returns, 9, 0
  adr x0, Lpatterns
  CHECK _read_word, 0x201f, 0xd503
  adr x0, Lmarked_patterns
  CHECK _read_word, 0x201f, 0xd503
  adr x0, Lnever_entered
  CHECK _read_word, 0x201f, 0xd503
  mov w19, #0
Lexit:
  mov w0, w19
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
