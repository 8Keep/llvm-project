## Check that BOLT finds the jump tables of arm64 Mach-O code and gives a
## function a table of its own next to its new code. The input has what the
## compiler generates for a switch statement. The entries of a table are
## distances from an address in the function and take one, two or four bytes.
## The address of the table is set with two instructions, with one after the
## linker has shortened them, or before a loop. The index is compared
## with the number of entries, masked, or not checked at all.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %clang %macho_cflags -c %S/Inputs/jump-tables-main.c -o %t.main.o
# RUN: %macho_lld %t.o %t.main.o -o %t.exe
# RUN: llvm-objdump -d --no-show-raw-insn %t.exe \
# RUN:   | FileCheck %s --check-prefix=INPUT
# RUN: llvm-bolt %t.exe -o %t.bolt --print-cfg --print-jump-tables \
# RUN:   --print-only=_byte_entries,_unchecked,_ends_at_code,_two_tables \
# RUN:   | FileCheck %s
# RUN: llvm-objdump -d --no-show-raw-insn -j __text %t.bolt > %t.dis
# RUN: FileCheck %s --check-prefix=CODE < %t.dis
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

## The linker has shortened the two instructions that set the address of a
## table.
# INPUT:      <_half_entries>:
# INPUT:        adr x9, 0x
# INPUT-NEXT:   nop
# INPUT-NEXT:   adr x10, 0x
# INPUT-NEXT:   ldrh w11, [x9, x8, lsl #1]

## The control flow graph has the destinations of the branch.
# CHECK:      Binary Function "_byte_entries" after building cfg
# CHECK:        br x10 # JUMPTABLE @0x{{[0-9a-f]+}}
# CHECK-NEXT:   Successors: [[B0:.Ltmp[0-9]+]], [[B1:.Ltmp[0-9]+]], [[B2:.Ltmp[0-9]+]], [[B3:.Ltmp[0-9]+]]
# CHECK:      PIC Jump table JUMP_TABLE/_byte_entries.0 for function _byte_entries
# CHECK-NEXT:   0x0000 : [[B0]]
# CHECK-NEXT:   0x0001 : [[B1]]
# CHECK-NEXT:   0x0002 : [[B2]]
# CHECK-NEXT:   0x0003 : [[B3]]

## Nothing limits the index of the branches of _unchecked and _ends_at_code.
## Their tables end where another table starts and before a byte that
## is not an entry.
# CHECK:      Binary Function "_unchecked" after building cfg
# CHECK:      PIC Jump table JUMP_TABLE/_unchecked.0 for function _unchecked
# CHECK-NEXT:   0x0000 : .L
# CHECK-NEXT:   0x0001 : .L
# CHECK-NEXT:   0x0002 : .L
# CHECK-EMPTY:

# CHECK:      Binary Function "_ends_at_code" after building cfg
# CHECK:      PIC Jump table JUMP_TABLE/_ends_at_code.0 for function _ends_at_code
# CHECK-NEXT:   0x0000 : .L
# CHECK-NEXT:   0x0001 : .L
# CHECK-NEXT:   0x0002 : .L
# CHECK-EMPTY:

# CHECK:      Binary Function "_two_tables" after building cfg
# CHECK:      PIC Jump table JUMP_TABLE/_two_tables.0 for function _two_tables
# CHECK-NEXT:   0x0000 : .L
# CHECK-NEXT:   0x0001 : .L
# CHECK-NEXT:   0x0002 : .L
# CHECK-EMPTY:
# CHECK:      PIC Jump table JUMP_TABLE/_two_tables.1 for function _two_tables
# CHECK-NEXT:   0x0000 : .L
# CHECK-NEXT:   0x0001 : .L
# CHECK-EMPTY:

# CHECK: BOLT-INFO: 12 jump tables in 11 functions were analyzed, the limit of the index gives the number of entries of 10 of them
## The table of _text_table is not a function.
# CHECK: BOLT-INFO: 13 out of 14 functions ({{.*}}% of the code) were optimized
# CHECK: BOLT-INFO:   1 functions ({{.*}}% of the code) are skipped: a load of its first instruction

