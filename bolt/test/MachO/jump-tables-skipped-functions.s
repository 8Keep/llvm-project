## Check what BOLT does with a function of an arm64 Mach-O executable whose jump
## table it cannot fully determine. If it does not know where the table is or
## how many entries it has, the function is skipped. If code that is executed
## after the branch could read one of the two registers that compute the
## destination, the new code leaves the value of the input in that register.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %clang %macho_cflags -c %S/Inputs/jump-tables-skipped-functions-main.c \
# RUN:   -o %t.main.o
# RUN: %macho_lld %t.o %t.main.o -o %t.exe
# RUN: llvm-bolt %t.exe -o %t.bolt -v=1 | FileCheck %s
# RUN: llvm-objdump -d --no-show-raw-insn -j __text %t.bolt \
# RUN:   | FileCheck %s --check-prefix=CODE
# RUN: llvm-bolt %t.exe -o %t.reverse --reorder-blocks=reverse
# RUN: llvm-bolt %t.exe -o %t.split --reorder-blocks=reverse \
# RUN:   --split-functions --split-strategy=random2 --bolt-seed=2
# RUN: llvm-bolt %t.exe -o %t.exact --macho-exact-jump-tables \
# RUN:   | FileCheck %s --check-prefix=EXACT
# RUN: llvm-bolt %t.exe -o %t.exact.split --macho-exact-jump-tables \
# RUN:   --reorder-blocks=reverse --split-functions \
# RUN:   --split-strategy=random2 --bolt-seed=5
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && \
# RUN:   %t.bolt && %t.reverse && %t.split && %t.exact && %t.exact.split %}

# CHECK-DAG: BOLT-INFO: cannot analyze the jump table of the branch at 0x{{[0-9a-f]+}} in _unknown_table: the address of the table is not known
# CHECK-DAG: BOLT-INFO: cannot analyze the jump table of the branch at 0x{{[0-9a-f]+}} in _shared_table: the table has several users
# CHECK-DAG: BOLT-INFO: cannot analyze the jump table of the branch at 0x{{[0-9a-f]+}} in _entry_into_branch: an entry of the table refers to the branch itself
# CHECK-DAG: BOLT-INFO: cannot analyze the jump table of the branch at 0x{{[0-9a-f]+}} in _writable_table: the table is not in a section of constants
# CHECK-DAG: BOLT-INFO: cannot analyze the jump table of the branch at 0x{{[0-9a-f]+}} in _unknown_size: the size of the table is not known
# CHECK-DAG: BOLT-INFO: cannot analyze the jump table of the branch at 0x{{[0-9a-f]+}} in _entry_to_end: an entry of the table refers to the end of the function
# CHECK-DAG: BOLT-INFO: cannot analyze the jump table of the branch at 0x{{[0-9a-f]+}} in _limit_past_table: the table ends before the limit of its index
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _scratch_used leaves the value of the input in X11
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _call_at_end leaves the value of the input in X19
# CHECK-DAG: BOLT-INFO: cannot use the jump table of the branch at 0x{{[0-9a-f]+}} in _ends_at_unknown_table: the size of the table is not known
# CHECK-DAG: BOLT-INFO: cannot analyze the jump table of the branch at 0x{{[0-9a-f]+}} in _ends_in_entry: the size of the table is not known
# CHECK-DAG: BOLT-INFO: cannot use the jump table of the branch at 0x{{[0-9a-f]+}} in _ends_at_unconfirmed_table: the size of the table is not known
# CHECK-DAG: BOLT-INFO: cannot use the jump table of the branch at 0x{{[0-9a-f]+}} in _address_on_one_path: the address of the table is not known on all paths
# CHECK-DAG: BOLT-INFO: cannot analyze the jump table of the branch at 0x{{[0-9a-f]+}} in _zero_entry: the table does not match what is known about the function
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _argument_used leaves the value of the input in X0
# CHECK-DAG: BOLT-INFO: cannot analyze the jump table of the branch at 0x{{[0-9a-f]+}} in _supervisor_call: the function has an instruction with effects that are not known
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _entry_returned leaves the value of the input in X0
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _entry_passed leaves the value of the input in X0
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _entry_after_call leaves the value of the input in X11
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _entry_in_callee leaves the value of the input in X11
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _entry_in_tail_callee leaves the value of the input in X11
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _entry_after_pointer_call leaves the value of the input in X11
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _saved_register_in_callee leaves the value of the input in X19
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _entry_after_set_branch leaves the value of the input in X11
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _entry_in_callee_table leaves the value of the input in X11
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _entry_in_unknown_table leaves the value of the input in X13 and X12
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _entry_in_other_table leaves the value of the input in X11 and X10
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _entry_in_set_callee leaves the value of the input in X11
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _entry_in_set_callee_short leaves the value of the input in X11
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _entry_in_shared_call leaves the value of the input in X11
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _entry_after_debugger_trap leaves the value of the input in X11
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _saved_register_as_index leaves the value of the input in X20
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _saved_register_stored leaves the value of the input in X20
# CHECK-DAG: BOLT-INFO: cannot use the jump table of the branch at 0x{{[0-9a-f]+}} in _chain_a: the size of the table is not known
# CHECK-DAG: BOLT-INFO: cannot use the jump table of the branch at 0x{{[0-9a-f]+}} in _chain_b: the size of the table is not known
# CHECK-DAG: BOLT-INFO: cannot use the jump table of the branch at 0x{{[0-9a-f]+}} in _chain_c: the size of the table is not known
# CHECK-DAG: BOLT-INFO: cannot use the jump table of the branch at 0x{{[0-9a-f]+}} in _unchecked_path: the limit of the index does not hold on all paths
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _saved_register_saved leaves the value of the input in X20 and X19
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _returns_into_input leaves the value of the input in X11 and X10
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _entered_in_middle leaves the value of the input in X11 and X10
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _entry_as_result_address leaves the value of the input in X8
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _entry_as_context leaves the value of the input in X20 and X19
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _return_address_changed leaves the value of the input in X11 and X10
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _saved_register_pushed leaves the value of the input in X20
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _saved_register_as_argument leaves the value of the input in X20
# CHECK-DAG: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in _entry_after_far_set_branch leaves the value of the input in X11 and X10
# CHECK:      BOLT-INFO: 32 jump tables in 32 functions were analyzed, the limit of the index gives the number of entries of 32 of them
# CHECK-NEXT: BOLT-INFO: 29 of the jump table branches leave the values of the input in the registers that compute the destination, 8 of them in the register of the branch
# CHECK-NEXT: BOLT-INFO: 51 out of 72 functions ({{.*}}% of the code) were optimized
# CHECK-DAG:  BOLT-INFO:   17 functions ({{.*}}% of the code) are skipped: jump table that could not be analyzed
# CHECK-DAG:  BOLT-INFO:   2 functions ({{.*}}% of the code) are skipped: unsupported control flow

