## Check that BOLT reports an exception table (LSDA) that it cannot read: a
## call site table that cannot be read to its end, a list of actions without
## an end, an encoding that it cannot decode and a landing pad that is outside
## of all functions. Two call sites that share a list of actions are accepted.

# REQUIRES: system-linux

## A call site table that is larger than what is left of the section.
# RUN: llvm-mc -filetype=obj -triple x86_64-unknown-linux \
# RUN:   --defsym CASE=1 %s -o %t.1.o
# RUN: ld.lld --no-pie %t.1.o -o %t.1.exe -q -e _start
# RUN: not llvm-bolt %t.1.exe -o %t.1.bolt 2>&1 \
# RUN:   | FileCheck %s --check-prefix=CHECK-CALL-SITES
# CHECK-CALL-SITES: BOLT-ERROR: the call site table cannot be read to its end
# CHECK-CALL-SITES-SAME: (LSDA at 0x{{[0-9a-f]+}} for function _start)

## An action whose next action is the action itself.
# RUN: llvm-mc -filetype=obj -triple x86_64-unknown-linux \
# RUN:   --defsym CASE=2 %s -o %t.2.o
# RUN: ld.lld --no-pie %t.2.o -o %t.2.exe -q -e _start
# RUN: not llvm-bolt %t.2.exe -o %t.2.bolt 2>&1 \
# RUN:   | FileCheck %s --check-prefix=CHECK-ACTIONS
# CHECK-ACTIONS: BOLT-ERROR: a list of actions has no end

## An encoding of the call sites that is not defined.
# RUN: llvm-mc -filetype=obj -triple x86_64-unknown-linux \
# RUN:   --defsym CASE=3 %s -o %t.3.o
# RUN: ld.lld --no-pie %t.3.o -o %t.3.exe -q -e _start
# RUN: not llvm-bolt %t.3.exe -o %t.3.bolt 2>&1 \
# RUN:   | FileCheck %s --check-prefix=CHECK-CALL-SITE-ENCODING
# CHECK-CALL-SITE-ENCODING: BOLT-ERROR: unsupported CallSiteEncoding: 5

## Types that are relative to the start of the data (DW_EH_PE_datarel).
# RUN: llvm-mc -filetype=obj -triple x86_64-unknown-linux \
# RUN:   --defsym CASE=4 %s -o %t.4.o
# RUN: ld.lld --no-pie %t.4.o -o %t.4.exe -q -e _start
# RUN: not llvm-bolt %t.4.exe -o %t.4.bolt 2>&1 \
# RUN:   | FileCheck %s --check-prefix=CHECK-TYPE-ENCODING
# CHECK-TYPE-ENCODING: BOLT-ERROR: unsupported TTypeEncoding: 59

## When the tables are printed, the type is shown as a placeholder and the
## same error follows.
# RUN: not llvm-bolt %t.4.exe -o %t.4.bolt -print-exceptions 2>&1 \
# RUN:   | FileCheck %s --check-prefix=CHECK-PRINT \
# RUN:     --implicit-check-not=BOLT-ERROR:
# CHECK-PRINT: catch type <unsupported encoding>
# CHECK-PRINT: BOLT-ERROR: unsupported TTypeEncoding: 59

## A landing pad that is outside of all functions.
# RUN: llvm-mc -filetype=obj -triple x86_64-unknown-linux \
# RUN:   --defsym CASE=5 %s -o %t.5.o
# RUN: ld.lld --no-pie %t.5.o -o %t.5.exe -q -e _start
# RUN: not llvm-bolt %t.5.exe -o %t.5.bolt 2>&1 \
# RUN:   | FileCheck %s --check-prefix=CHECK-LANDING-PAD
# CHECK-LANDING-PAD: BOLT-ERROR: a landing pad is outside of all functions

## Two call sites that share a list of actions.
# RUN: llvm-mc -filetype=obj -triple x86_64-unknown-linux \
# RUN:   --defsym CASE=6 %s -o %t.6.o
# RUN: ld.lld --no-pie %t.6.o -o %t.6.exe -q -e _start
# RUN: llvm-bolt %t.6.exe -o %t.6.bolt -print-exceptions \
# RUN:   | FileCheck %s --check-prefix=CHECK-SHARED
# CHECK-SHARED: Call Site: {{.*}} action entry: 0x1
# CHECK-SHARED: actions: (0, 0) cleanup
# CHECK-SHARED: Call Site: {{.*}} action entry: 0x1
# CHECK-SHARED: actions: (0, 0) cleanup

  .text
  .globl foo
  .type foo, @function
foo:
  .cfi_startproc
  ret
  .cfi_endproc
  .size foo, .-foo

  .globl _start
  .type _start, @function
_start:
.Lfunc_begin0:
  .cfi_startproc
  .cfi_lsda 27, .Lexception0
  nop
.Ltmp0:
  call foo
.Ltmp1:
  call foo
.Ltmp2:
  ret
.LLP0:
  ret
  .cfi_endproc
.Lfunc_end0:
  .size _start, .Lfunc_end0-_start

  .section .gcc_except_table,"a",@progbits
  .p2align 2
.Lexception0:
  .byte 0xff                            # No base of the landing pads.
.if CASE == 4
  .byte 0x3b                            # Types: datarel, sdata4.
  .uleb128 .Lttbase0-.Lttbaseref0
.Lttbaseref0:
.else
  .byte 0xff                            # No types.
.endif
.if CASE == 3
  .byte 0x05                            # Call sites: not an encoding.
.else
  .byte 0x01                            # Call sites: ULEB128.
.endif
.if CASE == 1
  .uleb128 8                            # Two records, one follows.
.else
  .uleb128 .Lcst_end0-.Lcst_begin0
.endif
.Lcst_begin0:
  .uleb128 .Ltmp0-.Lfunc_begin0         # Start of the range.
  .uleb128 .Ltmp1-.Ltmp0                # Size of the range.
.if CASE == 5
  .uleb128 0x100000                     # Landing pad: no code is there.
.else
  .uleb128 .LLP0-.Lfunc_begin0          # Landing pad.
.endif
.if CASE == 2 || CASE == 4 || CASE == 6
  .uleb128 1                            # The first action.
.else
  .uleb128 0                            # No action.
.endif
.if CASE == 6
  .uleb128 .Ltmp1-.Lfunc_begin0         # Start of the second range.
  .uleb128 .Ltmp2-.Ltmp1                # Size of the range.
  .uleb128 .LLP0-.Lfunc_begin0          # Landing pad.
  .uleb128 1                            # The first action again.
.endif
.Lcst_end0:
.if CASE == 2
  .byte 0                               # Cleanup.
  .byte 0x7f                            # Next: one byte back.
.endif
.if CASE == 6
  .byte 0                               # Cleanup.
  .byte 0                               # No next action.
.endif
.if CASE == 4
  .byte 1                               # Catch the type 1.
  .byte 0                               # No next action.
  .p2align 2
  .long 0                               # Type 1.
.Lttbase0:
.endif
