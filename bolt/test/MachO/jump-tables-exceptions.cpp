// Check that a function of an arm64 Mach-O executable is unwound if its jump
// table branch leaves the values of the input in its registers: there are
// new blocks between the branch and its destinations, which call functions
// that throw, also when the function is split.

// RUN: %clang %macho_cflags -O2 -c %s -o %t.o
// RUN: %macho_lld -lc++abi %t.o -o %t.exe
// RUN: llvm-bolt %t.exe -o %t.bolt --macho-exact-jump-tables -v=1 \
// RUN:   | FileCheck %s
// RUN: llvm-bolt %t.exe -o %t.reverse --macho-exact-jump-tables \
// RUN:   --reorder-blocks=reverse
// RUN: llvm-bolt %t.exe -o %t.split --macho-exact-jump-tables \
// RUN:   --reorder-blocks=reverse --split-functions \
// RUN:   --split-strategy=random2 --bolt-seed=3 --split-eh
// RUN: llvm-bolt %t.exe -o %t.cold --macho-exact-jump-tables \
// RUN:   --data %p/Inputs/jump-tables-exceptions.fdata --split-functions \
// RUN:   --split-all-cold --split-eh
// RUN: llvm-bolt %t.exe -o %t.default
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ \
// RUN:   %t.exe | FileCheck %s --check-prefix=OUTPUT && \
// RUN:   %t.bolt | FileCheck %s --check-prefix=OUTPUT && \
// RUN:   %t.reverse | FileCheck %s --check-prefix=OUTPUT && \
// RUN:   %t.split | FileCheck %s --check-prefix=OUTPUT && \
// RUN:   %t.cold | FileCheck %s --check-prefix=OUTPUT && \
// RUN:   %t.default | FileCheck %s --check-prefix=OUTPUT %}

// CHECK: BOLT-INFO: the jump table branch at 0x{{[0-9a-f]+}} in __Z6selectiRi leaves the value of the input in X{{[0-9]+}} and X{{[0-9]+}}
// CHECK: BOLT-INFO: 1 jump tables in 1 functions were analyzed
// CHECK: BOLT-INFO: {{[0-9]+}} out of {{[0-9]+}} functions (100.0% of the code) were optimized

// OUTPUT: sum=807 cleanups=17

extern "C" int printf(const char *, ...);

struct Guard {
  int &Counter;
  ~Guard() { ++Counter; }
};

#define NOINLINE __attribute__((noinline))

NOINLINE int thrower0(int X, int Limit) {
  if (X > Limit)
    throw X;
  return X;
}

NOINLINE int thrower1(int X, int Limit) {
  if (X + 7 > Limit)
    throw X + 7;
  return X;
}

NOINLINE int thrower2(int X, int Limit) {
  if (X + 2 > Limit)
    throw X + 2;
  return X;
}

NOINLINE int select(int X, int &Cleanups) {
  Guard G{Cleanups};
  try {
    switch (X) {
    case 0:
      return thrower0(X, 5) + 3;
    case 1:
      return thrower1(X, 5) * 5;
    case 2:
      return thrower0(X, 1) + 7;
    case 3:
      return thrower0(X, 9) ^ 11;
    case 4:
      return thrower2(X, 3) + 13;
    case 5:
      return thrower0(X, 5) * 17;
    case 6:
      return thrower0(X, 2) + 19;
    case 7:
      return thrower0(X, 7) ^ 23;
    case 8:
      return thrower1(X, 20) + 29;
    case 9:
      return thrower2(X, 4) * 31;
    case 10:
      return thrower0(X, 10) ^ 37;
    case 11:
      return thrower1(X, 11) + 41;
    case 12:
      return thrower2(X, 30) * 43;
    case 13:
      return thrower0(X, 3) + 47;
    default:
      return 53;
    }
  } catch (int E) {
    return -E;
  }
}

int main() {
  int Cleanups = 0;
  int Sum = 0;
  for (int I = -1; I < 16; ++I)
    Sum += select(I, Cleanups);
  printf("sum=%d cleanups=%d\n", Sum, Cleanups);
  return 0;
}
