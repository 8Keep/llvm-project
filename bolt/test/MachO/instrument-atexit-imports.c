// Check which import of atexit llvm-bolt lets the startup code of an
// instrumented arm64 Mach-O executable call to register the exit routine of
// the runtime. The call runs before main, so the import has to be the
// symbol of the system library: a function of that name in another library
// is not called. And the stub of a weak import is not called: it does not
// test the pointer, which is null if the symbol is missing.

// REQUIRES: bolt-runtime-darwin-arm64
// DEFINE: %{link} = %macho_lld_nopad -headerpad 0x1000
// DEFINE: %{bolt} = %macho_bolt -instrument --instrumentation-file=%t.fdata

// atexit of a library that is linked before the system library.
// RUN: %clang %macho_cflags -O2 -DLIBRARY -c %s -o %t.lib.o
// RUN: %{link} -dylib -install_name @rpath/libother.dylib %t.lib.o \
// RUN:   -o %t.libother.dylib
// RUN: %clang %macho_cflags -O2 -c %s -o %t.o
// RUN: %{link} %t.libother.dylib %S/Inputs/instrument-exit.tbd %t.o \
// RUN:   -o %t.other
// RUN: %{bolt} %t.other -o %t.other.out 2>&1 | FileCheck %s \
// RUN:   --check-prefix=OTHER --implicit-check-not='is registered with'
// OTHER:      BOLT-INFO: Mach-O instrumentation: the exit routine of the runtime only runs when main returns, not when the program calls exit(); _atexit: the stub at 0x{{[0-9a-f]+}} in __TEXT,__stubs is for a symbol of @rpath/libother.dylib, which is not the system library;
// OTHER:      BOLT-WARNING: Mach-O instrumentation: profiles are written only when main returns: no atexit import

// atexit of the system library as a weak import: the startup code tests the
// pointer and calls through it.
// RUN: %clang %macho_cflags -O2 -DWEAK -c %s -o %t.weak.o
// RUN: %{link} %S/Inputs/instrument-exit.tbd %t.weak.o -o %t.weak
// RUN: %{bolt} %t.weak -o %t.weak.out 2>&1 | FileCheck %s \
// RUN:   --check-prefix=WEAK --implicit-check-not='only when main returns'
// WEAK:      BOLT-INFO: Mach-O instrumentation: the exit routine of the runtime is registered with _atexit of /usr/lib/libSystem.B.dylib through the pointer at 0x{{[0-9a-f]+}} in __DATA_CONST,__got{{$}}
// WEAK-NEXT: BOLT-INFO: _atexit: the stub at 0x{{[0-9a-f]+}} in __TEXT,__stubs is not used: the symbol is a weak import{{$}}

#ifdef LIBRARY

int atexit(void (*function)(void)) { return function == 0; }

#else

int puts(const char *);
#ifdef WEAK
extern int atexit(void (*)(void)) __attribute__((weak_import));
#else
int atexit(void (*)(void));
#endif

static void bye(void) { puts("bye"); }

__attribute__((noinline)) int work(int x) { return x * 3 + 1; }

int main(int argc, char **argv) {
#ifdef WEAK
  if (atexit)
#endif
    atexit(bye);
  return work(argc) == 4 ? 0 : 1;
}

#endif
