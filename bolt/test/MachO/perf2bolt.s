## Check that perf2bolt does not write a rewritten program where a profile was
## requested: perf2bolt does not support the aggregation of profiles for a
## Mach-O file. Check that the output of llvm-bolt goes to the file that
## --log-file names, that a note for ELF tools does not get into a Mach-O file,
## and that a list of functions that cannot be read is an error.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld %t.o -o %t.exe
# RUN: echo _main | %macho_bolt %t.exe --skip-funcs-file=/dev/stdin -v=2 -o /dev/null \
# RUN:   | FileCheck %s --check-prefix=STDIN
# STDIN: BOLT-INFO: _main is skipped: excluded{{$}}
# RUN: rm -f %t.fdata
# RUN: not perf2bolt %t.exe -p %t.missing -o %t.fdata 2>&1 | FileCheck %s
# RUN: not ls %t.fdata
# RUN: not llvm-bolt %t.exe -p %t.missing -o %t.null 2>&1 \
# RUN:   | FileCheck %s --check-prefix=PERF
# RUN: not llvm-bolt %t.exe -o %t.null --report-json=%t.json 2>&1 \
# RUN:   | FileCheck %s --check-prefix=REPORT
# RUN: not llvm-bolt %t.exe %t.exe -o %t.null 2>&1 \
# RUN:   | FileCheck %s --check-prefix=SECOND
# RUN: echo _main > %t.list
# RUN: llvm-bolt %t.exe -o %t.listed --funcs-file=%t.list \
# RUN:   | FileCheck %s --check-prefix=LOG
# RUN: cat %t.list | llvm-bolt %t.exe -o %t.piped --skip-funcs-file=/dev/stdin \
# RUN:   | FileCheck %s --check-prefix=PIPE
# RUN: not llvm-bolt %t.exe -o %t.null --funcs-file=%t.nolist 2>&1 \
# RUN:   | FileCheck %s --check-prefix=LIST -DOPTION=funcs-file
# RUN: rm -rf %t.dir && mkdir %t.dir
# RUN: not llvm-bolt %t.exe -o %t.null --funcs-file=%t.dir 2>&1 \
# RUN:   | FileCheck %s --check-prefix=DIRECTORY -DMSG=%errc_EISDIR
# RUN: not llvm-bolt %t.exe -o %t.null --funcs-file-no-regex=%t.nolist 2>&1 \
# RUN:   | FileCheck %s --check-prefix=LIST -DOPTION=funcs-file-no-regex
## What llvm-bolt printed before it rejected an option is in the log file.
# RUN: not llvm-bolt %t.exe -o %t.null --log-file=%t.rejected.log -use-old-text
# RUN: FileCheck %s --check-prefix=REJECTED < %t.rejected.log
# RUN: not llvm-bolt %t.exe %t.exe -o %t.null --log-file=%t.second.log
# RUN: FileCheck %s --check-prefix=SECOND < %t.second.log
# RUN: not llvm-bolt %t.exe -o %t.null --log-file=%t.hook.log \
# RUN:   --macho-instrument-posix-exit
# RUN: FileCheck %s --check-prefix=HOOK < %t.hook.log
# RUN: not llvm-bolt %t.exe -o %t.null --skip-funcs-file=%t.nolist 2>&1 \
# RUN:   | FileCheck %s --check-prefix=LIST -DOPTION=skip-funcs-file
# RUN: not llvm-bolt %t.exe -o %t.null --print-only-file=%t.nolist 2>&1 \
# RUN:   | FileCheck %s --check-prefix=LIST -DOPTION=print-only-file
# RUN: llvm-bolt %t.exe -o %t.bolt --log-file=%t.log | count 0
# RUN: FileCheck %s --check-prefix=LOG < %t.log
# RUN: llvm-bolt %t.exe -o %t.bti --aarch64-mark-bti-property
# RUN: llvm-objdump -s %t.bti | FileCheck %s --check-prefix=NOTE --allow-empty

# CHECK: profiles of Mach-O files cannot be aggregated
# PERF: -p is not supported for Mach-O files
# REPORT: --report-json is not supported for Mach-O files
# SECOND: unexpected second input file
# LIST: BOLT-ERROR: -[[OPTION]]: cannot read {{.*}}.nolist:
# DIRECTORY: BOLT-ERROR: -funcs-file: cannot read {{.*}}.dir: [[MSG]]
# PIPE: BOLT-INFO: 0 out of 1 functions
# REJECTED: BOLT-ERROR: -use-old-text is not supported for Mach-O files
# HOOK: --macho-instrument-posix-exit requires --instrument
# LOG: BOLT-INFO: 1 out of 1 functions
# NOTE-NOT: GNU

  .text
  .globl _main
  .p2align 2
_main:
  .cfi_startproc
  mov w0, #0
  ret
  .cfi_endproc