# EXACT:      BOLT-INFO: 32 jump tables in 32 functions were analyzed
# EXACT-NEXT: BOLT-INFO: 32 of the jump table branches leave the values of the input in the registers that compute the destination, 32 of them in the register of the branch
# EXACT-NEXT: BOLT-INFO: 51 out of 72 functions ({{.*}}% of the code) were optimized

## The code that stays in place is not changed.
# CODE:      <_unknown_table>:
# CODE-NEXT:   cmp w0, #0x1
# CODE:      <_shared_table>:
# CODE-NEXT:   cmp w0, #0x1
# CODE:      <_unchecked_path>:
# CODE-NEXT:   cmp w0, #0x1
# CODE:      <_entry_into_branch>:
# CODE-NEXT:   mov w8, w0
# CODE:      <_writable_table>:
# CODE-NEXT:   cmp w0, #0x1
# CODE:      <_unknown_size>:
# CODE-NEXT:   adrp x9, 0x
# CODE:      <_same_unwind>:
# CODE-NEXT:   b 0x{{.*}} <_same_unwind>
# CODE:      <_entry_to_end>:
# CODE-NEXT:   cmp w0, #0x2
# CODE:      <_limit_past_table>:
# CODE-NEXT:   mov w8, w0
# CODE:      <_hardened>:
# CODE-NEXT:   mov w16, w0
# CODE:      <_main>:
# CODE-NEXT:   b 0x{{.*}} <_main>
## The new code. In _entry_after_call the load of the input follows the new
## instructions, so that the scratch register has the entry of the table of
## the input. In _returns_into_input every destination of the branch also
## starts with instructions that set the register of the branch to the
## address of the destination in the input. The code that the destinations
## of _entry_overwritten call gives both registers new values: nothing is
## added.
# CODE:      Disassembly of section __BOLT,__text:
# CODE:      <_entry_after_call>:
# CODE:        ldrsw x11, [x10, x8, lsl #2]
# CODE-NEXT:   add x10, x10, x11
# CODE-NEXT:   ldrb w11, [x9, x8]
# CODE-NEXT:   br x10
# CODE-NEXT:   bl 0x{{.*}} <_keeps_registers>
# CODE:      <_returns_into_input>:
# CODE:        ldrsw x11, [x10, x8, lsl #2]
# CODE-NEXT:   add x10, x10, x11
# CODE-NEXT:   ldrb w11, [x9, x8]
# CODE-NEXT:   br x10
# CODE-NEXT:   adrp x10, 0x
# CODE-NEXT:   add x10, x10, #0x
# CODE:      <_entry_overwritten>:
# CODE:        ldrsw x11, [x10, x8, lsl #2]
# CODE-NEXT:   add x10, x10, x11
# CODE-NEXT:   br x10
# CODE-NEXT:   bl 0x{{.*}} <_sets_entry>
# CODE:      <_main>:
# CODE-NOT:  br x

  .section __TEXT,__text,regular,pure_instructions

## The address of the table comes from memory.
  .globl _unknown_table
  .p2align 2
_unknown_table:
  .cfi_startproc
  cmp w0, #1
  b.hi Lunknown_default
  mov w8, w0
  ldr x9, [x1]
  adr x10, Lunknown_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lunknown_0:
  mov w0, #1
  ret
Lunknown_1:
  mov w0, #2
  ret
Lunknown_default:
  mov w0, #-1
  ret
  .cfi_endproc

## Two branches use one table.
  .globl _shared_table
  .p2align 2
_shared_table:
  .cfi_startproc
  cmp w0, #1
  b.hi Lshared_default
  mov w8, w0
  adrp x9, Lshared_entries@PAGE
  add x9, x9, Lshared_entries@PAGEOFF
  cbnz w1, Lshared_second
  adr x10, Lshared_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lshared_second:
  adr x10, Lshared_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lshared_0:
  mov w0, #11
  ret
Lshared_1:
  mov w0, #12
  ret
Lshared_default:
  mov w0, #-1
  ret
  .cfi_endproc

## A destination reads the register that has the entry of the table. The new
## instructions leave another value in it.
  .globl _scratch_used
  .p2align 2
_scratch_used:
  .cfi_startproc
  cmp w0, #1
  b.hi Lscratch_default
  mov w8, w0
  adrp x9, Lscratch_entries@PAGE
  add x9, x9, Lscratch_entries@PAGEOFF
  adr x10, Lscratch_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lscratch_0:
  add w0, w11, #20
  ret
Lscratch_1:
  add w0, w11, #21
  ret
Lscratch_default:
  mov w0, #-1
  ret
  .cfi_endproc

## The register that has the entry of the table returns the result of the
## function.
  .globl _entry_returned
  .p2align 2
_entry_returned:
  .cfi_startproc
  cmp w1, #1
  b.hi Lreturned_default
  mov w8, w1
  adrp x9, Lreturned_entries@PAGE
  add x9, x9, Lreturned_entries@PAGEOFF
  adr x10, Lreturned_0
  ldrb w0, [x9, x8]
  add x10, x10, x0, lsl #2
  br x10
Lreturned_0:
  ret
Lreturned_1:
  nop
  ret
Lreturned_default:
  mov w0, #-1
  ret
  .cfi_endproc

## The register that has the entry of the table passes an argument to another
## function.
  .globl _entry_passed
  .p2align 2
_entry_passed:
  .cfi_startproc
  cmp w0, #1
  b.hi Lpassed_default
  mov w8, w0
  adrp x9, Lpassed_entries@PAGE
  add x9, x9, Lpassed_entries@PAGEOFF
  adr x10, Lpassed_0
  ldrb w0, [x9, x8]
  add x10, x10, x0, lsl #2
  br x10
Lpassed_0:
  b _same_unwind
Lpassed_1:
  b _same_unwind
Lpassed_default:
  mov w0, #-1
  ret
  .cfi_endproc

## A destination calls a function that leaves the register with the entry of
## the table alone, and reads the register after the call. A compiler does
## not generate such code: a function may change this register. An assembly
## source can have it for a function of its own.
  .globl _entry_after_call
  .p2align 2
_entry_after_call:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  cmp w0, #1
  b.hi Lafter_default
  mov w8, w0
  adrp x9, Lafter_entries@PAGE
  add x9, x9, Lafter_entries@PAGEOFF
  adr x10, Lafter_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lafter_0:
  bl _keeps_registers
  add w0, w11, #170
  b Lafter_done
Lafter_1:
  mov w0, #171
  b Lafter_done
Lafter_default:
  mov w0, #-1
Lafter_done:
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## Changes no register.
  .globl _keeps_registers
  .p2align 2
_keeps_registers:
  .cfi_startproc
  ret
  .cfi_endproc

