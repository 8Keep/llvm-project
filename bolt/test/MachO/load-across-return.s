## A returned function pointer and the next function's data argument both
## use x0, but a load from the latter does not read the function's code.
## Compile the caller separately so the calls and the load remain visible.
# RUN: %clang %macho_cflags -O2 -c %S/Inputs/return-and-load.c -o %t.o
# RUN: %clang %macho_cflags -O2 -c -DCALLER %S/Inputs/return-and-load.c -o %t.main.o
# RUN: %macho_lld %t.o %t.main.o -o %t.exe
# RUN: llvm-objdump -d --no-show-raw-insn %t.exe | FileCheck %s --check-prefix=INPUT
# RUN: %macho_bolt %t.exe -o %t.bolt | FileCheck %s
# RUN: llvm-objdump -d --no-show-raw-insn %t.bolt | FileCheck %s --check-prefix=CODE
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe && %t.bolt %}

# INPUT:      <_setter>:
# INPUT-NEXT: adr x0, {{.*}} <_victim>
# INPUT:      ret
# INPUT:      <_getter>:
# INPUT-NEXT: ldr w0, [x0]
# CHECK: 4 functions were emitted, 4 of them are redirected
# CODE:      <_victim>:
# CODE-NEXT: b 0x[[#%x,NEW:]] <_victim>
# CODE:      Disassembly of section __BOLT,__text:
# CODE:      {{^0*}}[[#NEW]] <_victim>:
