// Check the profile of an instrumented arm64 Mach-O executable for blocks
// that end in a call that does not return: a function of the C++ runtime, and
// a function of the program that ends in such a call. Nothing follows such a
// call, so the count of its block is not the count of what comes after it.
// A function of a library of the program that has the name of a function
// that does not return is not one.

// REQUIRES: bolt-runtime-darwin-arm64
// RUN: %clang %macho_cflags -O1 -fno-builtin -c %s -o %t.o
// RUN: %clang %macho_cflags -O1 -fno-builtin -c %s -DSHIM -o %t.shim.o
// RUN: %macho_lld -dylib -install_name %t.shim.dylib %t.shim.o \
// RUN:   -o %t.shim.dylib
// RUN: ld64.lld -arch arm64 -platform_version macos 13.0 13.0 \
// RUN:   -syslibroot %S/Inputs/MacOSX.sdk %t.shim.dylib -lSystem -lc++abi \
// RUN:   -headerpad 0x1000 %t.o -o %t.exe
// RUN: llvm-nm -m --undefined-only %t.exe | FileCheck %s --check-prefix=BIND
// RUN: rm -f %t.fdata
// RUN: %macho_bolt %t.exe -instrument -o %t.instr \
// RUN:   --instrumentation-file=%t.fdata
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ \
// RUN:   %t.exe > %t.orig && %t.instr > %t.out && diff %t.orig %t.out && \
// RUN:   FileCheck %s --check-prefix=PROFILE < %t.fdata && \
// RUN:   llvm-bolt %t.exe -data %t.fdata -o %t.opt --reorder-blocks=ext-tsp \
// RUN:     --split-functions --split-eh && %t.opt > %t.opt.out && \
// RUN:   diff %t.orig %t.opt.out %}

// The program calls the abort() of its own library.
// BIND: _abort (from {{.*}}shim)

// PROFILE-DAG: 1 _direct {{[0-9a-f]+}} 1 _first 0 0 250
// PROFILE-DAG: 1 _direct {{[0-9a-f]+}} 1 _second 0 0 250
// PROFILE-DAG: 1 _direct {{[0-9a-f]+}} 1 _third 0 0 500
// PROFILE-DAG: 1 _through_function {{[0-9a-f]+}} 1 _first 0 0 250
// PROFILE-DAG: 1 _through_function {{[0-9a-f]+}} 1 _second 0 0 250
// PROFILE-DAG: 1 _through_function {{[0-9a-f]+}} 1 _third 0 0 500
// PROFILE-DAG: 1 _returning_abort {{[0-9a-f]+}} 1 _first 0 0 500
// PROFILE-DAG: 1 _returning_abort {{[0-9a-f]+}} 1 _second 0 0 500
// PROFILE-DAG: 1 _returning_abort {{[0-9a-f]+}} 1 _third 0 0 1000

#ifdef SHIM
extern "C" void abort() {}
#else
extern "C" {
int printf(const char *, ...);
void abort();
volatile unsigned Sink;
__attribute__((noinline)) unsigned first(unsigned X) {
  Sink += X;
  return X + 1;
}
__attribute__((noinline)) unsigned second(unsigned X) {
  Sink += X;
  return X + 2;
}
__attribute__((noinline)) unsigned third(unsigned X) {
  Sink += X;
  return X + 3;
}

__attribute__((noinline)) unsigned direct(unsigned I) {
  if (I % 4 == 0) {
    first(I);
    throw 1;
  }
  if (I % 4 == 1) {
    second(I);
    throw 2.5;
  }
  return third(I);
}

[[noreturn]] __attribute__((noinline)) void fail(int Kind) {
  if (Kind)
    throw 1;
  throw 2.5;
}

__attribute__((noinline)) unsigned through_function(unsigned I) {
  if (I % 4 == 0) {
    first(I);
    fail(1);
  }
  if (I % 4 == 1) {
    second(I);
    fail(0);
  }
  return third(I);
}

__attribute__((noinline)) unsigned returning_abort(unsigned I) {
  if (I % 2) {
    first(I);
    abort();
    second(I);
  }
  return third(I);
}
}

int main() {
  unsigned Hash = 0;
  for (unsigned I = 0; I < 1000; ++I) {
    try {
      Hash += direct(I);
    } catch (int) {
      Hash ^= 5;
    } catch (double) {
      Hash ^= 9;
    }
    try {
      Hash += through_function(I);
    } catch (int) {
      Hash ^= 3;
    } catch (double) {
      Hash ^= 6;
    }
    Hash += returning_abort(I);
  }
  printf("%u\n", Hash);
  return 0;
}
#endif
