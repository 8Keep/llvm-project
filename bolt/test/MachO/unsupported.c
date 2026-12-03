// Check the diagnostics for Mach-O files that BOLT does not support.

// RUN: %clang %macho_cflags -O2 -c %s -o %t.o
// RUN: %macho_lld %t.o -o %t.exe
// An x86-64 file is not rejected: see X86/MachO. Make the input an arm64e one,
// which only takes a different CPU subtype in the header.
// RUN: %python -c "import sys; d = bytearray(open(sys.argv[1], 'rb').read()); d[8] = 2; open(sys.argv[2], 'wb').write(d)" %t.exe %t.arm64e.exe
// RUN: not llvm-bolt %t.arm64e.exe -o %t.null 2>&1 \
// RUN:   | FileCheck %s --check-prefix=ARM64E
// ARM64E: arm64e Mach-O files are not supported

// Only files for macOS: an image for iOS has the same format.
// RUN: %clang --target=arm64-apple-ios16 -O2 -c %s -o %t.ios.o
// RUN: ld64.lld -arch arm64 -platform_version ios 16.0 16.0 -headerpad 0x1000 \
// RUN:   -e _main -undefined dynamic_lookup %t.ios.o -o %t.ios.exe
// RUN: not llvm-bolt %t.ios.exe -o %t.null 2>&1 \
// RUN:   | FileCheck %s --check-prefix=PLATFORM
// PLATFORM: only Mach-O files for macOS are supported

int main(void) { return 0; }
