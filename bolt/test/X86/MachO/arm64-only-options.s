## Check that llvm-bolt rejects the options that only the rewriter of arm64
## Mach-O files reads for every other input: an ELF file and an x86-64 Mach-O
## file. It names the option, whatever its value is, and writes no output.

# RUN: llvm-mc -filetype=obj -triple x86_64-unknown-unknown %s -o %t.o
# RUN: ld.lld %t.o -o %t.elf -nostdlib
# RUN: yaml2obj -o %t.macho %p/Inputs/external_symbol.yaml
# RUN: rm -f %t.out

# DEFINE: %{elf} = not llvm-bolt %t.elf -o %t.out
# RUN: %{elf} --macho-keep-uuid 2>&1 \
# RUN:   | FileCheck %s -DOPTION=macho-keep-uuid
# RUN: %{elf} --macho-strict-jump-tables=0 2>&1 \
# RUN:   | FileCheck %s -DOPTION=macho-strict-jump-tables
# RUN: %{elf} --macho-no-unwind-functions=called 2>&1 \
# RUN:   | FileCheck %s -DOPTION=macho-no-unwind-functions
# RUN: %{elf} -instrument --instrumentation-dump-function=f 2>&1 \
# RUN:   | FileCheck %s -DOPTION=instrumentation-dump-function

# DEFINE: %{macho} = not llvm-bolt %t.macho -o %t.out
# RUN: %{macho} --macho-reuse-unwind-entries=0 2>&1 \
# RUN:   | FileCheck %s -DOPTION=macho-reuse-unwind-entries
# RUN: %{macho} --macho-indirect-targets-read-x16=all 2>&1 \
# RUN:   | FileCheck %s -DOPTION=macho-indirect-targets-read-x16
# RUN: %{macho} --macho-allow-sectionless 2>&1 \
# RUN:   | FileCheck %s -DOPTION=macho-allow-sectionless
# RUN: %{macho} --macho-exact-jump-tables 2>&1 \
# RUN:   | FileCheck %s -DOPTION=macho-exact-jump-tables
# RUN: %{macho} -instrument --macho-instrument-partial 2>&1 \
# RUN:   | FileCheck %s -DOPTION=macho-instrument-partial
## For a Mach-O file the line is in the file that --log-file names too.
# RUN: %{macho} --macho-instrument-posix-exit --log-file=%t.log 2>&1 \
# RUN:   | FileCheck %s -DOPTION=macho-instrument-posix-exit
# RUN: FileCheck %s -DOPTION=macho-instrument-posix-exit < %t.log

# RUN: not ls %t.out

## llvm-boltdiff compares two ELF files. What it says about other files does
## not change with such an option.
# RUN: not llvm-boltdiff %t.elf %t.elf -data=%t.1.fdata -data2=%t.2.fdata \
# RUN:   --macho-keep-uuid 2>&1 | FileCheck %s -DOPTION=macho-keep-uuid
# RUN: not llvm-boltdiff %t.macho %t.macho -data=%t.1.fdata \
# RUN:   -data2=%t.2.fdata --macho-keep-uuid 2>&1 \
# RUN:   | FileCheck %s --check-prefix=DIFF --implicit-check-not=requires

## Without such an option both inputs are accepted.
# RUN: llvm-bolt %t.elf -o %t.elf.out
# RUN: llvm-bolt %t.macho -o %t.macho.out

# CHECK: llvm-bolt{{.*}}: --[[OPTION]] requires an arm64 Mach-O input
# CHECK-NOT: BOLT-
# DIFF: The file was not recognized as a valid object file

  .globl _start
_start:
  ret
