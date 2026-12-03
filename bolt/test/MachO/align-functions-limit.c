// Check that BOLT accepts an alignment of 32768 for the functions of a Mach-O
// file and rejects 65536. The alignment of a function is a 16-bit number, so
// 32768 is the largest power of two that a function can have. The test checks
// the alignment of _main, which has a profile.

// RUN: %clang %macho_cflags -O2 -c %S/unsupported-options.c -o %t.o
// RUN: %macho_lld %t.o -o %t.exe
// RUN: echo "0 [unknown] 0 1 _main 0 0 7" > %t.fdata
// RUN: llvm-bolt %t.exe -o %t.bolt --data %t.fdata --align-functions=32768
// RUN: llvm-nm -n %t.bolt | FileCheck %s --check-prefix=SYMBOLS
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.bolt 3 %}
// RUN: rm -f %t.out
// RUN: not llvm-bolt %t.exe -o %t.out --data %t.fdata \
// RUN:   --align-functions=65536 2>&1 | FileCheck %s
// RUN: not ls %t.out

// The new code of main starts at a multiple of 32768.
// SYMBOLS: {{[0-9a-f]+[08]000}} s _main

// CHECK: BOLT-ERROR: -align-functions has to be a power of two from 4 to 32768
