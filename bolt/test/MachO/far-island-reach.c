// The original code of late() is more than 128 MiB after the load commands:
// a branch from its entry reaches no branch island in the header padding,
// however much of it the input has. Check that BOLT reports the entry and
// says that header padding is not what it lacks.
//
// The 4,112 functions before late() are 32 KiB apart.

// RUN: %clang %macho_cflags -O2 -c %s -o %t.o
// RUN: %macho_lld_nopad %t.o -headerpad 0x2000 -o %t.exe
// RUN: %macho_bolt %t.exe --funcs-no-regex=_late -o %t.out > %t.log 2> %t.err
// RUN: FileCheck %s --implicit-check-not=headerpad < %t.log
// RUN: FileCheck %s --check-prefix=WARNING --implicit-check-not=headerpad \
// RUN:   < %t.err
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.out %}

// CHECK: BOLT-INFO: entry redirects: 0 direct, 0 via branch islands, 1 not redirected{{$}}
// CHECK-NEXT: BOLT-INFO: 1 entries: no branch island in reach of the original code{{$}}
// WARNING: BOLT-WARNING: no entry was redirected: the output runs the code of the input. The load commands have room for the branch islands of all functions: the entries that are not redirected are out of reach of the branch islands{{$}}

#define FUNCTION(N)                                                            \
  __attribute__((noinline, aligned(32768))) int f##N(int x) {                  \
    return x - 0x##N;                                                          \
  }
#define F4(N) FUNCTION(N##0) FUNCTION(N##1) FUNCTION(N##2) FUNCTION(N##3)
#define F16(N) F4(N##0) F4(N##1) F4(N##2) F4(N##3)
#define F64(N) F16(N##0) F16(N##1) F16(N##2) F16(N##3)
#define F256(N) F64(N##0) F64(N##1) F64(N##2) F64(N##3)
#define F1024(N) F256(N##0) F256(N##1) F256(N##2) F256(N##3)
#define F4096(N) F1024(N##0) F1024(N##1) F1024(N##2) F1024(N##3)
F4096(0)
F16(10)

__attribute__((noinline)) int late(int x) { return x + 1; }

// The new code is after the data, more than 128 MiB after the functions.
char gap[200 << 20];

int main(int argc, char **argv) { return late(argc) + gap[argc] - 2; }
