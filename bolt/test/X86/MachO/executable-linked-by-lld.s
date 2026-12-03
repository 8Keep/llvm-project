## Check in-place branch shortening and block reordering in an x86-64
## Mach-O executable linked by ld64.lld. The neighboring
## emit_new_binary_with_external_symbol.test covers an Apple-linked input.

# REQUIRES: ld64.lld

# RUN: %clang --target=x86_64-apple-macos13 -c %s -o %t.o
# RUN: %macho_lld_x86_64 %t.o -o %t.exe

## The branches of the input have 32-bit offsets. BOLT emits them with 8-bit
## ones, which moves the code that follows them.
# RUN: llvm-bolt %t.exe -o %t.bolt | FileCheck %s --check-prefix=BOLT
# RUN: llvm-objdump --macho -d --no-print-imm-hex %t.bolt \
# RUN:   | FileCheck %s --check-prefix=ORIGINAL

# BOLT: BOLT-INFO: 2 instructions were shortened

# ORIGINAL:      _main:
# ORIGINAL-NEXT:   pushq %rbp
# ORIGINAL-NEXT:   movq %rsp, %rbp
# ORIGINAL-NEXT:   cmpl $1, %edi
# ORIGINAL-NEXT:   7e {{[0-9a-f]+}} jle 0x[[#%x,NO_ARGUMENTS:]]
# ORIGINAL-NEXT:   leaq {{.*}}(%rip), %rdi ## literal pool for: "arguments"
# ORIGINAL-NEXT:   callq {{.*}} ## symbol stub for: _puts
# ORIGINAL-NEXT:   movl $1001, %eax
# ORIGINAL-NEXT:   eb {{[0-9a-f]+}} jmp 0x[[#%x,EXIT:]]
# ORIGINAL-NEXT: [[#NO_ARGUMENTS]]: {{.*}} movl $1002, %eax
# ORIGINAL-NEXT:   addl $2, %eax
# ORIGINAL-NEXT: [[#EXIT]]: {{.*}} popq %rbp
# ORIGINAL-NEXT:   retq

# RUN: llvm-bolt %t.exe -o %t.reversed -reorder-blocks=reverse \
# RUN:   | FileCheck %s --check-prefix=BOLT-REVERSED
# RUN: llvm-objdump --macho -d --no-print-imm-hex %t.reversed \
# RUN:   | FileCheck %s --check-prefix=REVERSED

# BOLT-REVERSED: BOLT-INFO: basic block reordering modified layout of 1 functions

# REVERSED:      _main:
# REVERSED-NEXT:   pushq %rbp
# REVERSED-NEXT:   movq %rsp, %rbp
# REVERSED-NEXT:   cmpl $1, %edi
# REVERSED-NEXT:   jle 0x[[#%x,NO_ARGUMENTS:]]
# REVERSED-NEXT:   jmp 0x[[#%x,ARGUMENTS:]]
# REVERSED-NEXT: [[#%x,EXIT:]]: {{.*}} popq %rbp
# REVERSED-NEXT:   retq
# REVERSED-NEXT: [[#NO_ARGUMENTS]]: {{.*}} movl $1002, %eax
# REVERSED-NEXT:   addl $2, %eax
# REVERSED-NEXT:   jmp 0x[[#EXIT]]
# REVERSED-NEXT: [[#ARGUMENTS]]: {{.*}} leaq {{.*}}(%rip), %rdi ## literal pool for: "arguments"
# REVERSED-NEXT:   callq {{.*}} ## symbol stub for: _puts
# REVERSED-NEXT:   movl $1001, %eax
# REVERSED-NEXT:   jmp 0x[[#EXIT]]
# REVERSED:      _helper:
# REVERSED-NEXT:   movl $1003, %eax
# REVERSED-NEXT:   retq


# RUN: llvm-bolt %t.exe -o %t.logged --log-file=%t.log 2>&1 \
# RUN:   | FileCheck %s --check-prefix=QUIET --allow-empty
# RUN: FileCheck %s --check-prefix=BOLT < %t.log
# RUN: rm -rf %t.dir
# RUN: not llvm-bolt %t.exe -o %t.dir/out --log-file=%t.exit.log 2>&1 \
# RUN:   | FileCheck %s --check-prefix=CREATE
# RUN: FileCheck %s --check-prefix=BOLT < %t.exit.log

# QUIET-NOT: BOLT-INFO
# QUIET-NOT: BOLT-WARNING
# CREATE: BOLT-ERROR: 'cannot create output object file'

## The counters of instrumented code have no place in the output.
# RUN: not llvm-bolt %t.exe -o %t.null -instrument 2>&1 \
# RUN:   | FileCheck %s --check-prefix=INSTRUMENT
# INSTRUMENT: instrumentation of x86-64 Mach-O files is not supported

  .section __TEXT,__text,regular,pure_instructions
  .globl _main
  .p2align 4, 0x90
_main:
  pushq %rbp
  movq %rsp, %rbp
  cmpl $1, %edi
  {disp32} jle Lno_arguments
  leaq L_message(%rip), %rdi
  callq _puts
  movl $1001, %eax
  {disp32} jmp Lexit
Lno_arguments:
  movl $1002, %eax
  addl $2, %eax
Lexit:
  popq %rbp
  retq

## The code of the next function does not change.
  .globl _helper
  .p2align 4, 0x90
_helper:
  movl $1003, %eax
  retq

  .section __TEXT,__cstring,cstring_literals
L_message:
  .asciz "arguments"

.subsections_via_symbols