## Returns the w11 of its caller plus 180, through a function that leaves
## the register alone.
  .globl _reads_entry
  .p2align 2
_reads_entry:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  bl _keeps_registers
  add w0, w11, #180
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## A destination calls a function that reads the register with the entry of
## the table.
  .globl _entry_in_callee
  .p2align 2
_entry_in_callee:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  cmp w0, #1
  b.hi Lcallee_default
  mov w8, w0
  adrp x9, Lcallee_entries@PAGE
  add x9, x9, Lcallee_entries@PAGEOFF
  adr x10, Lcallee_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lcallee_0:
  bl _reads_entry
  b Lcallee_done
Lcallee_1:
  mov w0, #182
  b Lcallee_done
Lcallee_default:
  mov w0, #-1
Lcallee_done:
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## A destination ends with a branch to such a function.
  .globl _entry_in_tail_callee
  .p2align 2
_entry_in_tail_callee:
  .cfi_startproc
  cmp w0, #1
  b.hi Ltail_default
  mov w8, w0
  adrp x9, Ltail_entries@PAGE
  add x9, x9, Ltail_entries@PAGEOFF
  adr x10, Ltail_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Ltail_0:
  b _reads_entry
Ltail_1:
  mov w0, #183
  ret
Ltail_default:
  mov w0, #-1
  ret
  .cfi_endproc

## A destination calls a function through a pointer and reads the register
## with the entry of the table after the call. The function that is called
## is not known: it can be one that leaves the register alone.
  .globl _entry_after_pointer_call
  .p2align 2
_entry_after_pointer_call:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  cmp w0, #1
  b.hi Lpointer_default
  mov w8, w0
  adrp x9, Lpointer_entries@PAGE
  add x9, x9, Lpointer_entries@PAGEOFF
  adr x10, Lpointer_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lpointer_0:
  blr x1
  add w0, w11, #190
  b Lpointer_done
Lpointer_1:
  mov w0, #191
  b Lpointer_done
Lpointer_default:
  mov w0, #-1
Lpointer_done:
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## Returns the w19 of its caller plus 220. A function that a compiler
## generated reads such a register only to save it.
  .globl _reads_saved_register
  .p2align 2
_reads_saved_register:
  .cfi_startproc
  add w0, w19, #220
  ret
  .cfi_endproc

## The entry of the table is in a register that functions preserve, and a
## destination calls a function that reads it.
  .globl _saved_register_in_callee
  .p2align 2
