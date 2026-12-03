// Check the exception tables and the unwind table of an arm64 Mach-O
// executable whose functions are split into hot and cold fragments.

// RUN: %clang %macho_cflags -O2 -c %s -o %t.o
// RUN: %macho_lld -lc++abi %t.o -o %t.exe
// RUN: llvm-bolt %t.exe -o %t.bolt --data %p/Inputs/exceptions.fdata \
// RUN:   --split-functions --split-all-cold --split-eh | FileCheck %s
// RUN: llvm-nm -n %t.bolt | FileCheck %s --check-prefix=SYMBOLS
// RUN: llvm-objdump --macho --unwind-info %t.bolt \
// RUN:   | FileCheck %s --check-prefix=UNWIND
// RUN: llvm-objdump --macho --private-headers --unwind-info %t.bolt \
// RUN:   | %python %p/Inputs/check-rx-sections.py split %t.bolt \
// RUN:   | FileCheck %s --check-prefix=TABLES
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe | FileCheck %s --check-prefix=OUTPUT %}
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.bolt | FileCheck %s --check-prefix=OUTPUT %}

// The same without the profile and with blocks in the reverse order.
// RUN: llvm-bolt %t.exe -o %t.reverse --reorder-blocks=reverse
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.reverse | FileCheck %s --check-prefix=OUTPUT %}

// CHECK: BOLT-INFO: 4 out of 4 functions (100.0% of the code) were optimized

// SYMBOLS: s __Z7throweri.cold.0
// SYMBOLS: s __Z6middleiRi.cold.0
// SYMBOLS: s __Z7catcheriRi.cold.0

// Every fragment that has a call site with a landing pad has its own
// exception table: two functions of the input, their hot and their cold
// fragments.
// UNWIND:      LSDA descriptors:
// UNWIND-NEXT:   [0]: function offset=0x{{0*}}[[#%x,MIDDLE:]], LSDA offset
// UNWIND-NEXT:   [1]: function offset=0x{{0*}}[[#%x,CATCHER:]], LSDA offset
// UNWIND-NEXT:   [2]: function offset=0x{{0*}}[[#%x,NEW_MIDDLE:]], LSDA offset
// UNWIND-NEXT:   [3]: function offset=0x{{0*}}[[#%x,NEW_CATCHER:]], LSDA offset
// UNWIND-NEXT:   [4]: function offset=0x{{0*}}[[#%x,COLD_MIDDLE:]], LSDA offset
// UNWIND-NEXT:   [5]: function offset=0x{{0*}}[[#%x,COLD_CATCHER:]], LSDA offset
// UNWIND-NEXT: Second level indices:
// A fragment is unwound like the function it is a part of.
// UNWIND:        function offset=0x{{0*}}[[#MIDDLE]], encoding[[[#%d,LSDA:]]]=0x54000001
// UNWIND:        function offset=0x{{0*}}[[#NEW_MIDDLE]], encoding[[[#LSDA]]]=0x54000001
// UNWIND:        function offset=0x{{0*}}[[#COLD_MIDDLE]], encoding[[[#LSDA]]]=0x54000001
// UNWIND-NEXT:   function offset=0x{{0*}}[[#COLD_CATCHER]], encoding[[[#LSDA]]]=0x54000001

// The landing pads of a fragment are in that fragment: no table of the new
// code names another base for them.
// TABLES: 4 relocated LSDA descriptors in split RX sections

// OUTPUT: sum=-6 cleanups=6

extern "C" int printf(const char *, ...);

struct Guard {
  int &Counter;
  ~Guard() { ++Counter; }
};

__attribute__((noinline)) int thrower(int X) {
  if (X > 2)
    throw X;
  return X;
}

__attribute__((noinline)) int middle(int X, int &Cleanups) {
  Guard G{Cleanups};
  return thrower(X) + 1;
}

__attribute__((noinline)) int catcher(int X, int &Cleanups) {
  try {
    return middle(X, Cleanups);
  } catch (int E) {
    return -E;
  }
}

int main() {
  int Cleanups = 0;
  int Sum = 0;
  for (int I = 0; I < 6; ++I)
    Sum += catcher(I, Cleanups);
  printf("sum=%d cleanups=%d\n", Sum, Cleanups);
  return Sum == -6 && Cleanups == 6 ? 0 : 1;
}
