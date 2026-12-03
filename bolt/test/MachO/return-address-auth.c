// A tail call after an ordinary call makes Clang generate a separate
// authentication instruction before the branch. Compare the stack-only
// form with the one that also uses the address of the signing instruction.
// RUN: %clang %macho_cflags -O2 -march=armv9.5-a+pauth-lr \
// RUN:   -mbranch-protection=pac-ret -c %s -o %t.o
// RUN: %macho_lld %t.o -o %t.exe
// RUN: llvm-objdump -d --mattr=+pauth %t.exe | FileCheck %s --check-prefix=SP
// SP:      <_main>:
// SP-NEXT: paciasp
// SP:      autiasp
// SP-NEXT: b {{.*}} <_finish>
// RUN: %clang %macho_cflags -O2 -march=armv9.5-a+pauth-lr \
// RUN:   -mbranch-protection=pac-ret+pc -c %s -o %t.pc.o
// RUN: llvm-objdump -d --mattr=+pauth,+pauth-lr %t.pc.o | FileCheck %s --check-prefix=PC
// PC:      <_main>:
// PC-NEXT: paciasppc
// PC:      autiasppc
// PC-NEXT: b 0x

// A compiler may need DWARF CFI for the same signing instructions.
// Select the rewrite checks from the linked image, not the compiler version.
// RUN: rm -f %t.out
// RUN: %python %S/Inputs/check-auth-unwind.py %s %t.exe %t.out %macho_bolt
// COMPACT: exit 0, wrote output
// COMPACT: _main is skipped: unsupported instruction
// COMPACT: <_main>:
// COMPACT-NEXT: paciasp
// DWARF: exit 0, wrote output
// DWARF: _main is skipped: DWARF unwind information that has no compact encoding
// DWARF: <_main>:
// DWARF-NEXT: paciasp

int puts(const char *);

__attribute__((noinline)) int finish(int n) { return n == 0; }

int main(int argc, char **argv) { return finish(puts(argv[0])); }
