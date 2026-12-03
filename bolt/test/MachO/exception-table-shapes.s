## Check that a function of an arm64 Mach-O executable is skipped if its
## exception table is valid where it is and would mean something else for
## new code. The table of new code is after the pointers to the types that
## it refers to, so the offset of a type has to be a signed one. BOLT gives
## the landing pad of a range of the table to the calls that start in it,
## while the runtime looks for the byte before the return address: the
## two agree for a range of whole instructions.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %clang %macho_cflags -O2 -x c++ -c \
# RUN:   %S/Inputs/exception-table-shapes-main.cpp -o %t.main.o
# RUN: %macho_lld -lc++abi %t.o %t.main.o -o %t.exe
# RUN: llvm-bolt %t.exe -o %t.bolt -v=2 | FileCheck %s
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe | FileCheck %s --check-prefix=OUTPUT %}
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.bolt | FileCheck %s --check-prefix=OUTPUT %}

# CHECK-DAG: BOLT-INFO: _unsigned_types is skipped: unsupported exception table
# CHECK-DAG: BOLT-INFO: _partial_range is skipped: unsupported exception table
# CHECK:     BOLT-INFO: 3 out of 5 functions ({{.*}}% of the code) were optimized

# OUTPUT: 110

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

## Returns 1 if the call to thrower throws an int, 0 if it returns.
.macro CATCHER name, table
  .globl \name
  .p2align 2
\name:
  .cfi_startproc
  .cfi_personality 155, ___gxx_personality_v0
  .cfi_lsda 16, \table
  PROLOGUE
Lcall\name:
  bl _thrower
Lcall_end\name:
  mov w0, #0
  EPILOGUE
Lpad\name:
  bl ___cxa_begin_catch
  bl ___cxa_end_catch
  mov w0, #1
  EPILOGUE
  .cfi_endproc
.endm

CATCHER _signed_types, GCC_except_table0
CATCHER _unsigned_types, GCC_except_table1
CATCHER _partial_range, GCC_except_table2

## An exception table with one range that catches an int. \encoding is the
## encoding of the type, \length the length of the range.
.macro TABLE name, function, encoding, length
  .p2align 2
\name:
  .byte 0xff
  .byte \encoding
  .uleb128 Ltypes_end\name - Ltypes_ref\name
Ltypes_ref\name:
  .byte 1
  .uleb128 Lsites_end\name - Lsites\name
Lsites\name:
  .uleb128 Lcall\function - \function
  .uleb128 \length
  .uleb128 Lpad\function - \function
  .uleb128 1
Lsites_end\name:
  .byte 1, 0
  .p2align 2
  .long __ZTIi@GOT - .
Ltypes_end\name:
.endm

  .section __TEXT,__gcc_except_tab
## A pointer to the type at a signed offset, like the tables of a compiler.
TABLE GCC_except_table0, _signed_types, 0x9b, 4
## The offset is an unsigned one.
TABLE GCC_except_table1, _unsigned_types, 0x93, 4
## The range ends inside the call.
TABLE GCC_except_table2, _partial_range, 0x9b, 2

.subsections_via_symbols
