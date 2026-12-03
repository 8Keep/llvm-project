// Check that exceptions pass through moved functions next to functions that
// are skipped in an arm64 Mach-O executable whose unwind table has no room
// for the new code: the table of the output leaves out the entries of the
// code of the input that no longer runs, with the entries of its
// exception tables, and keeps those of the skipped functions.

// RUN: %clang %macho_cflags -O2 -c %s -o %t.o
// RUN: %macho_lld_nopad -headerpad 0xc0 -lc++abi %t.o -o %t.raw
// RUN: %python %S/Inputs/tighten-unwind.py %t.raw %t.exe 112
// RUN: llvm-nm -n %t.exe > %t.in.txt
// RUN: llvm-objdump --macho --unwind-info %t.exe >> %t.in.txt
// RUN: FileCheck %s --check-prefix=INPUT < %t.in.txt

// DEFINE: %{bolt} = llvm-bolt %t.exe --skip-funcs=_keep1,_keep2,_keep3
// RUN: %{bolt} -o %t.keep --macho-reuse-unwind-entries=0 \
// RUN:   | FileCheck %s --check-prefix=KEEP
// RUN: %{bolt} -o %t.bolt | FileCheck %s
// RUN: llvm-nm -n %t.bolt > %t.out.txt
// RUN: llvm-objdump --macho --unwind-info %t.bolt >> %t.out.txt
// RUN: FileCheck %s --check-prefix=OUTPUT < %t.out.txt
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.raw | FileCheck %s --check-prefix=RESULT %}
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.bolt | FileCheck %s --check-prefix=RESULT %}

// The same with the functions split and their blocks in another order: both
// parts of the four functions that catch or clean up have an exception
// table. The parts need more entries than the table above has room for.
// RUN: %python %S/Inputs/tighten-unwind.py %t.raw %t.more 152
// RUN: llvm-bolt %t.more --skip-funcs=_keep1,_keep2,_keep3 -o %t.split \
// RUN:   --reorder-blocks=reverse --split-functions \
// RUN:   --split-strategy=random2 --split-eh --bolt-seed=3 \
// RUN:   | FileCheck %s --check-prefix=SPLIT
// RUN: llvm-objdump --macho --unwind-info %t.split \
// RUN:   | FileCheck %s --check-prefix=SPLIT-TABLE
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.split | FileCheck %s --check-prefix=RESULT %}

// KEEP:     BOLT-INFO: the unwind table has room for the new code of 4 out of 6 functions that have unwind information.
// KEEP-NOT: reuses the table entries

// CHECK-NOT: the unwind table has room for
// CHECK:     BOLT-INFO: the plan of the unwind table reuses the table entries of 6 moved functions: BOLT expects their original code not to run
// CHECK:     BOLT-INFO: 6 out of 9 functions
// CHECK:     BOLT-INFO: entry redirects: 6 direct, 0 via branch islands, 0 not redirected

// SPLIT:     BOLT-INFO: the plan of the unwind table reuses the table entries of 6 moved functions
// SPLIT:     BOLT-INFO: 6 out of 9 functions
// The exception tables of the three skipped functions, then eight of the
// new code.
// SPLIT-TABLE:      LSDA descriptors:
// SPLIT-TABLE-NEXT: [0]: function offset=0x00000{{.*}}
// SPLIT-TABLE-NEXT: [1]: function offset=0x00000{{.*}}
// SPLIT-TABLE-NEXT: [2]: function offset=0x00000{{.*}}
// SPLIT-TABLE-NEXT: [3]: function offset=0x0000{{[1-9a-f].*}}
// SPLIT-TABLE:      [10]: function offset=0x0000{{[1-9a-f].*}}
// SPLIT-TABLE-NEXT: Second level indices:

// RESULT: sum=12 cleanups=330

// Every function but _thrower has an exception table.
// INPUT:      [[#%x,MOVE1:]] T _move1
// INPUT:      [[#%x,KEEP1:]] T _keep1
// INPUT:      [[#%x,MOVE2:]] T _move2
// INPUT:      [[#%x,KEEP2:]] T _keep2
// INPUT:      [[#%x,MOVE3:]] T _move3
// INPUT:      [[#%x,KEEP3:]] T _keep3
// INPUT:      [[#%x,CATCHER:]] T _catcher
// INPUT:      LSDA descriptors:
// INPUT-NEXT:   [0]: function offset=0x{{0*}}[[#MOVE1 - 0x100000000]], LSDA offset
// INPUT-NEXT:   [1]: function offset=0x{{0*}}[[#KEEP1 - 0x100000000]], LSDA offset
// INPUT-NEXT:   [2]: function offset=0x{{0*}}[[#MOVE2 - 0x100000000]], LSDA offset
// INPUT-NEXT:   [3]: function offset=0x{{0*}}[[#KEEP2 - 0x100000000]], LSDA offset
// INPUT-NEXT:   [4]: function offset=0x{{0*}}[[#MOVE3 - 0x100000000]], LSDA offset
// INPUT-NEXT:   [5]: function offset=0x{{0*}}[[#KEEP3 - 0x100000000]], LSDA offset
// INPUT-NEXT:   [6]: function offset=0x{{0*}}[[#CATCHER - 0x100000000]], LSDA offset

