// Check the jump tables that the compiler generates for switch statements at
// several optimization levels: without optimization, the entries of a table
// have four bytes and the address of the instruction that the entries are
// relative to is set where the table is used; with optimization the entries
// have one or two bytes. The result of the program depends on every case.

// RUN: %clang %macho_cflags -O0 -c %s -o %t.O0.o
// RUN: %macho_lld %t.O0.o -o %t.O0.exe
// RUN: llvm-bolt %t.O0.exe -o %t.O0.bolt | FileCheck %s
// RUN: llvm-bolt %t.O0.exe -o %t.O0.split --reorder-blocks=reverse \
// RUN:   --split-functions --split-strategy=random2 --bolt-seed=1 \
// RUN:   | FileCheck %s
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ \
// RUN:   %t.O0.exe | FileCheck %s --check-prefix=OUTPUT && \
// RUN:   %t.O0.bolt | FileCheck %s --check-prefix=OUTPUT && \
// RUN:   %t.O0.split | FileCheck %s --check-prefix=OUTPUT %}

// RUN: %clang %macho_cflags -O2 -c %s -o %t.O2.o
// RUN: %macho_lld %t.O2.o -o %t.O2.exe
// RUN: llvm-bolt %t.O2.exe -o %t.O2.bolt | FileCheck %s
// RUN: llvm-bolt %t.O2.exe -o %t.O2.split --reorder-blocks=reverse \
// RUN:   --split-functions --split-strategy=random2 --bolt-seed=1 \
// RUN:   | FileCheck %s
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ \
// RUN:   %t.O2.exe | FileCheck %s --check-prefix=OUTPUT && \
// RUN:   %t.O2.bolt | FileCheck %s --check-prefix=OUTPUT && \
// RUN:   %t.O2.split | FileCheck %s --check-prefix=OUTPUT %}

// RUN: %clang %macho_cflags -Os -c %s -o %t.Os.o
// RUN: %macho_lld %t.Os.o -o %t.Os.exe
// RUN: llvm-bolt %t.Os.exe -o %t.Os.bolt | FileCheck %s
// RUN: llvm-bolt %t.Os.exe -o %t.Os.split --reorder-blocks=reverse \
// RUN:   --split-functions --split-strategy=random2 --bolt-seed=1 \
// RUN:   | FileCheck %s
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ \
// RUN:   %t.Os.exe | FileCheck %s --check-prefix=OUTPUT && \
// RUN:   %t.Os.bolt | FileCheck %s --check-prefix=OUTPUT && \
// RUN:   %t.Os.split | FileCheck %s --check-prefix=OUTPUT %}

// RUN: %clang %macho_cflags -Oz -c %s -o %t.Oz.o
// RUN: %macho_lld %t.Oz.o -o %t.Oz.exe
// RUN: llvm-bolt %t.Oz.exe -o %t.Oz.bolt | FileCheck %s
// RUN: llvm-bolt %t.Oz.exe -o %t.Oz.split --reorder-blocks=reverse \
// RUN:   --split-functions --split-strategy=random2 --bolt-seed=1 \
// RUN:   | FileCheck %s
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ \
// RUN:   %t.Oz.exe | FileCheck %s --check-prefix=OUTPUT && \
// RUN:   %t.Oz.bolt | FileCheck %s --check-prefix=OUTPUT && \
// RUN:   %t.Oz.split | FileCheck %s --check-prefix=OUTPUT %}

// Every function gets new code.
// CHECK:      BOLT-INFO: 8 jump tables in 7 functions were analyzed
// CHECK-NEXT: BOLT-INFO: {{[0-9]+}} out of {{[0-9]+}} functions (100.0% of the code) were optimized

// OUTPUT: 1352543585 0

int printf(const char *, ...);

volatile unsigned Sink;

#define NOINLINE __attribute__((noinline))

