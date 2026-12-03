## Check which functions of a Mach-O executable BOLT emits if they have no
## unwind information, like the functions of code that is compiled without
## unwind tables. Nothing in the file says that a symbol in a code section is
## a function and not data that the program reads.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: llvm-bolt %t.exe -o %t.bolt | FileCheck %s
# RUN: llvm-objdump -d --no-show-raw-insn %t.bolt \
# RUN:   | FileCheck %s --check-prefix=CODE
# RUN: llvm-objdump --macho --unwind-info %t.bolt \
# RUN:   | FileCheck %s --check-prefix=UNWIND
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

## By default, a function without unwind information is emitted if code that
## is known to be code calls it: a function with unwind information, or a
## function that such a function calls.
# CHECK:     BOLT-INFO: 5 out of 12 functions ({{.*}}% of the code) were optimized
# CHECK-DAG: BOLT-INFO:   4 functions ({{.*}}% of the code) are skipped: no unwind information and no call to it
# CHECK-DAG: BOLT-INFO:   1 functions ({{.*}}% of the code) are skipped: a load of its first instruction
# CHECK-DAG: BOLT-INFO:   1 functions ({{.*}}% of the code) are skipped: no unwind information and bytes that are not instructions
# CHECK-DAG: BOLT-INFO:   1 functions ({{.*}}% of the code) are skipped: no instruction that ends the function
# CHECK:     BOLT-INFO: functions without unwind information are skipped unless they are the entry point of the program or are called directly, from a function that is not skipped when BOLT examines the calls or from a function found this way.

# CODE:      <_called>:
# CODE-NEXT:   b 0x{{.*}} <_called>
# CODE:      <_pointed>:
# CODE-NEXT:   mov w0, #0x2
# CODE:      <_register>:
# CODE-NEXT:   mov w0, #0x3
# CODE:      <_callback>:
# CODE-NEXT:   mov w0, #0x4
# CODE:      <_table>:
# CODE-NEXT:   mov w0, #0x1
# CODE:      <_numbers>:
# CODE-NEXT:   udf #0x7
# CODE:      <_words>:
# CODE-NEXT:   nop
# CODE:      <_falls_through>:
# CODE-NEXT:   add w0, w0, #0x1
# CODE:      <_tail>:
# CODE-NEXT:   b 0x{{.*}} <_tail>
# CODE:      <_finish>:
# CODE-NEXT:   b 0x{{.*}} <_finish>
## The new code of a function that ends with a call continues with what
## follows the function in the input, in case the call returns.
# CODE:      Disassembly of section __BOLT,__text:
# CODE:      <_finish>:
# CODE-NEXT:   mov w0, #0x0
# CODE-NEXT:   bl 0x
# CODE-NEXT:   b 0x{{.*}} <_apply>

## The new code of a function without unwind information has none either:
## the entries of the table for new code are those of the two functions
## that have unwind information, which follow the new code of the other
## functions.
# UNWIND:      Second level indices:
# UNWIND:        [0]: function offset=0x{{.*}}, encoding[{{.*}}]=0x00000000
# UNWIND-NEXT:   [1]: function offset=0x{{.*}}, encoding[{{.*}}]=0x04000000
# UNWIND-NEXT:   [2]: function offset=0x{{.*}}, encoding[{{.*}}]=0x04000001
# UNWIND-NEXT:   [3]: function offset=0x{{.*}}, encoding[{{.*}}]=0x00000000
# UNWIND-NEXT:   [4]: function offset=0x{{.*}}, encoding[{{.*}}]=0x04000000
# UNWIND-NEXT:   [5]: function offset=0x{{.*}}, encoding[{{.*}}]=0x04000001
# UNWIND-NOT:    function offset

## The help text of the default value names the callers that count: the
## functions that are not skipped when the calls are examined, not every
## function that has unwind information and not only the ones that BOLT
## emits in the end.
# RUN: llvm-bolt --help | FileCheck %s --check-prefix=HELP

# HELP:      --macho-no-unwind-functions=<value>
# HELP-NEXT: =none
# HELP-NEXT: =called {{.*}}- the entry point of the program and functions that are called directly, from a function that is not skipped when BOLT examines the calls or from a function found this way. A later check can still skip the caller{{$}}
# HELP-NEXT: =all

## Only the functions that have unwind information.
# RUN: llvm-bolt %t.exe -o %t.none.bolt --macho-no-unwind-functions=none \
# RUN:   | FileCheck %s --check-prefix=NONE
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.none.bolt %}

# NONE:     BOLT-INFO: 2 out of 12 functions ({{.*}}% of the code) were optimized
# NONE-DAG: BOLT-INFO:   9 functions ({{.*}}% of the code) are skipped: no unwind information
# NONE-DAG: BOLT-INFO:   1 functions ({{.*}}% of the code) are skipped: a load of its first instruction