_saved_register_in_callee:
  .cfi_startproc
  stp x20, x19, [sp, #-32]!
  stp x29, x30, [sp, #16]
  add x29, sp, #16
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  .cfi_offset w19, -24
  .cfi_offset w20, -32
  cmp w0, #1
  b.hi Lsaved_default
  mov w8, w0
  adrp x9, Lsaved_entries@PAGE
  add x9, x9, Lsaved_entries@PAGEOFF
  adr x10, Lsaved_0
  ldrb w19, [x9, x8]
  add x10, x10, x19, lsl #2
  br x10
Lsaved_0:
  bl _reads_saved_register
  b Lsaved_done
Lsaved_1:
  mov w0, #221
  b Lsaved_done
Lsaved_default:
  mov w0, #-1
Lsaved_done:
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc

## A function that branches to an address that it has set, like the code
## that a linker inserts for a branch that does not reach its target. The
## code there reads the register with the entry of the table of its caller.
  .globl _branches_to_set_address
  .p2align 2
_branches_to_set_address:
  .cfi_startproc
  adrp x16, _reads_entry@PAGE
  add x16, x16, _reads_entry@PAGEOFF
  br x16
  .cfi_endproc

  .globl _entry_after_set_branch
  .p2align 2
_entry_after_set_branch:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  cmp w0, #1
  b.hi Lset_default
  mov w8, w0
  adrp x9, Lset_entries@PAGE
  add x9, x9, Lset_entries@PAGEOFF
  adr x10, Lset_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lset_0:
  bl _branches_to_set_address
  b Lset_done
Lset_1:
  mov w0, #231
  b Lset_done
Lset_default:
  mov w0, #-1
Lset_done:
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## A function with a jump table of its own. One of its destinations reads
## the w11 of the caller of the function.
  .globl _reads_entry_in_table
  .p2align 2
_reads_entry_in_table:
  .cfi_startproc
  cmp w1, #1
  b.hi Lcallee_table_default
  mov w12, w1
  adrp x13, Lcallee_table_entries@PAGE
  add x13, x13, Lcallee_table_entries@PAGEOFF
  adr x14, Lcallee_table_0
  ldrb w15, [x13, x12]
  add x14, x14, x15, lsl #2
  br x14
Lcallee_table_0:
  add w0, w11, #240
  ret
Lcallee_table_1:
  mov w0, #242
  ret
Lcallee_table_default:
  mov w0, #-1
  ret
  .cfi_endproc

  .globl _entry_in_callee_table
  .p2align 2
_entry_in_callee_table:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  cmp w0, #1
  b.hi Lin_table_default
  mov w8, w0
  adrp x9, Lin_table_entries@PAGE
  add x9, x9, Lin_table_entries@PAGEOFF
  adr x10, Lin_table_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lin_table_0:
  bl _reads_entry_in_table
  b Lin_table_done
Lin_table_1:
  mov w0, #241
  b Lin_table_done
Lin_table_default:
  mov w0, #-1
Lin_table_done:
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## A destination calls _chain_c, which is skipped as the size of its
## jump table is not known: the code that its branch leads to can be code
## that reads x13.
  .globl _entry_in_unknown_table
  .p2align 2
_entry_in_unknown_table:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  cmp w0, #1
  b.hi Lin_unknown_default
  mov w14, w0
  adrp x15, Lin_unknown_entries@PAGE
  add x15, x15, Lin_unknown_entries@PAGEOFF
  adr x12, Lin_unknown_0
  ldrb w13, [x15, x14]
  add x12, x12, x13, lsl #2
  br x12
Lin_unknown_0:
  mov w0, #0
  bl _chain_c
  b Lin_unknown_done
Lin_unknown_1:
  mov w0, #291
  b Lin_unknown_done
Lin_unknown_default:
  mov w0, #-1
Lin_unknown_done:
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## A function with a table of its own that is not one of the compiler: the
## entries are loaded without their sign. The function is skipped, and
## where its branch goes is not known.
  .globl _reads_entry_in_other_table
  .p2align 2
_reads_entry_in_other_table:
  .cfi_startproc
  cmp w1, #1
  b.hi Lother_table_default
  mov w12, w1
  adrp x13, Lother_table_entries@PAGE
  add x13, x13, Lother_table_entries@PAGEOFF
  adr x14, Lother_table_0
  ldr w15, [x13, x12, lsl #2]
  add x14, x14, x15
  br x14
Lother_table_0:
  add w0, w11, #300
  ret
Lother_table_1:
  mov w0, #302
  ret
Lother_table_default:
  mov w0, #-1
  ret
  .cfi_endproc

  .globl _entry_in_other_table
  .p2align 2
_entry_in_other_table:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  cmp w0, #1
  b.hi Lin_other_default
  mov w8, w0
  adrp x9, Lin_other_entries@PAGE
  add x9, x9, Lin_other_entries@PAGEOFF
  adr x10, Lin_other_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lin_other_0:
  bl _reads_entry_in_other_table
  b Lin_other_done
Lin_other_1:
  mov w0, #301
  b Lin_other_done
Lin_other_default:
  mov w0, #-1
Lin_other_done:
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## A destination calls a function through a register that the instructions
## before the call set to the address of the function, which reads the
## register with the entry. The linker replaces the two instructions of the
## second function by one and a nop.
.macro set_callee_function name, table, result, set, add
  .globl \name
  .p2align 2
\name:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  cmp w0, #1
  b.hi 3f
  mov w8, w0
  adrp x9, \table@PAGE
  add x9, x9, \table@PAGEOFF
  adr x10, 1f
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
1:
\set:
  adrp x12, _reads_entry@PAGE
\add:
  add x12, x12, _reads_entry@PAGEOFF
  blr x12
  b 4f
2:
  mov w0, #\result
  b 4f
3:
  mov w0, #-1
4:
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc
.endm

set_callee_function _entry_in_set_callee, Lset_callee_entries, 311, Lset_callee_adrp, Lset_callee_add
set_callee_function _entry_in_set_callee_short, Lset_callee_short_entries, 312, Lset_callee_short_adrp, Lset_callee_short_add
  .loh AdrpAdd Lset_callee_short_adrp, Lset_callee_short_add

## Two destinations share a call through a register: one sets the register
## to the address of a function that reads the register with the entry right
## before the call, the other one branches to the call with the address
## of another function.
  .globl _entry_in_shared_call
  .p2align 2
_entry_in_shared_call:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  cmp w0, #1
  b.hi Lshared_call_default
  mov w8, w0
  adrp x9, Lshared_call_entries@PAGE
  add x9, x9, Lshared_call_entries@PAGEOFF
  adr x10, Lshared_call_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lshared_call_0:
  adrp x12, _reads_entry@PAGE
  add x12, x12, _reads_entry@PAGEOFF
Lshared_call_site:
  blr x12
  b Lshared_call_done
Lshared_call_1:
  adrp x12, _keeps_registers@PAGE
  add x12, x12, _keeps_registers@PAGEOFF
  mov w0, #331
  b Lshared_call_site
Lshared_call_default:
  mov w0, #-1
Lshared_call_done:
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## A function with the trap of a breakpoint in the source, after which a
## debugger continues: the code there, which is reached in no other way, reads
## the register with the entry.
  .globl _reads_entry_after_trap
  .p2align 2
_reads_entry_after_trap:
  .cfi_startproc
  cbz w1, Lafter_trap_skip
  brk #0xf000
  add w0, w11, #320
  ret
Lafter_trap_skip:
  mov w0, #320
  ret
  .cfi_endproc

  .globl _entry_after_debugger_trap
  .p2align 2
_entry_after_debugger_trap:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  cmp w0, #1
  b.hi Ldebugger_default
  mov w8, w0
  adrp x9, Ldebugger_entries@PAGE
  add x9, x9, Ldebugger_entries@PAGEOFF
  adr x10, Ldebugger_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Ldebugger_0:
  mov w1, #0
  bl _reads_entry_after_trap
  b Ldebugger_done
Ldebugger_1:
  mov w0, #321
  b Ldebugger_done
Ldebugger_default:
  mov w0, #-1
Ldebugger_done:
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## Functions that use the x20 of their caller, a register that functions
## preserve, in a store to the stack that does not save the register: as an
## index, and as a value that is stored after the frame record, where the
## arguments of calls are.
  .globl _index_on_stack
  .p2align 2
_index_on_stack:
  .cfi_startproc
  sub sp, sp, #16
  .cfi_def_cfa_offset 16
  mov w9, #250
  strb w9, [sp, x20]
  ldrb w0, [sp]
  add sp, sp, #16
  ret
  .cfi_endproc

  .globl _stores_on_stack
  .p2align 2
_stores_on_stack:
  .cfi_startproc
  sub sp, sp, #32
  stp x29, x30, [sp, #16]
  add x29, sp, #16
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  str x20, [sp]
  ldr x0, [sp]
  add w0, w0, #260
  ldp x29, x30, [sp, #16]
  add sp, sp, #32
  ret
  .cfi_endproc

## Saves x20 where it sets up its frame, after a check, gives it another
## value and restores it.
  .globl _saves_register
  .p2align 2
_saves_register:
  .cfi_startproc
  cbnz w0, Lsaves_early
  stp x20, x19, [sp, #-32]!
  stp x29, x30, [sp, #16]
  add x29, sp, #16
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  .cfi_offset w19, -24
  .cfi_offset w20, -32
  mov w20, #270
  mov w0, w20
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
Lsaves_early:
  mov w0, #270
  ret
  .cfi_endproc

.macro saved_register_function name, callee, result
  .globl \name
  .p2align 2
\name:
  .cfi_startproc
  stp x20, x19, [sp, #-32]!
  stp x29, x30, [sp, #16]
  add x29, sp, #16
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  .cfi_offset w19, -24
  .cfi_offset w20, -32
  cmp w0, #1
  b.hi 3f
  mov w8, w0
  adrp x9, 9f@PAGE
  add x9, x9, 9f@PAGEOFF
  adr x19, 1f
  ldrb w20, [x9, x8]
  add x19, x19, x20, lsl #2
  br x19
1:
  bl \callee
  b 4f
2:
  mov w0, #\result
  b 4f
3:
  mov w0, #-1
4:
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc
  .section __TEXT,__const
9:
  .byte (1b - 1b) >> 2
  .byte (2b - 1b) >> 2
  .text
.endm

saved_register_function _saved_register_as_index, _index_on_stack, 251
saved_register_function _saved_register_stored, _stores_on_stack, 261
## The function that is called saves the register: this is not a use of it.
saved_register_function _saved_register_saved, _saves_register, 271

## Nothing limits the indexes of these three functions. The table of _chain_a
## ends where that of _chain_b starts, that one where that of _chain_c
## starts, and that one where the table of _entry_to_end starts, a function
## whose table could not be read. So it is not known where the table of
## _chain_c ends, _chain_c does not show where that of _chain_b ends, and
## _chain_b not where that of _chain_a ends: all three are skipped.
.macro chain_function name, table, first, second
  .globl \name
  .p2align 2
\name:
  .cfi_startproc
  mov w8, w0
  adrp x9, \table@PAGE
  add x9, x9, \table@PAGEOFF
  adr x10, 1f
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
1:
  mov w0, #\first
  ret
2:
  mov w0, #\second
  ret
  .cfi_endproc
.endm

chain_function _chain_a, Lchain_a_entries, 281, 282
chain_function _chain_b, Lchain_b_entries, 283, 284
chain_function _chain_c, Lchain_c_entries, 285, 286

## A function that sets its return address to an address inside itself and
## branches to a helper, which returns there: into the code of the input,
## which stays where it is, and which reads the register with the entry.
  .globl _returns_into_input
  .p2align 2
_returns_into_input:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  cmp w0, #1
  b.hi Linto_input_default
  mov w8, w0
  adrp x9, Linto_input_entries@PAGE
  add x9, x9, Linto_input_entries@PAGEOFF
  adr x10, Linto_input_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Linto_input_0:
  adr x30, Linto_input_after
  b _keeps_registers
Linto_input_after:
  add w0, w11, #340
  b Linto_input_done
Linto_input_1:
  mov w0, #341
  b Linto_input_done
Linto_input_default:
  mov w0, #-1
Linto_input_done:
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## A function whose code in the input is entered in the middle by another
## function, which sets the return address to an address inside it and
## branches to its start. The destinations of the branch return there, to
## code that reads both registers of the branch.
  .globl _entered_in_middle
  .p2align 2
_entered_in_middle:
  .cfi_startproc
  cmp w0, #1
  b.hi Lmiddle_default
  mov w8, w0
  adrp x9, Lmiddle_entries@PAGE
  add x9, x9, Lmiddle_entries@PAGEOFF
  adr x10, Lmiddle_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lmiddle_0:
  mov w0, #380
  ret
Lmiddle_1:
  mov w0, #381
  ret
Lmiddle_default:
  mov w0, #-1
  ret
Lmiddle_after:
  add w0, w0, w11
  sub x10, x10, x13
  add w0, w0, w10
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

  .globl _enters_middle
  .p2align 2
_enters_middle:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  adr x13, Lmiddle_0
  mov x10, x13
  mov w11, #0
  adr x30, Lmiddle_after
  b _entered_in_middle
  .cfi_endproc

## A destination calls a function through a pointer in data. Such a
## function can read x8, the register with the address of a result that is
## returned in memory, which has the entry of the table here.
  .globl _reads_result_address
  .p2align 2
_reads_result_address:
  .cfi_startproc
  add w0, w8, #400
  ret
  .cfi_endproc

  .globl _entry_as_result_address
  .p2align 2
_entry_as_result_address:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  cmp w0, #1
  b.hi Lresult_default
  mov w12, w0
  adrp x9, Lresult_entries@PAGE
  add x9, x9, Lresult_entries@PAGEOFF
  adr x10, Lresult_0
  ldrb w8, [x9, x12]
  add x10, x10, x8, lsl #2
  br x10
Lresult_0:
  adrp x13, Lresult_pointer@PAGE
  ldr x13, [x13, Lresult_pointer@PAGEOFF]
  blr x13
  b Lresult_done
Lresult_1:
  mov w0, #401
  b Lresult_done
Lresult_default:
  mov w0, #-1
Lresult_done:
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## A destination calls a function that moves its return address past the
## two instructions which give the register with the entry a new value.
  .globl _skips_two
  .p2align 2
_skips_two:
  .cfi_startproc
  add x30, x30, #8
  ret
  .cfi_endproc

  .globl _return_address_changed
  .p2align 2
_return_address_changed:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  cmp w0, #1
  b.hi Lchanged_default
  mov w8, w0
  adrp x9, Lchanged_entries@PAGE
  add x9, x9, Lchanged_entries@PAGEOFF
  adr x10, Lchanged_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lchanged_0:
  bl _skips_two
  mov w11, #7
  mov w11, #9
  add w0, w11, #410
  b Lchanged_done
Lchanged_1:
  mov w0, #411
  b Lchanged_done
Lchanged_default:
  mov w0, #-1
Lchanged_done:
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## A destination calls a function through a pointer in data. Such a
## function can take an argument in a register that functions preserve:
## there are calling conventions that pass a context that way. Here the
## register has the entry of the table.
  .globl _reads_context
  .p2align 2
_reads_context:
  .cfi_startproc
  add w0, w20, #420
  ret
  .cfi_endproc

  .globl _entry_as_context
  .p2align 2
_entry_as_context:
  .cfi_startproc
  stp x20, x19, [sp, #-32]!
  stp x29, x30, [sp, #16]
  add x29, sp, #16
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  .cfi_offset w19, -24
  .cfi_offset w20, -32
  cmp w0, #1
  b.hi Lcontext_default
  mov w8, w0
  adrp x9, Lcontext_entries@PAGE
  add x9, x9, Lcontext_entries@PAGEOFF
  adr x19, Lcontext_0
  ldrb w20, [x9, x8]
  add x19, x19, x20, lsl #2
  br x19
Lcontext_0:
  adrp x13, Lcontext_pointer@PAGE
  ldr x13, [x13, Lcontext_pointer@PAGEOFF]
  blr x13
  b Lcontext_done
Lcontext_1:
  mov w0, #421
  b Lcontext_done
Lcontext_default:
  mov w0, #-1
Lcontext_done:
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc

## Functions that pass on the x20 of their caller as an argument on the
## stack: pushed, and stored after the instruction that makes room.
  .globl _pushes_argument
  .p2align 2
_pushes_argument:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  str x20, [sp, #-16]!
  ldr x0, [sp], #16
  add w0, w0, #350
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

  .globl _stores_argument
  .p2align 2
_stores_argument:
  .cfi_startproc
  sub sp, sp, #16
  .cfi_def_cfa_offset 16
  str x20, [sp]
  ldr x0, [sp]
  add w0, w0, #360
  add sp, sp, #16
  ret
  .cfi_endproc

saved_register_function _saved_register_pushed, _pushes_argument, 351
saved_register_function _saved_register_as_argument, _stores_argument, 361

## A destination branches to a function through a register that is set two
## instructions before the branch, with the end of the frame between.
  .globl _entry_after_far_set_branch
  .p2align 2
_entry_after_far_set_branch:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  cmp w0, #1
  b.hi Lfar_set_default
  mov w8, w0
  adrp x9, Lfar_set_entries@PAGE
  add x9, x9, Lfar_set_entries@PAGEOFF
  adr x10, Lfar_set_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lfar_set_0:
  adrp x16, _reads_entry@PAGE
  add x16, x16, _reads_entry@PAGEOFF
  ldp x29, x30, [sp], #16
  br x16
Lfar_set_1:
  mov w0, #371
  b Lfar_set_done
Lfar_set_default:
  mov w0, #-1
Lfar_set_done:
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## Sets the two registers of the branches of its callers, like the code that
## the compiler moves out of functions to share it.
  .globl _sets_entry
  .p2align 2
_sets_entry:
  .cfi_startproc
  mov w11, #200
  mov w10, #1
  ret
  .cfi_endproc

## Sets them in a function that it branches to.
  .globl _sets_entry_later
  .p2align 2
_sets_entry_later:
  .cfi_startproc
  b _sets_entry
  .cfi_endproc

## Does not return: it ends in the call to a function that does not.
  .globl _fails
  .p2align 2
_fails:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  bl _abort
  .cfi_endproc

## The destinations call functions that give the registers of the branch new
## values before the registers are read, and a function that does not
## return: no instruction reads what the branch leaves in them.
  .globl _entry_overwritten
  .p2align 2
_entry_overwritten:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  cmp w0, #2
  b.hi Loverwritten_default
  mov w8, w0
  adrp x9, Loverwritten_entries@PAGE
  add x9, x9, Loverwritten_entries@PAGEOFF
  adr x10, Loverwritten_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Loverwritten_0:
  bl _sets_entry
  add w0, w11, w10
  b Loverwritten_done
Loverwritten_1:
  bl _sets_entry_later
  add w0, w11, w10, lsl #1
  b Loverwritten_done
Loverwritten_2:
  bl _fails
Loverwritten_default:
  mov w0, #-1
Loverwritten_done:
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## The second index is compared with the number of entries on one of the two
## paths to the second branch: the other one is an entry of the first table.
  .globl _unchecked_path
  .p2align 2
_unchecked_path:
  .cfi_startproc
  cmp w0, #1
  b.hi Lpath_default
  mov w8, w0
  adrp x9, Lpath_entries_a@PAGE
  add x9, x9, Lpath_entries_a@PAGEOFF
  adr x10, Lpath_a0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lpath_a0:
  cmp w1, #1
  b.hi Lpath_default
Lpath_a1:
  mov w8, w1
  adrp x9, Lpath_entries_b@PAGE
  add x9, x9, Lpath_entries_b@PAGEOFF
  adr x10, Lpath_b0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lpath_b0:
  mov w0, #31
  ret
Lpath_b1:
  mov w0, #32
  ret
Lpath_default:
  mov w0, #-1
  ret
  .cfi_endproc

## Nothing limits the index, and what follows the two entries of the table
## looks like an entry for an instruction of the branch.
  .globl _entry_into_branch
  .p2align 2
_entry_into_branch:
  .cfi_startproc
  mov w8, w0
  adrp x9, Lentry_entries@PAGE
  add x9, x9, Lentry_entries@PAGEOFF
Lentry_base:
  adr x10, Lentry_base
Lentry_load:
  ldrsw x11, [x9, x8, lsl #2]
  add x10, x10, x11
  br x10
Lentry_0:
  mov w0, #41
  ret
Lentry_1:
  mov w0, #42
  ret
  .cfi_endproc

## The program can change the table.
  .globl _writable_table
  .p2align 2
_writable_table:
  .cfi_startproc
  cmp w0, #1
  b.hi Lwritable_default
  mov w8, w0
  adrp x9, Lwritable_entries@PAGE
  add x9, x9, Lwritable_entries@PAGEOFF
  adr x10, Lwritable_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lwritable_0:
  mov w0, #51
  ret
Lwritable_1:
  mov w0, #52
  ret
Lwritable_default:
  mov w0, #-1
  ret
  .cfi_endproc

## Nothing limits the index, and what follows the two entries of the table looks
## like an entry for an instruction of _same_unwind. The unwind table has one
## entry for both functions, which does not show whether they are parts of one
## function that has a symbol in the middle.
  .globl _unknown_size
  .p2align 2
_unknown_size:
  .cfi_startproc
  adrp x9, Lsize_entries@PAGE
  add x9, x9, Lsize_entries@PAGEOFF
  adr x10, Lsize_0
  ldrb w11, [x9, x0]
  add x10, x10, x11, lsl #2
  br x10
Lsize_0:
  mov w0, #61
  ret
Lsize_1:
  mov w0, #62
  ret
Lsize_end:
  .cfi_endproc

  .globl _same_unwind
  .p2align 2
_same_unwind:
  .cfi_startproc
  add w0, w0, #1
  add w0, w0, #1
  ret
  .cfi_endproc

## The last entry of the table is the end of the function, which the compiler
## generates for a case that it knows the index never selects. Such an entry
## does not show whether the table continues after it.
  .globl _entry_to_end
  .p2align 2
_entry_to_end:
  .cfi_startproc
  cmp w0, #2
  b.hi Lend_default
  mov w8, w0
  adrp x9, Lend_entries@PAGE
  add x9, x9, Lend_entries@PAGEOFF
  adr x10, Lend_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lend_0:
  mov w0, #81
  ret
Lend_1:
  mov w0, #82
  ret
Lend_default:
  mov w0, #-1
  ret
Lend_end:
  .cfi_endproc

## The index is compared with the number of the fourth entry, and what
## follows the second entry is not an entry.
  .globl _limit_past_table
  .p2align 2
_limit_past_table:
  .cfi_startproc
  mov w8, w0
  cmp x8, #3
  b.hi Llimit_default
  adrp x9, Llimit_entries@PAGE
  add x9, x9, Llimit_entries@PAGEOFF
Llimit_base:
  adr x10, Llimit_base
  ldrsw x11, [x9, x8, lsl #2]
  add x10, x10, x11
  br x10
Llimit_0:
  mov w0, #91
  ret
Llimit_1:
  mov w0, #92
  ret
Llimit_default:
  mov w0, #-1
  ret
  .cfi_endproc

## A destination ends with the call to a function and nothing after it:
## execution continues in what follows the function, which can read the
## register that the callee preserves.
  .globl _call_at_end
  .p2align 2
_call_at_end:
  .cfi_startproc
  stp x20, x19, [sp, #-32]!
  .cfi_def_cfa_offset 32
  stp x29, x30, [sp, #16]
  add x29, sp, #16
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  .cfi_offset w19, -24
  .cfi_offset w20, -32
  cmp w0, #1
  b.hi Lcall_default
  mov w8, w0
  adrp x9, Lcall_entries@PAGE
  add x9, x9, Lcall_entries@PAGEOFF
  adr x10, Lcall_0
  ldrb w19, [x9, x8]
  add x10, x10, x19, lsl #2
  br x10
Lcall_0:
  mov w0, #10
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
Lcall_default:
  mov w0, #-1
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
Lcall_1:
  bl _same_unwind
  .cfi_endproc

  .globl _after_call_at_end
  .p2align 2
_after_call_at_end:
  .cfi_startproc
  add w0, w0, w19
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc

## Nothing limits the index, and the table ends where the table of _entry_to_end
## starts, a function whose table could not be read: what is assumed to be the
## address of its table says nothing about where this one ends.
  .globl _ends_at_unknown_table
  .p2align 2
_ends_at_unknown_table:
  .cfi_startproc
  mov w8, w0
  adrp x9, Lunknown_end_entries@PAGE
  add x9, x9, Lunknown_end_entries@PAGEOFF
  adr x10, Lunknown_end_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lunknown_end_0:
  mov w0, #131
  ret
Lunknown_end_1:
  mov w0, #132
  ret
  .cfi_endproc

## Nothing limits the index, and the table ends where the table of
## _address_on_one_path starts, whose address the control flow graph of that
## function does not confirm.
  .globl _ends_at_unconfirmed_table
  .p2align 2
_ends_at_unconfirmed_table:
  .cfi_startproc
  mov w8, w0
  adrp x9, Lunconfirmed_end_entries@PAGE
  add x9, x9, Lunconfirmed_end_entries@PAGEOFF
  adr x10, Lunconfirmed_end_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lunconfirmed_end_0:
  mov w0, #161
  ret
Lunconfirmed_end_1:
  mov w0, #162
  ret
  .cfi_endproc

## Nothing limits the index, and the entries of two bytes end one byte before
## the table of _odd_table: a table does not start in the middle of
## an entry of another one.
  .globl _ends_in_entry
  .p2align 2
_ends_in_entry:
  .cfi_startproc
  mov w8, w0
  adrp x9, Lin_entry_entries@PAGE
  add x9, x9, Lin_entry_entries@PAGEOFF
  adr x10, Lin_entry_0
  ldrh w11, [x9, x8, lsl #1]
  add x10, x10, x11, lsl #2
  br x10
Lin_entry_0:
  mov w0, #141
  ret
Lin_entry_1:
  mov w0, #142
  ret
  .cfi_endproc

  .globl _odd_table
  .p2align 2
_odd_table:
  .cfi_startproc
  cmp w0, #1
  b.hi Lodd_default
  mov w8, w0
  adrp x9, Lodd_entries@PAGE
  add x9, x9, Lodd_entries@PAGEOFF
  adr x10, Lodd_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lodd_0:
  mov w0, #151
  ret
Lodd_1:
  mov w0, #152
  ret
Lodd_default:
  mov w0, #-1
  ret
  .cfi_endproc

## The register that has the entry of the table passes an argument to a
## function that the destinations call.
  .globl _argument_used
  .p2align 2
_argument_used:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  .cfi_def_cfa_offset 16
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  cmp w0, #1
  b.hi Largument_default
  mov w8, w0
  adrp x9, Largument_entries@PAGE
  add x9, x9, Largument_entries@PAGEOFF
  adr x10, Largument_0
  ldrb w0, [x9, x8]
  add x10, x10, x0, lsl #2
  br x10
Largument_0:
  bl _same_unwind
  b Largument_exit
Largument_1:
  bl _same_unwind
Largument_exit:
  ldp x29, x30, [sp], #16
  ret
Largument_default:
  mov w0, #-1
  b Largument_exit
  .cfi_endproc

## A supervisor call changes registers and flags by rules of its own.
  .globl _supervisor_call
  .p2align 2
_supervisor_call:
  .cfi_startproc
  cbz w1, Lsupervisor_skip
  svc #0x80
Lsupervisor_skip:
  cmp w0, #1
  b.hi Lsupervisor_default
  mov w8, w0
  adrp x9, Lsupervisor_entries@PAGE
  add x9, x9, Lsupervisor_entries@PAGEOFF
  adr x10, Lsupervisor_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lsupervisor_0:
  mov w0, #101
  ret
Lsupervisor_1:
  mov w0, #102
  ret
Lsupervisor_default:
  mov w0, #-1
  ret
  .cfi_endproc

## The register has the address of the table on one of the two paths to the
## branch.
  .globl _address_on_one_path
  .p2align 2
_address_on_one_path:
  .cfi_startproc
  cbz w1, Lone_other
  adrp x9, Lone_entries@PAGE
  add x9, x9, Lone_entries@PAGEOFF
  b Lone_join
Lone_other:
  mov x9, x2
Lone_join:
  cmp w0, #1
  b.hi Lone_default
  mov w8, w0
  adr x10, Lone_0
  ldrb w11, [x9, x8]
  add x10, x10, x11, lsl #2
  br x10
Lone_0:
  mov w0, #111
  ret
Lone_1:
  mov w0, #112
  ret
Lone_default:
  mov w0, #-1
  ret
  .cfi_endproc

## A table after the code of its function that ends with zero, an entry for
## the instruction that sets the base. What the linker recorded as the start
## of a function there is shorter than the table.
  .globl _zero_entry
  .p2align 2
_zero_entry:
  .cfi_startproc
  mov w8, w0
  cmp x8, #2
  b.hi Lzero_default
  adrp x9, lzero_entries@PAGE
  add x9, x9, lzero_entries@PAGEOFF
Lzero_base:
  adr x10, Lzero_base
  ldrsw x11, [x9, x8, lsl #2]
  add x10, x10, x11
  br x10
Lzero_0:
  mov w0, #121
  ret
Lzero_1:
  mov w0, #122
  ret
Lzero_default:
  mov w0, #-1
  ret
  .cfi_endproc
  .p2align 2
lzero_entries:
  .long Lzero_0 - Lzero_base
  .long Lzero_1 - Lzero_base
  .long 0

## The branch that the compiler generates with -faarch64-jump-table-hardening.
  .globl _hardened
  .p2align 2
_hardened:
  .cfi_startproc
  mov w16, w0
  cmp x16, #2
  csel x16, x16, xzr, ls
  adrp x17, Lhardened_entries@PAGE
  add x17, x17, Lhardened_entries@PAGEOFF
  ldrsw x16, [x17, x16, lsl #2]
Lhardened_base:
  adr x17, Lhardened_base
  add x16, x17, x16
  br x16
Lhardened_0:
  mov w0, #71
  ret
Lhardened_1:
  mov w0, #72
  ret
Lhardened_2:
  mov w0, #73
  ret
  .cfi_endproc

  .section __TEXT,__const
  .globl _unknown_table_entries
_unknown_table_entries:
  .byte (Lunknown_0 - Lunknown_0) >> 2
  .byte (Lunknown_1 - Lunknown_0) >> 2
Lshared_entries:
  .byte (Lshared_0 - Lshared_0) >> 2
  .byte (Lshared_1 - Lshared_0) >> 2
Lscratch_entries:
  .byte (Lscratch_0 - Lscratch_0) >> 2
  .byte (Lscratch_1 - Lscratch_0) >> 2
Lreturned_entries:
  .byte (Lreturned_0 - Lreturned_0) >> 2
  .byte (Lreturned_1 - Lreturned_0) >> 2
Largument_entries:
  .byte (Largument_0 - Largument_0) >> 2
  .byte (Largument_1 - Largument_0) >> 2
Lsupervisor_entries:
  .byte (Lsupervisor_0 - Lsupervisor_0) >> 2
  .byte (Lsupervisor_1 - Lsupervisor_0) >> 2
Lunconfirmed_end_entries:
  .byte (Lunconfirmed_end_0 - Lunconfirmed_end_0) >> 2
  .byte (Lunconfirmed_end_1 - Lunconfirmed_end_0) >> 2
Lone_entries:
  .byte (Lone_0 - Lone_0) >> 2
  .byte (Lone_1 - Lone_0) >> 2
Lcall_entries:
  .byte (Lcall_0 - Lcall_0) >> 2
  .byte (Lcall_1 - Lcall_0) >> 2
Lpassed_entries:
  .byte (Lpassed_0 - Lpassed_0) >> 2
  .byte (Lpassed_1 - Lpassed_0) >> 2
Lpath_entries_a:
  .byte (Lpath_a0 - Lpath_a0) >> 2
  .byte (Lpath_a1 - Lpath_a0) >> 2
Lpath_entries_b:
  .byte (Lpath_b0 - Lpath_b0) >> 2
  .byte (Lpath_b1 - Lpath_b0) >> 2
  .p2align 2
Lhardened_entries:
  .long Lhardened_0 - Lhardened_base
  .long Lhardened_1 - Lhardened_base
  .long Lhardened_2 - Lhardened_base
Llimit_entries:
  .long Llimit_0 - Llimit_base
  .long Llimit_1 - Llimit_base
  .long 2
  .long 2
Lentry_entries:
  .long Lentry_0 - Lentry_base
  .long Lentry_1 - Lentry_base
  .long Lentry_load - Lentry_base
Lunknown_end_entries:
  .byte (Lunknown_end_0 - Lunknown_end_0) >> 2
  .byte (Lunknown_end_1 - Lunknown_end_0) >> 2
Lchain_a_entries:
  .byte 0
  .byte 2
Lchain_b_entries:
  .byte 0
  .byte 2
Lchain_c_entries:
  .byte 0
  .byte 2
Lend_entries:
  .byte (Lend_0 - Lend_0) >> 2
  .byte (Lend_1 - Lend_0) >> 2
  .byte (Lend_end - Lend_0) >> 2
Lsize_entries:
  .byte (Lsize_0 - Lsize_0) >> 2
  .byte (Lsize_1 - Lsize_0) >> 2
## The second instruction of _same_unwind.
  .byte ((Lsize_end - Lsize_0) >> 2) + 1

  .p2align 1
Lin_entry_entries:
  .short (Lin_entry_0 - Lin_entry_0) >> 2
  .short (Lin_entry_1 - Lin_entry_0) >> 2
  .byte 0
Lodd_entries:
  .byte (Lodd_0 - Lodd_0) >> 2
  .byte (Lodd_1 - Lodd_0) >> 2
Lafter_entries:
  .byte (Lafter_0 - Lafter_0) >> 2
  .byte (Lafter_1 - Lafter_0) >> 2
Lcallee_entries:
  .byte (Lcallee_0 - Lcallee_0) >> 2
  .byte (Lcallee_1 - Lcallee_0) >> 2
Ltail_entries:
  .byte (Ltail_0 - Ltail_0) >> 2
  .byte (Ltail_1 - Ltail_0) >> 2
Lpointer_entries:
  .byte (Lpointer_0 - Lpointer_0) >> 2
  .byte (Lpointer_1 - Lpointer_0) >> 2
Lsaved_entries:
  .byte (Lsaved_0 - Lsaved_0) >> 2
  .byte (Lsaved_1 - Lsaved_0) >> 2
Lset_entries:
  .byte (Lset_0 - Lset_0) >> 2
  .byte (Lset_1 - Lset_0) >> 2
Lcallee_table_entries:
  .byte (Lcallee_table_0 - Lcallee_table_0) >> 2
  .byte (Lcallee_table_1 - Lcallee_table_0) >> 2
Lin_table_entries:
  .byte (Lin_table_0 - Lin_table_0) >> 2
  .byte (Lin_table_1 - Lin_table_0) >> 2
Lin_unknown_entries:
  .byte (Lin_unknown_0 - Lin_unknown_0) >> 2
  .byte (Lin_unknown_1 - Lin_unknown_0) >> 2
Lin_other_entries:
  .byte (Lin_other_0 - Lin_other_0) >> 2
  .byte (Lin_other_1 - Lin_other_0) >> 2
Lset_callee_entries:
  .byte 0
  .byte 4
Lset_callee_short_entries:
  .byte 0
  .byte 4
Lcontext_entries:
  .byte (Lcontext_0 - Lcontext_0) >> 2
  .byte (Lcontext_1 - Lcontext_0) >> 2
Lresult_entries:
  .byte (Lresult_0 - Lresult_0) >> 2
  .byte (Lresult_1 - Lresult_0) >> 2
Lchanged_entries:
  .byte (Lchanged_0 - Lchanged_0) >> 2
  .byte (Lchanged_1 - Lchanged_0) >> 2
Lmiddle_entries:
  .byte (Lmiddle_0 - Lmiddle_0) >> 2
  .byte (Lmiddle_1 - Lmiddle_0) >> 2
Linto_input_entries:
  .byte (Linto_input_0 - Linto_input_0) >> 2
  .byte (Linto_input_1 - Linto_input_0) >> 2
Lfar_set_entries:
  .byte (Lfar_set_0 - Lfar_set_0) >> 2
  .byte (Lfar_set_1 - Lfar_set_0) >> 2
Lshared_call_entries:
  .byte (Lshared_call_0 - Lshared_call_0) >> 2
  .byte (Lshared_call_1 - Lshared_call_0) >> 2
Ldebugger_entries:
  .byte (Ldebugger_0 - Ldebugger_0) >> 2
  .byte (Ldebugger_1 - Ldebugger_0) >> 2
  .p2align 2
Lother_table_entries:
  .long Lother_table_0 - Lother_table_0
  .long Lother_table_1 - Lother_table_0
Loverwritten_entries:
  .byte (Loverwritten_0 - Loverwritten_0) >> 2
  .byte (Loverwritten_1 - Loverwritten_0) >> 2
  .byte (Loverwritten_2 - Loverwritten_0) >> 2

  .section __DATA,__data
  .p2align 3
Lresult_pointer:
  .quad _reads_result_address
Lcontext_pointer:
  .quad _reads_context
Lwritable_entries:
  .byte (Lwritable_0 - Lwritable_0) >> 2
  .byte (Lwritable_1 - Lwritable_0) >> 2

.subsections_via_symbols