NOINLINE unsigned f0(unsigned X) {
  Sink += X;
  return X + 1;
}
NOINLINE unsigned f1(unsigned X) {
  Sink -= X;
  return X * 3;
}
NOINLINE unsigned f2(unsigned X) {
  Sink ^= X;
  return X - 5;
}
NOINLINE unsigned f3(unsigned X) {
  Sink |= X;
  return X ^ 9;
}
NOINLINE unsigned f4(unsigned X) {
  Sink &= X;
  return X << 2;
}
NOINLINE unsigned f5(unsigned X) {
  Sink += 2 * X;
  return X >> 1;
}
NOINLINE unsigned f6(unsigned X) {
  Sink += 3 * X;
  return 0 - X;
}
NOINLINE unsigned f7(unsigned X) {
  Sink += 5 * X;
  return ~X;
}

// Every index from 0 to 11 has a case.
NOINLINE unsigned dense(unsigned X) {
  switch (X) {
  case 0:
    return f0(X) + 3;
  case 1:
    return f1(X) * 5;
  case 2:
    return f2(X) - 7;
  case 3:
    return f3(X) ^ 11;
  case 4:
    return f4(X) + 13;
  case 5:
    return f5(X) * 17;
  case 6:
    return f6(X) - 19;
  case 7:
    return f7(X) ^ 23;
  case 8:
    return f0(X) * 29;
  case 9:
    return f1(X) + 31;
  case 10:
    return f2(X) ^ 37;
  case 11:
    return f3(X) - 41;
  default:
    return 43;
  }
}

// The table has entries for the default case.
NOINLINE unsigned sparse(int X) {
  switch (X) {
  case 10:
    return f0(X) + 3;
  case 12:
    return f1(X) * 5;
  case 15:
    return f2(X) - 7;
  case 16:
    return f3(X) ^ 11;
  case 20:
    return f4(X) + 13;
  case 22:
    return f5(X) * 17;
  case 23:
    return f6(X) - 19;
  case 27:
    return f7(X) ^ 23;
  case 29:
    return f0(X) * 29;
  case 31:
    return f1(X) + 31;
  case 33:
    return f2(X) ^ 37;
  default:
    return 47;
  }
}

enum Kind { K0, K1, K2, K3, K4, K5, K6, K7, K8, K9, K10, K11 };

// The compiler does not compare the index with the number of entries.
NOINLINE unsigned no_default(enum Kind K) {
  switch (K) {
  case K0:
    return f0(1) + 3;
  case K1:
    return f1(2) * 5;
  case K2:
    return f2(3) - 7;
  case K3:
    return f3(4) ^ 11;
  case K4:
    return f4(5) + 13;
  case K5:
    return f5(6) * 17;
  case K6:
    return f6(7) - 19;
  case K7:
    return f7(8) ^ 23;
  case K8:
    return f0(9) * 29;
  case K9:
    return f1(10) + 31;
  case K10:
    return f2(11) ^ 37;
  case K11:
    return f3(12) - 41;
  }
  __builtin_unreachable();
}

// A switch statement in a loop.
NOINLINE unsigned loop(const unsigned char *P, unsigned N) {
  unsigned Acc = 0;
  for (unsigned I = 0; I < N; ++I) {
    switch (P[I]) {
    case 0:
      Acc += f0(Acc);
      break;
    case 1:
      Acc ^= f1(I);
      break;
    case 2:
      Acc *= f2(3);
      break;
    case 3:
      Acc -= f3(I);
      break;
    case 4:
      Acc += f4(1000);
      break;
    case 5:
      Acc = 0 - f5(Acc);
      break;
    case 6:
      Acc >>= f6(1) & 3;
      break;
    case 7:
      Acc += 7 * I;
      break;
    case 8:
      Acc ^= Acc << 3;
      break;
    case 9:
      Acc += f7(Acc) & 0xff;
      break;
    case 10:
      Acc -= 11;
      break;
    default:
      Acc += 13;
      break;
    }
  }
  return Acc;
}