## The new code takes the destination from the new table, which has entries
## of four bytes whatever the size of the entries of the input is. The
## register that has the address of the table of the input is still set, and
## the load of the input follows the new instructions: the register of the
## entry has the entry of the table of the input.
# CODE:      Disassembly of section __BOLT,__text:
# CODE:      <_byte_entries>:
# CODE:        adrp x9, 0x
# CODE-NEXT:   add x9, x9, #0x
# CODE-NEXT:   adrp x10, 0x
# CODE-NEXT:   add x10, x10, #0x
# CODE-NEXT:   ldrsw x11, [x10, x8, lsl #2]
# CODE-NEXT:   add x10, x10, x11
# CODE-NEXT:   ldrb w11, [x9, x8]
# CODE-NEXT:   br x10

## The table of the input is far from the new code: its address takes two
## instructions again.
# CODE:      <_half_entries>:
# CODE:        adrp x9, 0x
# CODE-NEXT:   add x9, x9, #0x
# CODE-NEXT:   adrp x10, 0x
# CODE-NEXT:   add x10, x10, #0x
# CODE-NEXT:   ldrsw x11, [x10, x8, lsl #2]
# CODE-NEXT:   add x10, x10, x11
# CODE-NEXT:   ldrh w11, [x9, x8, lsl #1]
# CODE-NEXT:   br x10

# CODE:      <_word_entries>:
# CODE:        adrp x10, 0x
# CODE-NEXT:   add x10, x10, #0x
# CODE-NEXT:   ldrsw x11, [x10, x8, lsl #2]
# CODE-NEXT:   add x10, x10, x11
# CODE-NEXT:   ldrsw x11, [x9, x8, lsl #2]
# CODE-NEXT:   br x10

## The instruction between the computation of the destination and the branch
## stays where it is.
# CODE:      <_hoisted>:
# CODE:        adrp x10, 0x
# CODE-NEXT:   add x10, x10, #0x
# CODE-NEXT:   ldrsw x11, [x10, x8, lsl #2]
# CODE-NEXT:   add x10, x10, x11
# CODE-NEXT:   ldrb w11, [x9, x8]
# CODE-NEXT:   mov w13, #0x1
# CODE-NEXT:   br x10

# RUN: %python %S/Inputs/jump-table-targets.py %t.bolt %t.dis _byte_entries 4 \
# RUN:   | FileCheck %s --check-prefix=BYTE
# BYTE:      table 0 entry 0: mov w0, #0xa
# BYTE-NEXT: table 0 entry 1: mov w0, #0xb
# BYTE-NEXT: table 0 entry 2: mov w0, #0xc
# BYTE-NEXT: table 0 entry 3: mov w0, #0xd

## The index 3 has no case of its own.
# RUN: %python %S/Inputs/jump-table-targets.py %t.bolt %t.dis _half_entries 5 \
# RUN:   | FileCheck %s --check-prefix=HALF
# HALF:      table 0 entry 0: mov w0, #0x14
# HALF-NEXT: table 0 entry 1: mov w0, #0x15
# HALF-NEXT: table 0 entry 2: mov w0, #0x16
# HALF-NEXT: table 0 entry 3: mov w0, #-0x1
# HALF-NEXT: table 0 entry 4: mov w0, #0x18

## The last destination is before the branch.
# RUN: %python %S/Inputs/jump-table-targets.py %t.bolt %t.dis _word_entries 3 \
# RUN:   | FileCheck %s --check-prefix=WORD
# WORD:      table 0 entry 0: mov w0, #0x1e
# WORD-NEXT: table 0 entry 1: mov w0, #0x1f
# WORD-NEXT: table 0 entry 2: mov w0, #0x20

# RUN: %python %S/Inputs/jump-table-targets.py %t.bolt %t.dis _text_table 3 \
# RUN:   | FileCheck %s --check-prefix=TEXT
# TEXT:      table 0 entry 0: mov w0, #0x28
# TEXT-NEXT: table 0 entry 1: mov w0, #0x29
# TEXT-NEXT: table 0 entry 2: mov w0, #0x2a

# RUN: %python %S/Inputs/jump-table-targets.py %t.bolt %t.dis _hoisted 3 \
# RUN:   | FileCheck %s --check-prefix=HOISTED
# HOISTED:      table 0 entry 0: add w12, w12, #0x1
# HOISTED-NEXT: table 0 entry 1: add w12, w12, #0xa
# HOISTED-NEXT: table 0 entry 2: add w12, w12, #0x64

# RUN: %python %S/Inputs/jump-table-targets.py %t.bolt %t.dis _masked 4 \
# RUN:   | FileCheck %s --check-prefix=MASKED
# MASKED:      table 0 entry 0: mov w0, #0x32
# MASKED-NEXT: table 0 entry 1: mov w0, #0x33
# MASKED-NEXT: table 0 entry 2: mov w0, #0x34
# MASKED-NEXT: table 0 entry 3: mov w0, #0x35

