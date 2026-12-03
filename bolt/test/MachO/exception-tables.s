## Check what the unwind table of an arm64 Mach-O executable says about the
## exception handling of new code, for functions whose calls have no landing
## pads.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %clang %macho_cflags -O2 -x c++ -c \
# RUN:   %S/Inputs/exception-tables-main.cpp -o %t.main.o
# RUN: %macho_lld -lc++abi %t.o %t.main.o -o %t.exe
# RUN: llvm-objdump --macho --unwind-info %t.exe \
# RUN:   | FileCheck %s --check-prefix=INPUT
# RUN: llvm-bolt %t.exe -o %t.bolt \
# RUN:   --data %p/Inputs/exception-tables.fdata --split-functions \
# RUN:   --split-all-cold --split-eh | FileCheck %s
# RUN: llvm-nm -n %t.bolt | FileCheck %s --check-prefix=SYMBOLS
# RUN: llvm-objdump --macho --unwind-info %t.bolt \
# RUN:   | FileCheck %s --check-prefix=UNWIND
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe | FileCheck %s --check-prefix=OUTPUT %}
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.bolt | FileCheck %s --check-prefix=OUTPUT %}
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ not --crash %t.exe 1 %}
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ not --crash %t.bolt 1 %}
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ not --crash %t.exe 1 2 %}
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ not --crash %t.bolt 1 2 %}

## The exception tables of the input: those of _empty_table, of
## _partial_table and of main.
# INPUT:      LSDA descriptors:
# INPUT-NEXT:   [0]: function offset
# INPUT-NEXT:   [1]: function offset
# INPUT-NEXT:   [2]: function offset
# INPUT-NEXT: Second level indices:

# CHECK: BOLT-INFO: 8 out of 8 functions (100.0% of the code) were optimized

## The profile makes the call to _partial_table that has no call site the cold
## fragment of the function.
# SYMBOLS: s _partial_table.cold.0

## A personality routine of C++ ends the program if an exception reaches a
## call that the exception table of the function does not cover, and lets the
## exception pass if the function has no exception table. So every fragment
## of a function with an exception table has one: an exception table without
## call sites if no call in the fragment has an entry in the table of the
## input. The new code of _empty_table and the cold fragment of
## _partial_table have such a table.
# UNWIND:      LSDA descriptors:
# UNWIND-NEXT:   [0]: function offset
# UNWIND-NEXT:   [1]: function offset
# UNWIND-NEXT:   [2]: function offset
# UNWIND-NEXT:   [3]: function offset=0x{{0*}}[[#%x,NEW_EMPTY:]], LSDA offset
# UNWIND-NEXT:   [4]: function offset=0x{{0*}}[[#%x,NEW_PARTIAL:]], LSDA offset
# UNWIND-NEXT:   [5]: function offset=0x{{0*}}[[#%x,NEW_MAIN:]], LSDA offset
# UNWIND-NEXT:   [6]: function offset=0x{{0*}}[[#%x,COLD_PARTIAL:]], LSDA offset
# UNWIND-NEXT:   [7]: function offset=0x{{0*}}[[#%x,COLD_MAIN:]], LSDA offset
# UNWIND-NEXT: Second level indices:
# UNWIND:        function offset=0x{{0*}}[[#NEW_EMPTY]], encoding[[[#%d,LSDA:]]]=0x54000000
# UNWIND-NEXT:   function offset=0x{{0*}}[[#NEW_PARTIAL]], encoding[[[#LSDA]]]=0x54000000
## A personality routine is called for the new code of a function that has no
## exception table. It can get the start of the code that an entry of the unwind
## table describes from the unwinder, so each of the three functions has its own
## entry, though the entries say the same.
# UNWIND-NEXT:   function offset=0x{{.*}}, encoding[[[#%d,PERSONALITY:]]]=0x24000000
# UNWIND-NEXT:   function offset=0x{{.*}}, encoding[[[#PERSONALITY]]]=0x24000000
# UNWIND-NEXT:   function offset=0x{{.*}}, encoding[[[#PERSONALITY]]]=0x24000000
# UNWIND:        function offset=0x{{0*}}[[#COLD_PARTIAL]], encoding[[[#LSDA]]]=0x54000000

# OUTPUT: caught=4 searches=3

  .text

.macro PROLOGUE
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
.endm

.macro EPILOGUE
  ldp x29, x30, [sp], #16
  ret
.endm

## The exception table has no call sites.
  .globl _empty_table
  .p2align 2
_empty_table:
  .cfi_startproc
  .cfi_personality 155, ___gxx_personality_v0
  .cfi_lsda 16, GCC_except_table0
  PROLOGUE
  bl _thrower
  EPILOGUE
  .cfi_endproc

## The exception table has a call site without a landing pad for the second
## call, and none for the first call.
  .globl _partial_table
  .p2align 2
_partial_table:
  .cfi_startproc
  .cfi_personality 155, ___gxx_personality_v0
  .cfi_lsda 16, GCC_except_table1
  PROLOGUE
  adrp x8, _covered@PAGE
  ldr w8, [x8, _covered@PAGEOFF]
  cbnz w8, Lcovered
  bl _thrower
  b Lreturn
Lcovered:
  bl _thrower
Lcovered_end:
  mov w0, #1
Lreturn:
  EPILOGUE
  .cfi_endproc

## Functions with a personality routine and without an exception table.
  .globl _no_table
  .p2align 2
_no_table:
  .cfi_startproc
  .cfi_personality 155, _personality
  PROLOGUE
  bl _thrower
  EPILOGUE
  .cfi_endproc

  .globl _first
  .p2align 2
_first:
  .cfi_startproc
  .cfi_personality 155, _personality
  PROLOGUE
  bl _thrower
  EPILOGUE
  .cfi_endproc

  .globl _second
  .p2align 2
_second:
  .cfi_startproc
  .cfi_personality 155, _personality
  PROLOGUE
  bl _thrower
  EPILOGUE
  .cfi_endproc

## Each exception table has a symbol, like those of a compiler: the linker
## finds the table of a function by the symbol.
  .section __TEXT,__gcc_except_tab
  .p2align 2
GCC_except_table0:
  .byte 0xff, 0xff, 1, 0
  .p2align 2
GCC_except_table1:
  .byte 0xff, 0xff, 1
  .uleb128 Lsites_end - Lsites
Lsites:
  .uleb128 Lcovered - _partial_table
  .uleb128 Lcovered_end - Lcovered
  .byte 0, 0
Lsites_end:

.subsections_via_symbols
