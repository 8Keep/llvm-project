// Check that a function of an arm64 Mach-O executable is skipped if the image
// has the address of the end of its section and the section is not
// __TEXT,__text: a program can take the bounds of a section from the linker.
// main is alone in a section, and the program looks for a frame of a backtrace
// whose return address is between the bounds of that section, like the tests of
// libunwind do. The new code of a function is in another segment, so main has
// to be skipped. BOLT sees that the code forms the address of the end of the
// section, or that a pointer in data has it.

// RUN: %clang %macho_cflags -O2 -funwind-tables -c %s -o %t.o
// RUN: %macho_lld %S/Inputs/unwind.tbd %t.o -o %t.exe
// RUN: llvm-bolt %t.exe -o /dev/null -v=2 | FileCheck %s --check-prefixes=CHECK,IN-CODE \
// RUN:   --implicit-check-not="BOLT-INFO: _foo{{(/[0-9]+)?}} is skipped" \
// RUN:   --implicit-check-not="BOLT-INFO: _frame{{(/[0-9]+)?}} is skipped"

// The bounds are in data: pointers that the dynamic linker finds through
// chained fixups, and through rebase opcodes.
// RUN: %clang %macho_cflags -O2 -funwind-tables -DPOINTERS -c %s -o %t.p.o
// RUN: %macho_lld -fixup_chains %S/Inputs/unwind.tbd %t.p.o -o %t.p.exe
// RUN: llvm-objdump --macho --chained-fixups %t.p.exe | FileCheck %s --check-prefix=CHAINED
// RUN: llvm-bolt %t.p.exe -o /dev/null -v=2 | FileCheck %s --check-prefixes=CHECK,IN-DATA \
// RUN:   --implicit-check-not="BOLT-INFO: _foo{{(/[0-9]+)?}} is skipped"
// RUN: %macho_lld -no_fixup_chains %S/Inputs/unwind.tbd %t.p.o -o %t.r.exe
// RUN: llvm-objdump --macho --rebase %t.r.exe | FileCheck %s --check-prefix=REBASE
// RUN: llvm-bolt %t.r.exe -o /dev/null -v=2 | FileCheck %s --check-prefixes=CHECK,IN-DATA \
// RUN:   --implicit-check-not="BOLT-INFO: _foo{{(/[0-9]+)?}} is skipped"

// CHAINED: chained fixups header
// REBASE:  __DATA   __data {{.*}} pointer

// With the bounds in code only main stays. With the bounds in data,
// the callback also stays because it contains a PC-relative load.
// IN-DATA: BOLT-INFO: _frame/1 is skipped: unsupported instruction
// IN-CODE: BOLT-INFO: the code at 0x{{.*}} forms the address of the end of the section __TEXT,__main_func
// IN-DATA: BOLT-INFO: a pointer in data has the address of the end of the section __TEXT,__main_func
// CHECK:      BOLT-INFO: _main is skipped: code or data with the address of the end of its section
// IN-DATA-NEXT: BOLT-INFO:   1 functions ({{.*}}% of the code) are skipped: unsupported instruction
// CHECK-NEXT:   BOLT-INFO:   1 functions ({{.*}}% of the code) are skipped: code or data with the address of the end of its section
// CHECK-NOT: are skipped

typedef unsigned long uintptr_t;
struct _Unwind_Context;
int _Unwind_Backtrace(int (*)(struct _Unwind_Context *, void *), void *);
uintptr_t _Unwind_GetIP(struct _Unwind_Context *);
void exit(int);

extern char main_start __asm("section$start$__TEXT$__main_func");
extern char main_end __asm("section$end$__TEXT$__main_func");

#ifdef POINTERS
char *volatile bounds[2] = {&main_start, &main_end};
#define START bounds[0]
#define END bounds[1]
#else
#define START (&main_start)
#define END (&main_end)
#endif

// Ends the program with status 0 at the frame of main.
static int frame(struct _Unwind_Context *context, void *arg) {
  uintptr_t ip = _Unwind_GetIP(context);
  if (ip >= (uintptr_t)START && ip < (uintptr_t)END)
    exit(0);
  return 0;
}

__attribute__((noinline)) void foo(void) { _Unwind_Backtrace(frame, 0); }

__attribute__((section("__TEXT,__main_func,regular,pure_instructions"))) int
main(void) {
  foo();
  return 2;
}