## Every symbol of a code section is a function: the user says that the code
## sections of the input have no data that the program reads. This is not true
## for this input: _words is treated as a function. Whether BOLT sees that the
## program reads something, as it does for _table, depends on how it is read.
# RUN: llvm-bolt %t.exe -o %t.all.bolt --macho-no-unwind-functions=all \
# RUN:   | FileCheck %s --check-prefix=ALL
# RUN: llvm-objdump -d --no-show-raw-insn %t.all.bolt \
# RUN:   | FileCheck %s --check-prefix=ALL-CODE

# ALL:     BOLT-INFO: 9 out of 12 functions ({{.*}}% of the code) were optimized
# ALL-DAG: BOLT-INFO:   1 functions ({{.*}}% of the code) are skipped: a load of its first instruction
# ALL-DAG: BOLT-INFO:   1 functions ({{.*}}% of the code) are skipped: no unwind information and bytes that are not instructions
# ALL-NOT: BOLT-INFO: functions without unwind information are skipped unless

# ALL-CODE:      <_pointed>:
# ALL-CODE-NEXT:   b 0x{{.*}} <_pointed>
# ALL-CODE:      <_callback>:
# ALL-CODE-NEXT:   b 0x{{.*}} <_callback>
# ALL-CODE:      <_table>:
# ALL-CODE-NEXT:   mov w0, #0x1
# ALL-CODE:      <_words>:
# ALL-CODE-NEXT:   b 0x{{.*}} <_words>

  .text

  .p2align 2
_called:
  mov w0, #1
  ret

## Entered through a pointer in data.
  .p2align 2
_pointed:
  mov w0, #2
  ret

## Called at an address that the code computes.
  .p2align 2
_register:
  mov w0, #3
  ret

## Its address is an argument of a call. So is the address of data that the
## callee reads.
  .p2align 2
_callback:
  mov w0, #4
  ret

## Data that is made of the encodings of mov w0, #1 and ret, with a pointer to
## it in data. The code reads its second word.
  .p2align 2
_table:
  .long 0x52800020
  .long 0xd65f03c0

## Data that the code reads through a pointer in data.
  .p2align 2
_numbers:
  .long 7
  .long 0xd65f03c0

## Data that is made of the encodings of nop and ret, which the code reads
## through a pointer in data.
  .p2align 2
_words:
  .long 0xd503201f
  .long 0xd65f03c0

## Continues with the code of the next function.
  .p2align 2
_falls_through:
  add w0, w0, #1

  .p2align 2
_tail:
  add w0, w0, #10
  ret

## Ends with the call to a function that does not return.
  .p2align 2
_finish:
  mov w0, #0
  bl _exit

  .p2align 2
_apply:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  blr x0
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## Return 0 if every function returned what it returns in the input.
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
  mov w19, #1
  bl _called
  cmp w0, #1
  b.ne Lexit
  mov w19, #2
  adrp x8, _pointer@PAGE
  ldr x8, [x8, _pointer@PAGEOFF]
  blr x8
  cmp w0, #2
  b.ne Lexit
  mov w19, #3
  adrp x8, _register@PAGE
  add x8, x8, _register@PAGEOFF
  blr x8
  cmp w0, #3
  b.ne Lexit
  mov w19, #8
  adrp x0, _callback@PAGE
  add x0, x0, _callback@PAGEOFF
  bl _apply
  cmp w0, #4
  b.ne Lexit
  mov w19, #4
  adrp x8, _table@PAGE
  add x8, x8, _table@PAGEOFF
  mov w9, #1
  ldr w0, [x8, x9, lsl #2]
  mov w8, #0x03c0
  movk w8, #0xd65f, lsl #16
  cmp w0, w8
  b.ne Lexit
  mov w19, #5
  adrp x8, _numbers_pointer@PAGE
  ldr x8, [x8, _numbers_pointer@PAGEOFF]
  ldr w0, [x8]
  cmp w0, #7
  b.ne Lexit
  mov w19, #9
  adrp x8, _words_pointer@PAGE
  ldr x8, [x8, _words_pointer@PAGEOFF]
  ldr w0, [x8]
  mov w8, #0x201f
  movk w8, #0xd503, lsl #16
  cmp w0, w8
  b.ne Lexit
  mov w19, #6
  mov w0, #0
  bl _falls_through
  cmp w0, #11
  b.ne Lexit
  mov w19, #7
  mov w0, #0
  bl _tail
  cmp w0, #10
  b.ne Lexit
  bl _finish
Lexit:
  mov w0, w19
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc

  .data
  .p2align 3
_pointer:
  .quad _pointed
_table_pointer:
  .quad _table
_numbers_pointer:
  .quad _numbers
_words_pointer:
  .quad _words

.subsections_via_symbols
