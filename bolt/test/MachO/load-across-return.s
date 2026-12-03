## Negative boundary control for cross-branch load scanning: a returned
## function pointer and the next function's data argument both use x0, but
## the scan follows a single direct branch and not a return or call, so a
## load from the data argument does not falsely keep _victim in place.
## Compile the caller separately so the calls and the load remain visible.
##
## Note: this control also passes on the parent (before cross-branch
## scanning); load-across-branch.s is the positive test that discriminates
## this change.
# RUN: %clang %macho_cflags -O2 -c %S/Inputs/return-and-load.c -o %t.o
# RUN: %clang %macho_cflags -O2 -c -DCALLER %S/Inputs/return-and-load.c -o %t.main.o
# RUN: %macho_lld %t.o %t.main.o -o %t.exe
# RUN: llvm-objdump -d --no-show-raw-insn %t.exe | FileCheck %s --check-prefix=INPUT
# RUN: %macho_bolt %t.exe -o /dev/null -v=2 | FileCheck %s \
# RUN:   --implicit-check-not="_victim is skipped"

# INPUT:      <_setter>:
# INPUT-NEXT: adr x0, {{.*}} <_victim>
# INPUT:      ret
# INPUT:      <_getter>:
# INPUT-NEXT: ldr w0, [x0]
# CHECK:      BOLT-INFO: Target architecture: aarch64
# CHECK-NOT:  are skipped:
