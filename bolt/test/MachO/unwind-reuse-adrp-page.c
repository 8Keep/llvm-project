// Check what the unwind table of an arm64 Mach-O file without room for new
// code does with the code in the page of an `adrp` that no `add` to the same
// register follows. Unoptimized code reads a constant of __TEXT with an
// `adrp` and a load: the `adrp` has the address of the page only, and code
// can form every address of that page from it. The functions with code in
// that page keep their entries of the table. BOLT reuses the entries of the
// functions in the preceding page.

// RUN: %clang %macho_cflags -O0 -fno-stack-protector -c %s -o %t.o
// RUN: %macho_lld_nopad -headerpad 0xc0 %t.o -o %t.raw
// RUN: %python %S/Inputs/tighten-unwind.py %t.raw %t.exe 128
// RUN: llvm-objdump -d --macho %t.exe | FileCheck %s --check-prefix=CODE
// RUN: llvm-nm -n %t.exe > %t.in.txt
// RUN: llvm-objdump --macho --unwind-info %t.exe >> %t.in.txt
// RUN: FileCheck %s --check-prefix=INPUT < %t.in.txt
// RUN: llvm-bolt %t.exe -o %t.bolt | FileCheck %s
// RUN: llvm-nm -n %t.bolt > %t.out.txt
// RUN: llvm-objdump --macho --unwind-info %t.bolt >> %t.out.txt
// RUN: FileCheck %s --check-prefix=OUTPUT < %t.out.txt
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.raw && %t.bolt %}

// The load follows the `adrp` and leaves its register as it is.
// CODE:      _limit:
// CODE-NEXT: adrp x8, 0
// CODE-NEXT: ldr w0, [x8,

// CHECK: BOLT-INFO: {{.*}} reuses the table entries of 12 moved functions
// CHECK: BOLT-INFO: entry redirects: 18 direct, 0 via branch islands, 0 not redirected

// The twelve functions before pad() are in the first page of the image. The
// constant is in the second one, with the end of pad() and the functions
// after it.
// INPUT:      [[#%x,FAR:]] T _far1
// INPUT:      0000000100000{{[0-9a-f]+}} T _far12
// INPUT-NEXT: 0000000100000{{[0-9a-f]+}} T _pad
// INPUT-NEXT: 0000000100001{{[0-9a-f]+}} T _near1
// INPUT:      0000000100001{{[0-9a-f]+}} S _Limit
// INPUT:      function offset=0x{{0*}}[[#FAR - 0x100000000]], encoding[{{.*}}]=0x02002000

// One entry without unwind information stands for the original code of the
// twelve functions of the first page. The functions of the second page keep
// their entries.
// OUTPUT:      [[#%x,FAR:]] T _far1
// OUTPUT:      [[#%x,PAD:]] T _pad
// OUTPUT-NEXT: [[#%x,NEAR1:]] T _near1
// OUTPUT-NEXT: [[#%x,NEAR2:]] T _near2
// OUTPUT-NEXT: [[#%x,NEAR3:]] T _near3
// OUTPUT-NEXT: [[#%x,LIMIT:]] T _limit
// OUTPUT-NEXT: [[#%x,MAIN:]] T _main
// OUTPUT:      Second level index[0]
// OUTPUT:      [0]: function offset=0x{{0*}}[[#FAR - 0x100000000]], encoding[{{.*}}]=0x00000000
// OUTPUT-NEXT: function offset=0x{{0*}}[[#PAD - 0x100000000]], encoding[{{.*}}]=0x02000000
// OUTPUT-NEXT: function offset=0x{{0*}}[[#NEAR1 - 0x100000000]], encoding[{{.*}}]=0x0200e000
// OUTPUT-NEXT: function offset=0x{{0*}}[[#NEAR2 - 0x100000000]], encoding[{{.*}}]=0x0200f000
// OUTPUT-NEXT: function offset=0x{{0*}}[[#NEAR3 - 0x100000000]], encoding[{{.*}}]=0x02011010
// OUTPUT-NEXT: function offset=0x{{0*}}[[#LIMIT - 0x100000000]], encoding[{{.*}}]=0x02000000
// OUTPUT-NEXT: function offset=0x{{0*}}[[#MAIN - 0x100000000]], encoding[{{.*}}]=0x04000000
// OUTPUT-NEXT: function offset=0x{{.*}}, encoding[{{.*}}]=0x00000000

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
LEAF(far7, 28)
LEAF(far8, 32)
LEAF(far9, 36)
LEAF(far10, 40)
LEAF(far11, 44)
LEAF(far12, 48)

// The code of this function is a page long: the functions after it are in
// the next page.
int Sink;
#define STEP Sink = Sink * 3 + 1
#define STEP8 STEP, STEP, STEP, STEP, STEP, STEP, STEP, STEP
#define STEP64 STEP8, STEP8, STEP8, STEP8, STEP8, STEP8, STEP8, STEP8
void pad(void) { STEP64, STEP64, STEP64, STEP64; }

LEAF(near1, 52)
LEAF(near2, 56)
LEAF(near3, 60)

// A constant that the code reads when it runs. It follows the code in __TEXT.
const volatile int Limit = 15;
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
  X = far7(X);
  X = far8(X);
  X = far9(X);
  X = far10(X);
  X = far11(X);
  X = far12(X);
  pad();
  X = near1(X);
  X = near2(X);
  X = near3(X);
  return X - limit();
}
