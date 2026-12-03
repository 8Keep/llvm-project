// The two routines that llvm-bolt emits for the counters of indirect calls
// return through a branch to a ret. The branch has to be there when another
// function of the program needed a stub: the array puts the new code out of
// the reach of the call to puts.

// REQUIRES: bolt-runtime-darwin-arm64
// RUN: %clang %macho_cflags -O2 -c %s -o %t.o
// RUN: %macho_lld %t.o -o %t.exe
// RUN: %macho_bolt %t.exe -instrument --instrumentation-file=%t.fdata \
// RUN:   -o %t.instr | FileCheck %s --check-prefix=STUB
// RUN: llvm-objdump -d --no-show-raw-insn %t.instr | FileCheck %s

// STUB: BOLT-INFO: Inserted 1 stubs in the hot area

// CHECK:      ldar x0, [x0]
// CHECK-NEXT: cbz x0, 0x[[#%x,RET1:]] <
// CHECK-NEXT: str x30, [sp, #-0x10]!
// CHECK-NEXT: blr x0
// CHECK-NEXT: ldr x30, [sp], #0x10
// CHECK-NEXT: b 0x[[#RET1]] <
// CHECK-NEXT: [[#%x,RET2:]]: ret
// CHECK-NEXT: adrp x0,
// CHECK-NEXT: add x0, x0,
// CHECK-NEXT: ldar x0, [x0]
// CHECK-NEXT: cbz x0, 0x[[#RET2]] <
// CHECK-NEXT: str x30, [sp, #-0x10]!
// CHECK-NEXT: blr x0
// CHECK-NEXT: ldr x30, [sp], #0x10
// CHECK-NEXT: b 0x[[#RET2]] <

int puts(const char *);
char space[160 * 1024 * 1024];

int main(void) {
  space[0] = 1;
  puts("far");
  return space[0];
}
