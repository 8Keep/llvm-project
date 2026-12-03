// Check that BOLT moves the functions of an arm64 Mach-O executable that load
// from a PC-relative address. For these C functions clang emits adrp and ldr,
// or adrp, add and ldr, with a linker optimization hint. The linker can
// replace them with one load when the data is in range. A vector load of
// writable data must keep reading the original variable.

// RUN: %clang %macho_cflags -O2 -c %s -o %t.o
// RUN: %macho_lld %t.o -o %t.exe
// RUN: llvm-objdump -d --no-show-raw-insn %t.exe \
// RUN:   | FileCheck %s --check-prefix=INPUT
// RUN: llvm-bolt %t.exe -o %t.bolt -v=2 | FileCheck %s --check-prefix=BOLT
// RUN: llvm-objdump -d --no-show-raw-insn %t.bolt | FileCheck %s
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

// INPUT:      <_get>:
// INPUT:        ldr x0, 0x
// INPUT:      <_get_unaligned>:
// INPUT:        ldr x0, 0x
// INPUT:      <_scale>:
// INPUT:        ldr d1, 0x
// INPUT:      <_read_rate>:
// INPUT:        ldr d0, 0x{{[0-9a-f]+}} <_Rate>

// BOLT-DAG: BOLT-INFO: _read_rate is skipped: PC-relative load of a variable{{$}}
// BOLT-DAG: BOLT-INFO: 4 out of 5 functions ({{[0-9.]+}}% of the code) were optimized

// A general register can hold the address of the data.
// CHECK:      Disassembly of section __BOLT,__text:
// CHECK:      <_get>:
// CHECK-NEXT:   adrp x0, 0x
// CHECK-NEXT:   ldr x0, [x0{{.*}}]
// CHECK-NEXT:   ret

// The offset of a load of 8 bytes is a multiple of 8. This address is not.
// CHECK:      <_get_unaligned>:
// CHECK-NEXT:   adrp x0, 0x
// CHECK-NEXT:   add x0, x0, #0x{{[0-9a-f]+}}
// CHECK-NEXT:   ldr x0, [x0]
// CHECK-NEXT:   ret

// A vector register cannot hold an address: the load keeps its form and reads
// a copy of the constant after the code of the function.
// CHECK:      {{^0*}}[[#%x,SCALE:]] <_scale>:
// CHECK-NEXT:   ldr d1, 0x[[#%x,SCALE + 12]] <_scale+0xc>
// CHECK-NEXT:   fmul d0, d0, d1
// CHECK-NEXT:   ret

long Global = 0x1234;

struct __attribute__((packed, aligned(4))) Pair {
  int Tag;
  long Value;
};
struct Pair Unaligned = {7, 0x5678};

__attribute__((noinline)) long get(void) { return Global; }

__attribute__((noinline)) long get_unaligned(void) { return Unaligned.Value; }

__attribute__((noinline)) double scale(double X) { return X * 0.1; }

double Rate = 0.5;

__attribute__((noinline)) double read_rate(void) { return Rate; }

int main(void) {
  return get() != 0x1234 || get_unaligned() != 0x5678 ||
         (int)scale(20.0) != 2 || read_rate() != 0.5;
}
