// A pointer to the original compact unwind table prevents its replacement.
// With --log-file the layout error goes to the log, not to stderr.
// RUN: %clang %macho_cflags -O2 -funwind-tables -c %s -o %t.o
// RUN: %macho_lld %t.o -o %t.exe
// RUN: rm -f %t.out %t.log
// RUN: not %macho_bolt %t.exe -o %t.out --log-file=%t.log > %t.stdout 2> %t.stderr
// RUN: count 0 < %t.stdout
// RUN: FileCheck %s --check-prefix=STDERR --allow-empty < %t.stderr
// RUN: FileCheck %s --implicit-check-not=BOLT-ERROR < %t.log
// RUN: not ls %t.out
// STDERR-NOT: BOLT-
// STDERR-NOT: cannot replace referenced or patched original __unwind_info
// CHECK: BOLT-ERROR: 'cannot plan Mach-O layout': Mach-O writer: cannot replace referenced or patched original __unwind_info.

extern const unsigned char table[] __asm("section$start$__TEXT$__unwind_info");
const unsigned char *volatile pointer = table;

__attribute__((noinline)) int add(int x) { return x + 1; }
int main(int argc, char **argv) { return pointer == 0 || add(argc) == 1; }