## The index is compared with a register that has the number of the last
## entry. The compare of another register with a lower number says nothing
## about the index.
# RUN: %python %S/Inputs/jump-table-targets.py %t.bolt %t.dis \
# RUN:   _limit_in_register 4 | FileCheck %s --check-prefix=REGISTER
# REGISTER:      table 0 entry 0: mov w0, #0x64
# REGISTER-NEXT: table 0 entry 1: mov w0, #0x65
# REGISTER-NEXT: table 0 entry 2: mov w0, #0x66
# REGISTER-NEXT: table 0 entry 3: mov w0, #0x67

# RUN: %python %S/Inputs/jump-table-targets.py %t.bolt %t.dis _unchecked 3 \
# RUN:   | FileCheck %s --check-prefix=UNCHECKED
# UNCHECKED:      table 0 entry 0: mov w0, #0x3c
# UNCHECKED-NEXT: table 0 entry 1: mov w0, #0x3d
# UNCHECKED-NEXT: table 0 entry 2: mov w0, #0x3e

# RUN: %python %S/Inputs/jump-table-targets.py %t.bolt %t.dis _ends_at_code 3 \
# RUN:   | FileCheck %s --check-prefix=ENDS
# ENDS:      table 0 entry 0: mov w0, #0x46
# ENDS-NEXT: table 0 entry 1: mov w0, #0x47
# ENDS-NEXT: table 0 entry 2: mov w0, #0x48

# RUN: %python %S/Inputs/jump-table-targets.py %t.bolt %t.dis _two_tables 3 2 \
# RUN:   | FileCheck %s --check-prefix=TWO
# TWO:      table 0 entry 0: mov w12, #0x64
# TWO-NEXT: table 0 entry 1: mov w12, #0xc8
# TWO-NEXT: table 0 entry 2: mov w12, #0x12c
# TWO-NEXT: table 1 entry 0: add w0, w12, #0x1
# TWO-NEXT: table 1 entry 1: add w0, w12, #0x2

## Split a function. The profile has the code of two of the four cases. The
## entries of the table for the other ones refer to the cold fragment.
# RUN: llvm-bolt %t.exe -o %t.split --data %S/Inputs/jump-tables.fdata \
# RUN:   --split-functions --split-all-cold --print-split --print-only=_split \
# RUN:   | FileCheck %s --check-prefix=SPLIT
# RUN: llvm-objdump -d --no-show-raw-insn -j __text %t.split > %t.split.dis
# RUN: %python %S/Inputs/jump-table-targets.py %t.split %t.split.dis _split 4 \
# RUN:   | FileCheck %s --check-prefix=SPLIT-TABLE
# RUN: FileCheck %s --check-prefix=SPLIT-CODE < %t.split.dis
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.split %}

# SPLIT:      Binary Function "_split" after split-functions
# SPLIT:        IsSplit     : 1
# SPLIT:      -------   HOT-COLD SPLIT POINT   -------

# SPLIT-TABLE:      table 0 entry 0: mov w0, #0x50
# SPLIT-TABLE-NEXT: table 0 entry 1: mov w0, #0x51
# SPLIT-TABLE-NEXT: table 0 entry 2: mov w0, #0x52
# SPLIT-TABLE-NEXT: table 0 entry 3: mov w0, #0x53

# SPLIT-CODE:      Disassembly of section __BOLT,__text:
# SPLIT-CODE:      <_split>:
# SPLIT-CODE:        br x10
# SPLIT-CODE-NEXT:   mov w0, #0x50
# SPLIT-CODE-NEXT:   ret
# SPLIT-CODE-NEXT:   mov w0, #0x52
# SPLIT-CODE-NEXT:   ret
# SPLIT-CODE:      <_split.cold.0>:
# SPLIT-CODE-DAG:    mov w0, #0x51
# SPLIT-CODE-DAG:    mov w0, #0x53

## The other levels of support for jump tables give the same code, and
## without support the functions are skipped.
# RUN: llvm-bolt %t.exe -o %t.aggressive --jump-tables=aggressive \
# RUN:   | FileCheck %s --check-prefix=LEVEL
# RUN: llvm-bolt %t.exe -o %t.move --jump-tables=move \
# RUN:   | FileCheck %s --check-prefix=LEVEL
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.aggressive && %t.move %}
# LEVEL: BOLT-INFO: 13 out of 14 functions ({{.*}}% of the code) were optimized

