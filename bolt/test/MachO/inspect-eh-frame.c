// Clang uses DWARF CFI for the C cleanup personality. The linker writes
// __eh_frame. Inspecting the image still checks options and builds CFGs.
// RUN: %clang %macho_cflags -O2 -fexceptions -fno-builtin -c %s -o %t.o
// RUN: %macho_lld %t.o -o %t.exe
// RUN: not %macho_bolt %t.exe --print-sections --use-old-text -o /dev/null 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION
// OPTION: BOLT-ERROR: -use-old-text is not supported for Mach-O files
// RUN: llvm-objdump --macho --section-headers %t.exe | FileCheck %s --check-prefix=INPUT
// INPUT: __eh_frame

int puts(const char *);

static void finish(int *value) { puts(*value ? "yes" : "no"); }

__attribute__((noinline)) int increment(int n) { return n + 1; }

int main(int argc, char **argv) {
  int value __attribute__((cleanup(finish))) = increment(argc);
  puts("hello");
  return 0;
}
