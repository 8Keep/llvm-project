// Clang uses DWARF CFI for the C cleanup personality. The linker writes
// __eh_frame. Inspecting the image still checks options and builds CFGs.
// RUN: %clang %macho_cflags -O2 -fexceptions -fno-builtin -c %s -o %t.o
// RUN: %macho_lld %t.o -o %t.exe
// RUN: not %macho_bolt %t.exe --print-sections --use-old-text -o /dev/null 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION
// OPTION: BOLT-ERROR: -use-old-text is not supported for Mach-O files
// RUN: %macho_bolt %t.exe --print-sections --print-cfg --print-only=_increment \
// RUN:   -v=2 -o /dev/null | FileCheck %s --check-prefix=INSPECT \
// RUN:   --implicit-check-not='functions were emitted'
// INSPECT: __TEXT,__eh_frame,
// INSPECT: _main is skipped: DWARF unwind information that has no compact encoding
// INSPECT: Binary Function "_increment" after building cfg
// INSPECT: 1 functions ({{.*}}% of the code) are skipped: DWARF unwind information that has no compact encoding
// INSPECT: skipping writing final binary to disk
// RUN: rm -f %t.out
// RUN: not %macho_bolt %t.exe --print-sections -o %t.out 2>&1 \
// RUN:   | FileCheck %s --check-prefix=REJECT
// REJECT: Mach-O rewriting requires an image without __TEXT,__eh_frame
// RUN: not ls %t.out

int puts(const char *);

static void finish(int *value) { puts(*value ? "yes" : "no"); }

__attribute__((noinline)) int increment(int n) { return n + 1; }

int main(int argc, char **argv) {
  int value __attribute__((cleanup(finish))) = increment(argc);
  puts("hello");
  return 0;
}