// The skipped functions keep their entries and their exception tables.
// The entries of the functions that moved are in the new code only.
// OUTPUT:      [[#%x,THROWER:]] T _thrower
// OUTPUT:      [[#%x,KEEP1:]] T _keep1
// OUTPUT:      [[#%x,KEEP2:]] T _keep2
// OUTPUT:      [[#%x,KEEP3:]] T _keep3
// OUTPUT:      [[#%x,NEW_THROWER:]] s _thrower
// OUTPUT:      [[#%x,NEW_MOVE1:]] s _move1
// OUTPUT:      [[#%x,NEW_MOVE2:]] s _move2
// OUTPUT:      [[#%x,NEW_MOVE3:]] s _move3
// OUTPUT:      [[#%x,NEW_CATCHER:]] s _catcher
// OUTPUT:      LSDA descriptors:
// OUTPUT-NEXT:   [0]: function offset=0x{{0*}}[[#KEEP1 - 0x100000000]], LSDA offset
// OUTPUT-NEXT:   [1]: function offset=0x{{0*}}[[#KEEP2 - 0x100000000]], LSDA offset
// OUTPUT-NEXT:   [2]: function offset=0x{{0*}}[[#KEEP3 - 0x100000000]], LSDA offset
// OUTPUT-NEXT:   [3]: function offset=0x{{0*}}[[#NEW_MOVE1 - 0x100000000]], LSDA offset
// OUTPUT-NEXT:   [4]: function offset=0x{{0*}}[[#NEW_MOVE2 - 0x100000000]], LSDA offset
// OUTPUT-NEXT:   [5]: function offset=0x{{0*}}[[#NEW_MOVE3 - 0x100000000]], LSDA offset
// OUTPUT-NEXT:   [6]: function offset=0x{{0*}}[[#NEW_CATCHER - 0x100000000]], LSDA offset
// OUTPUT-NEXT: Second level indices:
// The table starts where it started, with an entry without unwind
// information for the dead code of _thrower and _move1.
// OUTPUT:        [0]: function offset=0x{{0*}}[[#THROWER - 0x100000000]], encoding[{{.*}}]=0x00000000
// OUTPUT-NEXT:   function offset=0x{{0*}}[[#KEEP1 - 0x100000000]], encoding[{{.*}}]=0x5{{.*}}
// OUTPUT-NEXT:   function offset=0x{{0*}}[[#KEEP2 - 0x100000000]], encoding[{{.*}}]=0x5{{.*}}
// OUTPUT-NEXT:   function offset=0x{{0*}}[[#KEEP3 - 0x100000000]], encoding[{{.*}}]=0x5{{.*}}
// OUTPUT-NEXT:   function offset=0x{{.*}}, encoding[{{.*}}]=0x00000000
// OUTPUT-NEXT:   function offset=0x{{0*}}[[#NEW_THROWER - 0x100000000]], encoding

extern "C" int printf(const char *, ...);

struct Guard {
  int &Counter;
  ~Guard() { ++Counter; }
};

extern "C" {

__attribute__((noinline)) int thrower(int X) {
  if (X > 2)
    throw X;
  return X;
}

__attribute__((noinline)) int move1(int X, int &Cleanups) {
  Guard G{Cleanups};
  return thrower(X) + 1;
}

__attribute__((noinline)) int keep1(int X, int &Cleanups) {
  Guard G{Cleanups};
  return move1(X, Cleanups) + 1;
}

__attribute__((noinline)) int move2(int X, int &Cleanups) {
  Guard G{Cleanups};
  return keep1(X, Cleanups) + 1;
}

__attribute__((noinline)) int keep2(int X, int &Cleanups) {
  Guard G{Cleanups};
  return move2(X, Cleanups) + 1;
}

__attribute__((noinline)) int move3(int X, int &Cleanups) {
  try {
    return keep2(X, Cleanups) + 1;
  } catch (int) {
    Cleanups += 100;
    throw;
  }
}

__attribute__((noinline)) int keep3(int X, int &Cleanups) {
  Guard G{Cleanups};
  return move3(X, Cleanups) + 1;
}

__attribute__((noinline)) int catcher(int X, int &Cleanups) {
  try {
    return keep3(X, Cleanups) + 1;
  } catch (int E) {
    return -E;
  }
}

} // extern "C"

int main() {
  int Cleanups = 0;
  int Sum = 0;
  for (int I = 0; I < 6; ++I)
    Sum += catcher(I, Cleanups);
  printf("sum=%d cleanups=%d\n", Sum, Cleanups);
  return 0;
}