# RUN: llvm-bolt %t.exe -o %t.none --jump-tables=none \
# RUN:   | FileCheck %s --check-prefix=NONE
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.none %}
# NONE-NOT: jump tables
# NONE:     BOLT-INFO: 2 out of 14 functions ({{.*}}% of the code) were optimized
# NONE:     BOLT-INFO:   11 functions ({{.*}}% of the code) are skipped: unsupported control flow

## Nothing limits the index of the branches of _unchecked and _ends_at_code.
## BOLT assumes that the code uses no entry before such a table, and none at or
## after the address where another table starts (_unchecked) or where what
## follows cannot be an entry (_ends_at_code). On request, it uses no such
## table.
# RUN: llvm-bolt %t.exe -o %t.strict --macho-strict-jump-tables -v=1 \
# RUN:   | FileCheck %s --check-prefix=STRICT
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.strict %}
# STRICT-DAG: BOLT-INFO: cannot use the jump table of the branch at 0x{{[0-9a-f]+}} in _unchecked: the size of the table is not known
# STRICT-DAG: BOLT-INFO: cannot use the jump table of the branch at 0x{{[0-9a-f]+}} in _ends_at_code: the size of the table is not known
# STRICT: BOLT-INFO: 10 jump tables in 9 functions were analyzed, the limit of the index gives the number of entries of 10 of them
# STRICT: BOLT-INFO: 11 out of 14 functions ({{.*}}% of the code) were optimized
# STRICT: BOLT-INFO:   2 functions ({{.*}}% of the code) are skipped: jump table that could not be analyzed

  .section __TEXT,__text,regular,pure_instructions

## Entries of one byte: the number of instructions between the base and the
## destination. The index is compared with the number of the last entry.
  .globl _byte_entries
  .p2align 2
_byte_entries:
  .cfi_startproc
  cmp w0, #3
  b.hi Lbyte_default
  mov w8, w0
  adrp x9, Lbyte_table@PAGE
  add x9, x9, Lbyte_table@PAGEOFF
  adr x10, Lbyte_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lbyte_0:
  mov w0, #10
  ret
Lbyte_1:
  mov w0, #11
  ret
Lbyte_2:
  mov w0, #12
  ret
Lbyte_3:
  mov w0, #13
  ret
Lbyte_default:
  mov w0, #-1
  ret
  .cfi_endproc

## Entries of two bytes. The linker sets the address of the table with one
## instruction.
  .globl _half_entries
  .p2align 2
_half_entries:
  .cfi_startproc
  sub w8, w0, #100
  cmp w8, #4
  b.hi Lhalf_default
Lloh0:
  adrp x9, Lhalf_table@PAGE
