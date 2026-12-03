## Check that perf2bolt does not write a rewritten program where a profile was
## requested: perf2bolt does not support the aggregation of profiles for a
## Mach-O file. Check that llvm-bolt reports -p and a second input file as
## errors, also in the file that --log-file names.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: rm -f %t.fdata
# RUN: not perf2bolt %t.exe -p %t.missing -o %t.fdata 2>&1 | FileCheck %s
# RUN: not ls %t.fdata
# RUN: not llvm-bolt %t.exe -p %t.missing -o %t.null 2>&1 \
# RUN:   | FileCheck %s --check-prefix=PERF
# RUN: not llvm-bolt %t.exe -o %t.null --report-json=%t.json 2>&1 \
# RUN:   | FileCheck %s --check-prefix=REPORT
# RUN: not llvm-bolt %t.exe %t.exe -o %t.null 2>&1 \
# RUN:   | FileCheck %s --check-prefix=SECOND
# RUN: not llvm-bolt %t.exe %t.exe -o %t.null --log-file=%t.second.log
# RUN: FileCheck %s --check-prefix=SECOND < %t.second.log
# CHECK: profiles of Mach-O files cannot be aggregated
# PERF: -p is not supported for Mach-O files
# REPORT: --report-json is not supported for Mach-O files
# SECOND: unexpected second input file

  .text
  .globl _main
  .p2align 2
_main:
  .cfi_startproc
  mov w0, #0
  ret
  .cfi_endproc