// An index of 64 bits.
NOINLINE unsigned wide(unsigned long X, unsigned Y) {
  switch (X) {
  case 0:
    return f0(Y) + 3;
  case 1:
    return f1(Y) * 5;
  case 2:
    return f2(Y) - 7;
  case 3:
    return f3(Y) ^ 11;
  case 4:
    return f4(Y) + 13;
  case 5:
    return f5(Y) * 17;
  case 6:
    return f6(Y) - 19;
  case 7:
    return f7(Y) ^ 23;
  case 8:
    return f7(Y) ^ 29;
  case 9:
    return f6(Y) ^ 31;
  case 10:
    return f5(Y) ^ 37;
  default:
    return 53;
  }
}

// Two tables in a function, one of them used in a case of the other one.
NOINLINE unsigned nested(unsigned X, unsigned Y) {
  unsigned R = 0;
  switch (X) {
  case 0:
    R = f0(Y);
    break;
  case 1:
    R = f1(Y);
    break;
  case 2:
    switch (Y) {
    case 0:
      R = f2(X) + 1;
      break;
    case 1:
      R = f3(X) + 2;
      break;
    case 2:
      R = f4(X) + 3;
      break;
    case 3:
      R = f5(X) + 4;
      break;
    case 4:
      R = f6(X) + 5;
      break;
    case 5:
      R = f7(X) + 6;
      break;
    case 6:
      R = f0(X) + 7;
      break;
    case 7:
      R = f1(X) + 8;
      break;
    case 8:
      R = f2(X) + 9;
      break;
    case 9:
      R = f3(X) + 10;
      break;
    case 10:
      R = f4(X) + 11;
      break;
    default:
      R = 59;
      break;
    }
    break;
  case 3:
    R = f3(Y);
    break;
  case 4:
    R = f4(Y);
    break;
  case 5:
    R = f5(Y);
    break;
  case 6:
    R = f6(Y);
    break;
  case 7:
    R = f7(Y);
    break;
  case 8:
    R = f0(Y) + 61;
    break;
  case 9:
    R = f1(Y) + 67;
    break;
  case 10:
    R = f2(Y) + 71;
    break;
  default:
    R = 73;
    break;
  }
  return R * 3 + 1;
}

// The cases select the next case.
NOINLINE unsigned machine(const unsigned char *P, unsigned N) {
  unsigned State = 0;
  unsigned Acc = 1;
  for (unsigned I = 0; I < N; ++I) {
    switch (State) {
    case 0:
      Acc += P[I];
      State = P[I] % 11;
      break;
    case 1:
      Acc *= 3;
      State = 2;
      break;
    case 2:
      Acc ^= P[I] << 4;
      State = (Acc >> 3) % 11;
      break;
    case 3:
      Acc -= 5;
      State = 7;
      break;
    case 4:
      Acc += f4(P[I]);
      State = 0;
      break;
    case 5:
      Acc = Acc * 5 + 1;
      State = P[I] & 7;
      break;
    case 6:
      Acc ^= 0x55;
      State = 10;
      break;
    case 7:
      Acc += I;
      State = 9;
      break;
    case 8:
      Acc = ~Acc;
      State = 1;
      break;
    case 9:
      Acc += 9;
      State = (P[I] + 3) % 11;
      break;
    case 10:
      Acc -= P[I];
      State = 5;
      break;
    default:
      __builtin_unreachable();
    }
  }
  return Acc + State;
}

int main(void) {
  unsigned S = 0;
  for (int I = -2; I < 40; ++I)
    S = S * 31 + dense(I) + sparse(I) + Sink;
  for (int I = 0; I < 12; ++I)
    S = S * 31 + no_default((enum Kind)I) + Sink;
  unsigned char Buffer[200];
  for (unsigned I = 0; I < sizeof(Buffer); ++I)
    Buffer[I] = (I * 7 + I / 13) % 12;
  S = S * 31 + loop(Buffer, sizeof(Buffer));
  for (unsigned I = 0; I < 13; ++I)
    S = S * 31 + wide(I, I + 1) + Sink;
  for (unsigned X = 0; X < 12; ++X)
    for (unsigned Y = 0; Y < 12; ++Y)
      S = S * 31 + nested(X, Y) + Sink;
  S = S * 31 + machine(Buffer, sizeof(Buffer));
  printf("%u %u\n", S, Sink);
  return 0;
}
