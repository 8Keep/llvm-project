// Check that BOLT plans the unwind table of an arm64 Mach-O file without
// room for new code with reused entries only if that moves more of the
// profile, or more code: this input has no profile.
// Six of the twelve functions can give up their entries. The other six are
// in the page of an `adrp` that no `add` to the same register follows, so
// they keep theirs. A table that reuses entries is planned with room for one
// more page, which takes more than the six entries give: it has room for the
// new code of seven functions, the table that keeps all entries of the input
// for the new code of eight.

// RUN: %clang %macho_cflags -O0 -fno-stack-protector -c %s -o %t.o
// RUN: %macho_lld_nopad -headerpad 0xc0 %t.o -o %t.raw
// RUN: %python %S/Inputs/tighten-unwind.py %t.raw %t.exe 104
// RUN: llvm-nm -n %t.exe | FileCheck %s --check-prefix=INPUT
// RUN: llvm-bolt %t.exe -o %t.bolt | FileCheck %s
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.raw && %t.bolt %}

// The six functions before pad() are in the first page of the image. The
// constant is in the second one, with the end of pad() and the functions
// after it.
// INPUT:      0000000100000{{[0-9a-f]+}} T _far6
// INPUT-NEXT: 0000000100000{{[0-9a-f]+}} T _pad
// INPUT-NEXT: 0000000100001{{[0-9a-f]+}} T _near1
// INPUT:      0000000100001{{[0-9a-f]+}} S _Limit

// CHECK-NOT: reuses the table entries
// CHECK:     BOLT-INFO: the unwind table has room for the new code of 8 out of 12 functions that have unwind information.
// CHECK-NOT: reuses the table entries
// CHECK:     BOLT-INFO: entry redirects: 8 direct, 0 via branch islands, 0 not redirected

// A function without calls whose frame has room for Size numbers: every size
// is another compact encoding.
#define LEAF(Name, Size)                                                       \
  int Name(int X) {                                                            \
    int Buffer[Size];                                                          \
    Buffer[X % Size] = X;                                                      \
    return Buffer[X % Size] + 1;                                               \
  }

LEAF(far1, 4)
LEAF(far2, 8)
LEAF(far3, 12)
LEAF(far4, 16)
LEAF(far5, 20)
LEAF(far6, 24)

// The code of this function is a page long: the functions after it are in
// the next page.
int Sink;
#define STEP Sink = Sink * 3 + 1
#define STEP8 STEP, STEP, STEP, STEP, STEP, STEP, STEP, STEP
#define STEP64 STEP8, STEP8, STEP8, STEP8, STEP8, STEP8, STEP8, STEP8
void pad(void) { STEP64, STEP64, STEP64, STEP64; }

LEAF(near1, 28)
LEAF(near2, 32)
LEAF(near3, 36)

// A constant that the code reads when it runs. It follows the code in __TEXT.
const volatile int Limit = 9;
int limit(void) { return Limit; }

// Returns 0 if every function added what it adds.
int main(void) {
  int X = 0;
  X = far1(X);
  X = far2(X);
  X = far3(X);
  X = far4(X);
  X = far5(X);
  X = far6(X);
  pad();
  X = near1(X);
  X = near2(X);
  X = near3(X);
  return X - limit();
}
