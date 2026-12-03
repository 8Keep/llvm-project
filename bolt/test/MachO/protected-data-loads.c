// Check that BOLT treats the data of a segment as variables if the program
// may make the segment writable. A segment of a Mach-O file has the
// protection that it gets when the image is loaded and the maximum that the
// program may give it later. A program can keep variables in a segment that
// is loaded read-only and make it writable with mprotect() only while it
// writes them. ld64.lld writes both protections as -segprot gives them, and
// it replaces adrp and ldr with one PC-relative load.

// RUN: %clang %macho_cflags -O2 -c %s -o %t.o
// RUN: %macho_lld %t.o -segprot __PROTECTED rw r -o %t.exe
// RUN: llvm-objdump --macho --private-headers %t.exe \
// RUN:   | FileCheck %s --check-prefix=SEGMENT
// RUN: llvm-objdump -d --no-show-raw-insn %t.exe \
// RUN:   | FileCheck %s --check-prefix=INPUT
// RUN: llvm-bolt %t.exe -o %t.bolt -v=2 | FileCheck %s --check-prefix=BOLT
// RUN: llvm-objdump -d --no-show-raw-insn %t.bolt | FileCheck %s
// RUN: llvm-bolt %t.exe -o %t.simplified -v=2 --simplify-rodata-loads \
// RUN:   | FileCheck %s --check-prefix=PASS
// RUN: llvm-objdump -d --no-show-raw-insn %t.simplified | FileCheck %s
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt && %t.simplified %}

// SEGMENT:      segname __PROTECTED
// SEGMENT:      maxprot rw-
// SEGMENT-NEXT: initprot r--

// INPUT:      <_read_rate>:
// INPUT:        ldr d0, 0x{{[0-9a-f]+}} <_Rate>
// INPUT:      <_read_count>:
// INPUT:        ldr x0, 0x{{[0-9a-f]+}} <_Count>

// A vector register cannot hold an address, and a copy of a variable is not
// the variable: the function is skipped.
// BOLT-DAG: BOLT-INFO: _read_rate is skipped: PC-relative load of a variable{{$}}
// BOLT-DAG: BOLT-INFO: 2 out of 3 functions ({{[0-9.]+}}% of the code) were optimized

// The pass that replaces a load of a constant with the constant leaves the
// load of a variable.
// PASS: BOLT-INFO: simplified 0 out of 0 loads from statically computed addresses

// CHECK:      Disassembly of section __BOLT,__text:
// CHECK:      <_read_count>:
// CHECK-NEXT:   adrp x0, 0x
// CHECK-NEXT:   ldr x0, [x0{{.*}}]
// CHECK-NEXT:   ret

// The same file with a segment that the program may not make writable: the
// data are constants. The program cannot run its test then.
// RUN: %macho_lld %t.o -segprot __PROTECTED r r -o %t.constant
// RUN: llvm-bolt %t.constant -o %t.constant.bolt -v=2 --simplify-rodata-loads \
// RUN:   | FileCheck %s --check-prefix=CONSTANT
// CONSTANT: BOLT-INFO: simplified 1 out of 1 loads from statically computed addresses
// CONSTANT: BOLT-INFO: 3 out of 3 functions (100.0% of the code) were optimized

extern int mprotect(void *, unsigned long, int);

__attribute__((section("__PROTECTED,__vars"), aligned(16384))) double Rate =
    0.5;
__attribute__((section("__PROTECTED,__vars"))) unsigned long Count = 7;

__attribute__((noinline)) double read_rate(void) { return Rate; }

__attribute__((noinline)) unsigned long read_count(void) { return Count; }

int main(void) {
  // PROT_READ | PROT_WRITE
  if (mprotect(&Rate, 16384, 3) != 0)
    return 2;
  Rate = 3.75;
  Count = 42;
  return read_rate() != 3.75 || read_count() != 42;
}
