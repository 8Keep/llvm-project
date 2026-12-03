// Clang emits a thread-local descriptor and a zero-fill section for the
// uninitialized variable, in both an executable and a shared library.
// RUN: %clang %macho_cflags -O2 -funwind-tables -c %s -o %t.o
// RUN: %macho_lld %t.o -o %t.exe
// RUN: %macho_lld -dylib -install_name @rpath/libtls.dylib %t.o -o %t.dylib
// RUN: llvm-objdump --macho --private-headers %t.exe | FileCheck %s --check-prefix=INPUT
// RUN: llvm-objdump --macho --private-headers %t.dylib | FileCheck %s --check-prefix=INPUT
// RUN: %macho_bolt %t.exe --print-sections -o /dev/null | FileCheck %s
// RUN: %macho_bolt %t.dylib --print-sections -o /dev/null | FileCheck %s
// INPUT:      sectname __thread_bss
// INPUT-NEXT: segname __DATA
// INPUT:      offset 0
// INPUT:      type S_THREAD_LOCAL_ZEROFILL
// CHECK: BOLT-INFO: __DATA,__thread_bss, 0x{{[0-9a-f]+}}, 4 (0x0, 0), data = 0x0, output data = 0x0 (allocatable) (virtual)

_Thread_local int uninitialized;
int read_tls(void) { return uninitialized; }
int main(void) { return read_tls(); }
