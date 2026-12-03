// Check that identical code folding keeps two functions of an arm64 Mach-O
// executable apart if they catch different types of another image. With the
// binding information of older systems the pointers to the types are zero in
// the file: what distinguishes the types is where their pointers are.

// RUN: %clang %macho_cflags -O2 -c %s -o %t.o
// RUN: %macho_lld -no_fixup_chains -lc++abi %t.o -o %t.exe
// RUN: llvm-objdump --macho --bind %t.exe | FileCheck %s --check-prefix=BIND
// RUN: llvm-bolt %t.exe -o %t.bolt --icf | FileCheck %s
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe | FileCheck %s --check-prefix=OUTPUT %}
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.bolt | FileCheck %s --check-prefix=OUTPUT %}

// The same with chained fixups, where the file has the ordinals of the types.
// RUN: %macho_lld -fixup_chains -lc++abi %t.o -o %t.chained.exe
// RUN: llvm-bolt %t.chained.exe -o %t.chained.bolt --icf | FileCheck %s
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.chained.bolt | FileCheck %s --check-prefix=OUTPUT %}

// BIND-DAG: __DATA_CONST __got {{.*}} __ZTIi
// BIND-DAG: __DATA_CONST __got {{.*}} __ZTId

// CHECK-NOT: ICF folded
// CHECK: BOLT-INFO: {{[0-9]+}} out of {{[0-9]+}} functions (100.0% of the code) were optimized

// OUTPUT: 17 71

extern "C" int printf(const char *, ...);

__attribute__((noinline)) void thrower(int k) {
  if (k == 1)
    throw 5;
  if (k == 2)
    throw 2.5;
}

template <class E> __attribute__((noinline)) int catches(int k) {
  try {
    thrower(k);
  } catch (E &) {
    return 1;
  }
  return 0;
}

int main() {
  int Results[4];
  for (int k = 1; k <= 2; ++k) {
    int a, b;
    try {
      a = catches<int>(k);
    } catch (...) {
      a = 7;
    }
    try {
      b = catches<double>(k);
    } catch (...) {
      b = 7;
    }
    Results[2 * k - 2] = a;
    Results[2 * k - 1] = b;
  }
  printf("%d%d %d%d\n", Results[0], Results[1], Results[2], Results[3]);
  return 0;
}
