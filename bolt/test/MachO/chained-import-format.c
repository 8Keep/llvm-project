// The client contains a single imported data symbol and no function. Change
// only the offset and check the format ld64.lld actually writes in each case.
// RUN: %clang %macho_cflags -DPROVIDER -c %s -o %t.provider.o
// RUN: %macho_lld -dylib -install_name @rpath/libformat-data.dylib %t.provider.o -o %t.provider.dylib
// RUN: %clang %macho_cflags -DOFFSET=0x1000000 -c %s -o %t.wide.o
// RUN: %macho_lld -dylib -install_name @rpath/client.dylib -fixup_chains %t.wide.o %t.provider.dylib -o %t.wide.dylib
// RUN: llvm-objdump --macho --chained-fixups %t.wide.dylib | FileCheck %s --check-prefix=WIDE
// WIDE: imports_format = 3 (DYLD_CHAINED_IMPORT_ADDEND64)
// RUN: not %macho_bolt %t.wide.dylib --print-sections -o /dev/null 2>&1 | FileCheck %s --check-prefix=UNSUPPORTED-FORMAT
// UNSUPPORTED-FORMAT: chained imports with 64-bit addends are not supported
// RUN: %clang %macho_cflags -DOFFSET=0x200 -c %s -o %t.narrow.o
// RUN: %macho_lld -dylib -install_name @rpath/client.dylib -fixup_chains %t.narrow.o %t.provider.dylib -o %t.narrow.dylib
// RUN: llvm-objdump --macho --chained-fixups %t.narrow.dylib | FileCheck %s --check-prefix=NARROW
// NARROW: imports_format = 2 (DYLD_CHAINED_IMPORT_ADDEND)
// RUN: %macho_bolt %t.narrow.dylib --print-sections -o /dev/null | FileCheck %s --check-prefix=ACCEPTED
// ACCEPTED: Sections from original binary:

#ifdef PROVIDER
char table[0x1000001];
#else
extern char table[];
char *p = table + OFFSET;
#endif
