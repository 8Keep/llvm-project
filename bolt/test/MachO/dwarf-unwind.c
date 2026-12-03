// Check that BOLT emits functions of an arm64 Mach-O executable that are
// unwound with DWARF CFI. The unwinder looks up CFI in a section of the input,
// which has no room for the CFI of new code. Compilers also use CFI if a
// function has a personality routine other than those of C++ and
// Objective-C, though its frame has a compact encoding. BOLT describes the new
// code of such a function with that encoding.

// RUN: %clang %macho_cflags -O2 -fexceptions -c %s -o %t.o
// RUN: %clang %macho_cflags -O2 -x c++ -c %S/Inputs/dwarf-unwind-main.cpp \
// RUN:   -o %t.main.o
// RUN: %macho_lld -lc++abi %t.o %t.main.o -o %t.exe
// RUN: llvm-objdump --macho --unwind-info %t.exe \
// RUN:   | FileCheck %s --check-prefix=INPUT
// RUN: llvm-bolt %t.exe -o %t.bolt --reorder-blocks=reverse \
// RUN:   --split-functions --split-strategy=random2 --split-eh | FileCheck %s
// RUN: llvm-nm -n %t.bolt | FileCheck %s --check-prefix=SYMBOLS
// RUN: llvm-objdump --macho --unwind-info %t.bolt \
// RUN:   | FileCheck %s --check-prefix=UNWIND
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe | FileCheck %s --check-prefix=OUTPUT %}
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.bolt | FileCheck %s --check-prefix=OUTPUT %}

// The input describes with_cleanup with CFI.
// INPUT:      Personality functions: (count = 1)
// INPUT:      Second level indices:
// INPUT:        [0]: function offset=0x[[#%x,]], encoding[{{.*}}]=0x03{{.*}}

// CHECK: BOLT-INFO: 3 out of 3 functions (100.0% of the code) were optimized

// SYMBOLS: s _with_cleanup{{$}}

// The new code is described with a compact encoding: a frame with the saved
// registers x19 and x20, an exception table and the second personality
// routine of the table, which is the one the CFI has.
// UNWIND:      Personality functions: (count = 2)
// UNWIND:      Second level indices:
// UNWIND:        [0]: function offset=0x{{.*}}, encoding[{{.*}}]=0x03{{.*}}
// UNWIND:        function offset=0x{{.*}}, encoding[{{.*}}]=0x64000001

// OUTPUT: sum=8080 cleanups=19900

int printf(const char *, ...);
void thrower(int);

int cleanups;

static void cleanup(int *value) { cleanups += *value; }

__attribute__((noinline)) int with_cleanup(int x) {
  int value __attribute__((cleanup(cleanup))) = x;
  if (x > 1000) {
    printf("unexpected\n");
    thrower(x + 1);
  }
  thrower(x);
  return value;
}
