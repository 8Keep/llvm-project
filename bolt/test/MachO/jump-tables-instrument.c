// Check the instrumentation of a function that uses a jump table, and the
// use of the profile: the counts of the branch are the counts of the
// destinations.

// REQUIRES: bolt-runtime-darwin-arm64
// RUN: %clang %macho_cflags -O2 -c %s -o %t.o
// RUN: %macho_lld_nopad -headerpad 0x100000 %t.o -o %t.exe
// RUN: rm -f %t.fdata
// RUN: %macho_bolt %t.exe -instrument -o %t.instr \
// RUN:   --instrumentation-file=%t.fdata | FileCheck %s
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ \
// RUN:   %t.exe | FileCheck %s --check-prefix=OUTPUT && \
// RUN:   %t.instr | FileCheck %s --check-prefix=OUTPUT && \
// RUN:   llvm-bolt %t.exe -data %t.fdata -o %t.opt --reorder-blocks=ext-tsp \
// RUN:     --split-functions --print-cfg --print-jump-tables \
// RUN:     --print-only=_select > %t.log && \
// RUN:   FileCheck %s --check-prefix=PROFILE < %t.log && \
// RUN:   %t.opt | FileCheck %s --check-prefix=OUTPUT %}

// The same if the branch leaves the values of the input in its registers:
// the counts of the edges of the branch are those of the new blocks that
// set the register of the branch.
// RUN: rm -f %t.exact.fdata
// RUN: %macho_bolt %t.exe -instrument --macho-exact-jump-tables \
// RUN:   -o %t.exact.instr --instrumentation-file=%t.exact.fdata \
// RUN:   | FileCheck %s --check-prefix=EXACT
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ \
// RUN:   %t.exact.instr | FileCheck %s --check-prefix=OUTPUT && \
// RUN:   llvm-bolt %t.exe -data %t.exact.fdata -o %t.exact.opt \
// RUN:     --macho-exact-jump-tables --reorder-blocks=ext-tsp \
// RUN:     --split-functions --print-cfg --print-jump-tables \
// RUN:     --print-only=_select > %t.exact.log && \
// RUN:   FileCheck %s --check-prefix=PROFILE < %t.exact.log && \
// RUN:   %t.exact.opt | FileCheck %s --check-prefix=OUTPUT %}

// CHECK: BOLT-INFO: 1 jump tables in 1 functions were analyzed
// CHECK: BOLT-INFO: {{[0-9]+}} out of {{[0-9]+}} functions (100.0% of the code) were optimized

// EXACT: BOLT-INFO: 1 jump tables in 1 functions were analyzed
// EXACT: BOLT-INFO: 1 of the jump table branches leave the values of the input
// in the registers that compute the destination, 1 of them in the register of
// the branch

// OUTPUT: checksum=7237

// The index I is used I + 1 times.
// PROFILE: Binary Function "_select" after building cfg
// PROFILE: Exec Count  : 78
// PROFILE: br x{{[0-9]+}} # JUMPTABLE
// PROFILE-NEXT: Successors: {{(\.L[A-Za-z0-9]+ \(mispreds: 0, count: [1-9][0-9]*\)(, )?){12}$}}
// PROFILE: PIC Jump table JUMP_TABLE/_select.0 for function _select at 0x{{[0-9a-f]+}} with a total count of 78:

int printf(const char *, ...);

volatile unsigned Sink;

#define NOINLINE __attribute__((noinline))

NOINLINE unsigned f0(unsigned X) {
  Sink += X;
  return X + 1;
}
NOINLINE unsigned f1(unsigned X) {
  Sink ^= X;
  return X * 3;
}
NOINLINE unsigned f2(unsigned X) {
  Sink += 2 * X;
  return X + 5;
}

NOINLINE unsigned select(unsigned X) {
  switch (X) {
  case 0:
    return f0(X) + 3;
  case 1:
    return f1(X) * 5;
  case 2:
    return f2(X) + 7;
  case 3:
    return f0(X) ^ 11;
  case 4:
    return f1(X) + 13;
  case 5:
    return f2(X) * 17;
  case 6:
    return f0(X) + 19;
  case 7:
    return f1(X) ^ 23;
  case 8:
    return f2(X) * 29;
  case 9:
    return f0(X) + 31;
  case 10:
    return f1(X) ^ 37;
  case 11:
    return f2(X) + 41;
  default:
    return 43;
  }
}

int main(void) {
  unsigned Sum = 0;
  for (unsigned I = 0; I < 12; ++I)
    for (unsigned J = 0; J <= I; ++J)
      Sum += select(I);
  printf("checksum=%u\n", Sum + Sink);
  return 0;
}
