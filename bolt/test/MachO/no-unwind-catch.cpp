// Check that BOLT follows the landing pads of a function when it looks for
// the calls that show that a symbol without unwind information is a
// function. The C function of this program is compiled without unwind
// tables, and its only call is in a catch block.

// RUN: %clang %macho_cflags -O1 -c %s -o %t.o
// RUN: %clang %macho_cflags -O1 -x c -DHANDLER -fno-unwind-tables \
// RUN:   -fno-asynchronous-unwind-tables -c %s -o %t.handler.o
// RUN: %macho_lld -lc++abi %t.o %t.handler.o -o %t.exe
// RUN: llvm-bolt %t.exe -o %t.bolt -v=2 \
// RUN:   | FileCheck %s --implicit-check-not='is skipped'
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

// CHECK: BOLT-INFO: 3 out of 3 functions (100.0% of the code) were optimized

#ifdef HANDLER
int handle(int Code) { return Code - 7; }
#else
extern "C" int handle(int);

__attribute__((noinline)) static void fail(int Code) { throw Code; }

int main() {
  try {
    fail(7);
  } catch (int Code) {
    return handle(Code);
  }
  return 1;
}
#endif
