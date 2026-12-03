// The new code of these functions is out of reach of a branch from their
// original code, so each entry needs a branch island. The header padding has
// room for a bank of branch islands. BOLT moves as many functions as the
// unwind table has room for; its estimate of the table allows for the startup
// code of an instrumented output, and in an output without that code the
// allowance has room for the entries that describe the bank. Check that BOLT
// keeps the bank, so that the entries that it has room for get their branch
// islands.

// RUN: %clang %macho_cflags -O2 -fno-stack-protector -c %s -o %t.o
// RUN: %macho_lld_nopad %t.o -headerpad 0x200 -o %t
// RUN: llvm-readobj --sections %t | FileCheck %s --check-prefix=INPUT
// RUN: %macho_bolt %t -o %t.out 2>&1 | FileCheck %s \
// RUN:   --implicit-check-not="no room in the unwind table for the entries"
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.out %}

// The DWARF unwind information of big() follows the unwind table.
// INPUT: Name: __unwind_info
// INPUT: Name: __eh_frame

// CHECK: BOLT-INFO: the unwind table has room for the new code of [[#MOVED:]] out of 4098 functions that have unwind information.
// CHECK: BOLT-INFO: entry redirects: 0 direct, 17 via branch islands, [[#MOVED - 17]] not redirected{{$}}
// CHECK-NEXT: BOLT-INFO: [[#MOVED - 17]] entries: no room for a branch island{{$}}

extern int puts(const char *);
volatile int sink;
__attribute__((noinline)) int helper(int x) { return x * 3 + 1; }

// Four functions with different frames, so that the unwind table has an entry
// for almost every function: 4,096 functions need more room for the entries
// of their new code than a table can gain in the last page of its segment.
#define GROUP(N)                                                               \
  __attribute__((noinline)) int a##N(int x) { return x * 5 + 0x##N; }          \
  __attribute__((noinline)) int b##N(int x) {                                  \
    sink += x;                                                                 \
    puts("b");                                                                 \
    return sink + 0x##N;                                                       \
  }                                                                            \
  __attribute__((noinline)) int c##N(int x) {                                  \
    return helper(x + 1) + helper(x) + 0x##N;                                  \
  }                                                                            \
  __attribute__((noinline)) int d##N(int x) {                                  \
    int s = 0;                                                                 \
    for (int j = 0; j < x; ++j)                                                \
      s += helper(j) ^ 0x##N;                                                  \
    return s;                                                                  \
  }
#define GROUPS_4(N) GROUP(N##0) GROUP(N##1) GROUP(N##2) GROUP(N##3)
#define GROUPS_16(N) GROUPS_4(N##0) GROUPS_4(N##1) GROUPS_4(N##2) GROUPS_4(N##3)
#define GROUPS_64(N)                                                           \
  GROUPS_16(N##0) GROUPS_16(N##1) GROUPS_16(N##2) GROUPS_16(N##3)
#define GROUPS_256(N)                                                          \
  GROUPS_64(N##0) GROUPS_64(N##1) GROUPS_64(N##2) GROUPS_64(N##3)
GROUPS_256(0)
GROUPS_256(1)
GROUPS_256(2)
GROUPS_256(3)

// A leaf function whose frame is too large for a compact unwind encoding has
// DWARF unwind information: the image has __eh_frame after the unwind table,
// so the table cannot grow where it is.
__attribute__((noinline)) int big(int x) {
  volatile int buffer[20000];
  int i = x & 0xfff;
  buffer[i] = 2;
  buffer[19999 - i] = 1;
  return buffer[i] + buffer[19999 - i];
}

// The new code is after the data, more than 128 MiB after the functions.
char gap[200 << 20];

// big() returns 3. Run without arguments, a00000() returns 5.
int main(int argc, char **argv) {
  return big(argc) != 3 || a00000(argc) != 5 || gap[argc] != 0;
}
