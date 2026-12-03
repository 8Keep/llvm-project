## Check that BOLT writes the exception table of new code only for functions
## whose personality routine reads the format that BOLT writes. Four imported
## routines are known by their names: those of C++, Objective-C, C and Rust.
## For every other routine, one that the image defines, like that of a Rust
## program, or an import with another name, BOLT assumes that it reads that
## format if every table that uses it has the call sites of that format and
## one of them has a landing pad. Otherwise a function with such a routine and
## a table is skipped.
## The unwind table can name three personality routines: the function of a
## fourth one is skipped too.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %clang %macho_cflags -O2 -x c++ -c \
# RUN:   %S/Inputs/personality-format-main.cpp -o %t.main.o
# RUN: %macho_lld -lc++abi %S/Inputs/unwind.tbd %t.o %t.main.o \
# RUN:   -o %t.exe
# RUN: llvm-bolt %t.exe -o %t.bolt -v=2 | FileCheck %s
# RUN: llvm-objdump -d --no-show-raw-insn %t.bolt \
# RUN:   | FileCheck %s --check-prefix=CODE
# RUN: llvm-objdump --macho --unwind-info %t.bolt \
# RUN:   | FileCheck %s --check-prefix=UNWIND
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe | FileCheck %s --check-prefix=OUTPUT %}
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.bolt | FileCheck %s --check-prefix=OUTPUT %}

# CHECK: BOLT-INFO: _own_format{{.*}} is skipped: exception table for an unknown personality routine
# CHECK: BOLT-INFO: _fourth{{.*}} is skipped: too many personality routines
# CHECK: BOLT-INFO: 8 out of 10 functions ({{.*}}% of the code) were optimized
# CHECK: BOLT-INFO:   1 functions ({{.*}}% of the code) are skipped: exception table for an unknown personality routine
# CHECK: BOLT-INFO:   1 functions ({{.*}}% of the code) are skipped: too many personality routines

# CODE:      <_own_format>:
# CODE-NEXT:   stp x29, x30, [sp, #-0x10]!
# CODE:      <_local_rust>:
# CODE-NEXT:   b 0x{{.*}} <_local_rust>
# CODE:      <_cxx>:
# CODE-NEXT:   b 0x{{.*}} <_cxx>
# CODE:      <_no_table>:
# CODE-NEXT:   b 0x{{.*}} <_no_table>
# CODE:      <_fourth>:
# CODE-NEXT:   stp x29, x30, [sp, #-0x10]!

## The exception tables of the input that the unwind table has (those of
## _cxx and main), followed by those of the new code of _local_rust, _cxx
## and main.
# UNWIND:      LSDA descriptors:
# UNWIND-NEXT:   [0]: function offset
# UNWIND-NEXT:   [1]: function offset
# UNWIND-NEXT:   [2]: function offset
# UNWIND-NEXT:   [3]: function offset
# UNWIND-NEXT:   [4]: function offset
# UNWIND-NEXT: Second level indices:
## The new code of _local_rust has a frame, an exception table and the second
## personality routine of the unwind table; the new code of _no_table has a
## frame and the third.
# UNWIND:        function offset=0x{{.*}}, encoding[{{.*}}]=0x64000000
# UNWIND:        function offset=0x{{.*}}, encoding[{{.*}}]=0x34000000

## The personality routine of the program reads the word of its table and is
## called for the two functions that have no table.
# OUTPUT: caught=5 calls=3 word=0x12345678

  .text

.macro BODY
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  bl _thrower
  ldp x29, x30, [sp], #16
  ret
.endm

## A routine of the image that passes its arguments on to the routine of C++.
## Its only table has a landing pad.
  .globl _rust_eh_personality
  .p2align 2
_rust_eh_personality:
  .cfi_startproc
  b ___gxx_personality_v0
  .cfi_endproc

## The table is the four bytes of a table without call sites in the format of
## C++, followed by a word that only the personality routine of the program
## reads. No table of this routine has a landing pad.
  .globl _own_format
  .p2align 2
_own_format:
  .cfi_startproc
  .cfi_personality 155, _personality
  .cfi_lsda 16, GCC_except_table0
  BODY
  .cfi_endproc

## The landing pad lets the exception pass.
  .globl _local_rust
  .p2align 2
_local_rust:
  .cfi_startproc
  .cfi_personality 155, _rust_eh_personality
  .cfi_lsda 16, GCC_except_table1
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
Lcall:
  bl _thrower
Lcall_end:
  ldp x29, x30, [sp], #16
  ret
Lpad:
  bl __Unwind_Resume
Lpad_end:
  .cfi_endproc

  .globl _cxx
  .p2align 2
_cxx:
  .cfi_startproc
  .cfi_personality 155, ___gxx_personality_v0
  .cfi_lsda 16, GCC_except_table2
  BODY
  .cfi_endproc

## A personality routine of the program and no table: nothing for BOLT to
## write.
  .globl _no_table
  .p2align 2
_no_table:
  .cfi_startproc
  .cfi_personality 155, _personality
  BODY
  .cfi_endproc

## A second routine of the program, which passes its arguments on to the
## first one.
  .globl _other_personality
  .p2align 2
_other_personality:
  .cfi_startproc
  b _personality
  .cfi_endproc

## The new code of the functions above names three personality routines. This
## function has a fourth one.
  .globl _fourth
  .p2align 2
_fourth:
  .cfi_startproc
  .cfi_personality 155, _other_personality
  BODY
  .cfi_endproc

  .section __TEXT,__gcc_except_tab
  .p2align 2
GCC_except_table0:
  .byte 0xff, 0xff, 1, 0
  .long 0x12345678
## A call site with a landing pad for the call to _thrower and one without
## for the call to the landing pad.
  .p2align 2
GCC_except_table1:
  .byte 0xff, 0xff, 1
  .uleb128 Lsites_end - Lsites
Lsites:
  .uleb128 Lcall - _local_rust
  .uleb128 Lcall_end - Lcall
  .uleb128 Lpad - _local_rust
  .byte 0
  .uleb128 Lpad - _local_rust
  .uleb128 Lpad_end - Lpad
  .byte 0, 0
Lsites_end:
## A call site without a landing pad for the call.
  .p2align 2
GCC_except_table2:
  .byte 0xff, 0xff, 1, 4
  .byte 8, 4, 0, 0

.subsections_via_symbols
