// Check that BOLT emits the functions of an arm64 Mach-O executable into a new
// segment and redirects the entries of their original code.

// RUN: %clang %macho_cflags -O2 -fno-vectorize -c %s -o %t.o
// RUN: %macho_lld %t.o -o %t.exe
// RUN: llvm-bolt %t.exe -o %t.bolt | FileCheck %s
// RUN: llvm-nm -n %t.exe > %t.layout
// RUN: llvm-objdump --macho --private-headers %t.bolt >> %t.layout
// RUN: llvm-nm -n %t.bolt >> %t.layout
// RUN: llvm-objdump --macho --function-starts %t.bolt >> %t.layout
// RUN: llvm-objdump --macho --unwind-info %t.bolt >> %t.layout
// RUN: FileCheck %s --check-prefix=LAYOUT < %t.layout
// RUN: llvm-objdump -d --no-show-raw-insn %t.bolt | FileCheck %s --check-prefix=CODE
// RUN: %macho_bolt %t.exe --funcs=_main -o %t.main | FileCheck %s --check-prefix=ONE
// RUN: llvm-nm -n %t.main | FileCheck %s --check-prefix=ONE-NAME --implicit-check-not=' s _add' --implicit-check-not=' s _fact'
// ONE: 1 functions were emitted, 1 of them are redirected from their original code
// ONE-NAME: s _main{{$}}
// RUN: %macho_bolt %t.exe --macho-keep-uuid -o %t.keep
// RUN: llvm-dwarfdump --uuid %t.exe %t.keep %t.bolt | FileCheck %s --check-prefix=UUID
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ codesign --verify --strict %t.bolt %}
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe > %t.input.stdout && FileCheck %s --check-prefix=SUM < %t.input.stdout %}
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.bolt > %t.output.stdout && FileCheck %s --check-prefix=SUM < %t.output.stdout %}
// SUM: {{^sum=44$}}

// UUID:      UUID: [[ID:[0-9A-Fa-f-]+]] (arm64) {{.*}}.exe{{$}}
// UUID-NEXT: UUID: [[ID]] (arm64) {{.*}}.keep{{$}}
// UUID-NOT:  UUID: [[ID]]
// UUID-NEXT: (arm64) {{.*}}.bolt{{$}}

// CHECK: BOLT-INFO: 3 out of 3 functions (100.0% of the code) were optimized
// CHECK: BOLT-INFO: 3 functions were emitted, 3 of them are redirected from their original code

// Capture the three input starts. The original symbols retain these
// addresses and the local copies belong to the new segment.
// LAYOUT:      [[#%x,ADD:]] T _add{{$}}
// LAYOUT-NEXT: [[#%x,FACT:]] T _fact{{$}}
// LAYOUT-NEXT: [[#%x,MAIN:]] T _main{{$}}
// LAYOUT:      segname __TEXT
// LAYOUT-NEXT: vmaddr 0x{{0*}}[[#%x,BASE:]]
// LAYOUT:      sectname __text
// LAYOUT-NEXT: segname __TEXT
// LAYOUT-NEXT: addr 0x{{0*}}[[#ADD]]
// LAYOUT-NEXT: size 0x{{0*}}[[#%x,TEXT_SIZE:]]
// LAYOUT:      segname __BOLT
// LAYOUT-NEXT: vmaddr 0x{{0*}}[[#%x,BOLT:]]
// LAYOUT:      sectname __text
// LAYOUT-NEXT: segname __BOLT
// LAYOUT-NEXT: addr 0x{{0*}}[[#BOLT]]
// LAYOUT-NEXT: size 0x{{0*}}[[#%x,BOLT_SIZE:]]
// LAYOUT:      segname __LINKEDIT
// LAYOUT:      cmd LC_CODE_SIGNATURE
// LAYOUT:      {{^0*}}[[#ADD]] T _add{{$}}
// LAYOUT-NEXT: {{^0*}}[[#FACT]] T _fact{{$}}
// LAYOUT-NEXT: {{^0*}}[[#MAIN]] T _main{{$}}
// LAYOUT:      {{^0*}}[[#BOLT]] s _add{{$}}
// LAYOUT-NEXT: [[#%x,NEW_FACT:]] s _fact{{$}}
// LAYOUT-NEXT: [[#%x,NEW_MAIN:]] s _main{{$}}
// LAYOUT:      {{^0*}}[[#ADD]]{{$}}
// LAYOUT-NEXT: {{^0*}}[[#FACT]]{{$}}
// LAYOUT-NEXT: {{^0*}}[[#MAIN]]{{$}}
// LAYOUT-NEXT: {{^0*}}[[#BOLT]]{{$}}
// LAYOUT-NEXT: {{^0*}}[[#NEW_FACT]]{{$}}
// LAYOUT-NEXT: {{^0*}}[[#NEW_MAIN]]{{$}}
// LAYOUT-NEXT: Contents of __unwind_info section:

// The first instruction of the original code branches to the new code. The
// branch target is the symbol of the copy, not a compiler-specific opcode.
// CODE:       <_add>:
// CODE-NEXT:    b 0x[[#%x,NEW_ADD:]] <_add>
// CODE:       <_fact>:
// CODE-NEXT:    b 0x[[#%x,NEW_FACT:]] <_fact>
// CODE:       <_main>:
// CODE-NEXT:    b 0x[[#%x,NEW_MAIN:]] <_main>
// CODE:       Disassembly of section __BOLT,__text:
// CODE:       {{0*}}[[#NEW_ADD]] <_add>:
// CODE:       {{0*}}[[#NEW_FACT]] <_fact>:
// CODE:       {{0*}}[[#NEW_MAIN]] <_main>:
// A call from new code reaches the new code of its target directly.
// CODE:         bl 0x[[#NEW_FACT]] <_fact>

// The unwind table describes the original and the new code. Consecutive
// functions that are unwound the same way share an entry.
// LAYOUT:      Top level indices:
// LAYOUT:      [1]: function offset=0x{{0*}}[[#BOLT + BOLT_SIZE - BASE]], 2nd level page offset=0x00000000
// LAYOUT:      Second level indices:
// LAYOUT:      [0]: function offset=0x{{0*}}[[#ADD - BASE]], encoding[{{[0-9]+}}]=[[LEAF:0x02[0-9a-f]+]]
// LAYOUT-NEXT: [1]: function offset=0x{{0*}}[[#MAIN - BASE]], encoding[{{[0-9]+}}]=[[FRAME:0x04[0-9a-f]+]]
// LAYOUT-NEXT: [2]: function offset=0x{{0*}}[[#ADD + TEXT_SIZE - BASE]], encoding[{{[0-9]+}}]=0x00000000
// LAYOUT-NEXT: [3]: function offset=0x{{0*}}[[#BOLT - BASE]], encoding[{{[0-9]+}}]=[[LEAF]]
// LAYOUT-NEXT: [4]: function offset=0x{{0*}}[[#NEW_MAIN - BASE]], encoding[{{[0-9]+}}]=[[FRAME]]
// LAYOUT-NOT: function offset

int printf(const char *, ...);

__attribute__((noinline)) int add(int a, int b) { return a + b; }

__attribute__((noinline)) int fact(int n) {
  int r = 1;
  for (int i = 2; i <= n; ++i)
    r *= i;
  return r;
}

int (*volatile indirect)(int, int) = add;

int main(int argc, char **argv) {
  int sum = 0;
  for (int i = 0; i < 5; ++i)
    sum += indirect(i, fact(i));
  printf("sum=%d\n", sum);
  return sum == 44 ? 0 : 1;
}