Lloh1:
  add x9, x9, Lhalf_table@PAGEOFF
  adr x10, Lhalf_0
  ldrh w11, [x9, x8, lsl #1]
  add x10, x10, x11, lsl #2
  br x10
  .loh AdrpAdd Lloh0, Lloh1
Lhalf_0:
  mov w0, #20
  ret
Lhalf_1:
  mov w0, #21
  ret
Lhalf_2:
  mov w0, #22
  ret
Lhalf_4:
  mov w0, #24
  ret
Lhalf_default:
  mov w0, #-1
  ret
  .cfi_endproc

## Entries of four bytes: the distance from the instruction that sets the
## base, which can be negative. This is what the compiler generates without
## optimization. The branch to the code that uses the table is taken if the
## index is in range.
  .globl _word_entries
  .p2align 2
_word_entries:
  .cfi_startproc
  mov w8, w0
  cmp x8, #2
  b.ls Lword_dispatch
  mov w0, #-1
  ret
Lword_2:
  mov w0, #32
  ret
Lword_dispatch:
  adrp x9, Lword_table@PAGE
  add x9, x9, Lword_table@PAGEOFF
Lword_base:
  adr x10, Lword_base
  ldrsw x11, [x9, x8, lsl #2]
  add x10, x10, x11
  br x10
Lword_0:
  mov w0, #30
  ret
Lword_1:
  mov w0, #31
  ret
  .cfi_endproc

## A table that follows the code of its function, where Apple clang puts
## tables with entries of four bytes. The linker records the start of the
## table like the start of a function.
  .globl _text_table
  .p2align 2
_text_table:
  .cfi_startproc
  mov w8, w0
  cmp x8, #2
  b.hi Ltext_default
  adrp x9, ltext_table@PAGE
  add x9, x9, ltext_table@PAGEOFF
Ltext_base:
  adr x10, Ltext_base
  ldrsw x11, [x9, x8, lsl #2]
  add x10, x10, x11
  br x10
Ltext_0:
  mov w0, #40
  ret
Ltext_1:
  mov w0, #41
  ret
Ltext_2:
  mov w0, #42
  ret
Ltext_default:
  mov w0, #-1
  ret
  .cfi_endproc
  .p2align 2
ltext_table:
  .long Ltext_0 - Ltext_base
  .long Ltext_1 - Ltext_base
  .long Ltext_2 - Ltext_base

## The address of the table is set before a loop. An instruction that
## the compiler moved out of the destinations is before the branch.
  .globl _hoisted
  .p2align 2
_hoisted:
  .cfi_startproc
  mov w12, #0
  mov w13, #1
  adrp x9, Lhoisted_table@PAGE
  add x9, x9, Lhoisted_table@PAGEOFF
  cbz x1, Lhoisted_done
Lhoisted_loop:
  ldrb w8, [x0], #1
  cmp w8, #2
  b.hi Lhoisted_next
  adr x10, Lhoisted_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  mov w13, #1
  br x10
Lhoisted_0:
  add w12, w12, #1
  b Lhoisted_next
Lhoisted_1:
  add w12, w12, #10
  b Lhoisted_next
Lhoisted_2:
  add w12, w12, #100
Lhoisted_next:
  subs x1, x1, x13
  b.ne Lhoisted_loop
Lhoisted_done:
  mov w0, w12
  ret
  .cfi_endproc

## The index has two bits.
  .globl _masked
  .p2align 2
_masked:
  .cfi_startproc
  and w8, w0, #0x3
  adrp x9, Lmasked_table@PAGE
  add x9, x9, Lmasked_table@PAGEOFF
  adr x10, Lmasked_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lmasked_0:
  mov w0, #50
  ret
Lmasked_1:
  mov w0, #51
  ret
Lmasked_2:
  mov w0, #52
  ret
Lmasked_3:
  mov w0, #53
  ret
  .cfi_endproc

## The limit of the index is in a register. Another register, which has what
## the index register had before, is compared with a lower number.
  .globl _limit_in_register
  .p2align 2
_limit_in_register:
  .cfi_startproc
  mov w8, w1
  mov w9, #3
  mov w5, w8
  ldrb w8, [x0]
  cmp w5, #1
  b.hi Lregister_default
  cmp w8, w9
  b.hi Lregister_default
  adrp x9, Lregister_table@PAGE
  add x9, x9, Lregister_table@PAGEOFF
  adr x10, Lregister_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lregister_0:
  mov w0, #100
  ret
Lregister_1:
  mov w0, #101
  ret
Lregister_2:
  mov w0, #102
  ret
Lregister_3:
  mov w0, #103
  ret
Lregister_default:
  mov w0, #-1
  ret
  .cfi_endproc

## Nothing limits the index. The table ends where the table of _two_tables
## starts.
  .globl _unchecked
  .p2align 2
_unchecked:
  .cfi_startproc
  adrp x9, Lunchecked_table@PAGE
  add x9, x9, Lunchecked_table@PAGEOFF
  adr x10, Lunchecked_0
  ldrb w11, [x9, x0]
  add x10, x10, x11, lsl #2
  br x10
Lunchecked_0:
  mov w0, #60
  ret
Lunchecked_1:
  mov w0, #61
  ret
Lunchecked_2:
  mov w0, #62
  ret
  .cfi_endproc

## Nothing limits the index. The table ends before a byte that would be
## an entry for an instruction of _frame, which is another function: its
## unwind information is different.
  .globl _ends_at_code
  .p2align 2
_ends_at_code:
  .cfi_startproc
  adrp x9, Lends_table@PAGE
  add x9, x9, Lends_table@PAGEOFF
  adr x10, Lends_0
  ldrb w11, [x9, x0]
  add x10, x10, x11, lsl #2
  br x10
Lends_0:
  mov w0, #70
  ret
Lends_1:
  mov w0, #71
  ret
Lends_2:
  mov w0, #72
  ret
Lends_end:
  .cfi_endproc

  .globl _frame
  .p2align 2
_frame:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  .cfi_def_cfa_offset 16
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  add w0, w0, #1
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## Two tables in one function.
  .globl _two_tables
  .p2align 2
_two_tables:
  .cfi_startproc
  cmp w0, #2
  b.hi Ltwo_default
  mov w8, w0
  adrp x9, Ltwo_table_a@PAGE
  add x9, x9, Ltwo_table_a@PAGEOFF
  adr x10, Ltwo_a0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Ltwo_a0:
  mov w12, #100
  b Ltwo_second
Ltwo_a1:
  mov w12, #200
  b Ltwo_second
Ltwo_a2:
  mov w12, #300
Ltwo_second:
  cmp w1, #1
  b.hi Ltwo_default
  mov w8, w1
  adrp x9, Ltwo_table_b@PAGE
  add x9, x9, Ltwo_table_b@PAGEOFF
  adr x10, Ltwo_b0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Ltwo_b0:
  add w0, w12, #1
  ret
Ltwo_b1:
  add w0, w12, #2
  ret
Ltwo_default:
  mov w0, #-1
  ret
  .cfi_endproc

## The function that the test splits. Inputs/jump-tables.fdata refers to the
## offsets of its instructions.
  .globl _split
  .p2align 2
_split:
  .cfi_startproc
  cmp w0, #3
  b.hi Lsplit_default
  mov w8, w0
  adrp x9, Lsplit_table@PAGE
  add x9, x9, Lsplit_table@PAGEOFF
  adr x10, Lsplit_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lsplit_0:
  mov w0, #80
  ret
Lsplit_1:
  mov w0, #81
  ret
Lsplit_2:
  mov w0, #82
  ret
Lsplit_3:
  mov w0, #83
  ret
Lsplit_default:
  mov w0, #-1
  ret
  .cfi_endproc

  .section __TEXT,__const
Lbyte_table:
  .byte (Lbyte_0 - Lbyte_0) >> 2
  .byte (Lbyte_1 - Lbyte_0) >> 2
  .byte (Lbyte_2 - Lbyte_0) >> 2
  .byte (Lbyte_3 - Lbyte_0) >> 2
  .p2align 1
Lhalf_table:
  .short (Lhalf_0 - Lhalf_0) >> 2
  .short (Lhalf_1 - Lhalf_0) >> 2
  .short (Lhalf_2 - Lhalf_0) >> 2
  .short (Lhalf_default - Lhalf_0) >> 2
  .short (Lhalf_4 - Lhalf_0) >> 2
  .p2align 2
Lword_table:
  .long Lword_0 - Lword_base
  .long Lword_1 - Lword_base
  .long Lword_2 - Lword_base
Lhoisted_table:
  .byte (Lhoisted_0 - Lhoisted_0) >> 2
  .byte (Lhoisted_1 - Lhoisted_0) >> 2
  .byte (Lhoisted_2 - Lhoisted_0) >> 2
Lmasked_table:
  .byte (Lmasked_0 - Lmasked_0) >> 2
  .byte (Lmasked_1 - Lmasked_0) >> 2
  .byte (Lmasked_2 - Lmasked_0) >> 2
  .byte (Lmasked_3 - Lmasked_0) >> 2
Lregister_table:
  .byte (Lregister_0 - Lregister_0) >> 2
  .byte (Lregister_1 - Lregister_0) >> 2
  .byte (Lregister_2 - Lregister_0) >> 2
  .byte (Lregister_3 - Lregister_0) >> 2
Lunchecked_table:
  .byte (Lunchecked_0 - Lunchecked_0) >> 2
  .byte (Lunchecked_1 - Lunchecked_0) >> 2
  .byte (Lunchecked_2 - Lunchecked_0) >> 2
Ltwo_table_a:
  .byte (Ltwo_a0 - Ltwo_a0) >> 2
  .byte (Ltwo_a1 - Ltwo_a0) >> 2
  .byte (Ltwo_a2 - Ltwo_a0) >> 2
Ltwo_table_b:
  .byte (Ltwo_b0 - Ltwo_b0) >> 2
  .byte (Ltwo_b1 - Ltwo_b0) >> 2
Lsplit_table:
  .byte (Lsplit_0 - Lsplit_0) >> 2
  .byte (Lsplit_1 - Lsplit_0) >> 2
  .byte (Lsplit_2 - Lsplit_0) >> 2
  .byte (Lsplit_3 - Lsplit_0) >> 2
Lends_table:
  .byte (Lends_0 - Lends_0) >> 2
  .byte (Lends_1 - Lends_0) >> 2
  .byte (Lends_2 - Lends_0) >> 2
## The second instruction of _frame.
  .byte ((Lends_end - Lends_0) >> 2) + 1

.subsections_via_symbols
