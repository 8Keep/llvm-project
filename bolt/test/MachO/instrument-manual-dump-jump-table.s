## Check that the function that --instrumentation-dump-function replaces in an
## arm64 Mach-O executable gets no control flow graph for the jump table of
## another function. BOLT builds such a graph for a function that the user
## excluded and that is skipped for no other reason. The profile dump function
## is skipped because BOLT redirects its entry: the table of _uses_prior, which
## ends where the table of that function starts, is not used. In a run that only
## instruments, the jump tables of both functions are analyzed.

# REQUIRES: bolt-runtime-darwin-arm64
# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld_nopad -headerpad 0x8000 %t.o -o %t.exe
# RUN: %macho_bolt %t.exe -o %t.inst -v=1 --instrument \
# RUN:   --instrumentation-file=%t.fdata | FileCheck %s --check-prefix=INST \
# RUN:   --implicit-check-not="in _uses_prior:"
# RUN: %macho_bolt %t.exe -o %t.hook -v=1 --instrument \
# RUN:   --instrumentation-file=%t.fdata \
# RUN:   --instrumentation-dump-function=_dump | FileCheck %s \
# RUN:   --check-prefix=HOOK --implicit-check-not="were examined"

# INST: BOLT-INFO: 2 jump tables in 2 functions were analyzed
# INST: BOLT-INFO: 3 out of 3 functions ({{.*}}% of the code) were optimized
# HOOK: BOLT-INFO: cannot use the jump table of the branch at 0x{{[0-9a-f]+}} in _uses_prior: the size of the table is not known
# HOOK: BOLT-INFO: Mach-O manual dump function _dump at

  .section __TEXT,__const
## The table of _uses_prior, the table of _dump.
Lprior:
  .byte (Lf0 - Lf0) / 4, (Lf1 - Lf0) / 4
Lnext:
  .byte (Lg0 - Lg0) / 4, (Lg1 - Lg0) / 4, 255

  .section __DATA,__data
  .p2align 2
_flag:
  .long 0

  .section __TEXT,__text,regular,pure_instructions

## int uses_prior(unsigned long i): 31 or 47. Its table has no limit of the
## index and ends where the table of _dump starts.
  .globl _uses_prior
  .p2align 2
_uses_prior:
  .cfi_startproc
  adrp x8, Lprior@PAGE
  add x8, x8, Lprior@PAGEOFF
  adr x9, Lf0
  ldrb w10, [x8, x0]
  add x9, x9, x10, lsl #2
  br x9
Lf0:
  mov w0, #31
  ret
Lf1:
  mov w0, #47
  ret
  .cfi_endproc

## int dump(void): 0, through a jump table.
  .globl _dump
  .p2align 2
_dump:
  .cfi_startproc
  adrp x3, _flag@PAGE
  ldr w0, [x3, _flag@PAGEOFF]
  adrp x8, Lnext@PAGE
  add x8, x8, Lnext@PAGEOFF
  and x0, x0, #1
  adr x9, Lg0
  ldrb w10, [x8, x0]
  add x9, x9, x10, lsl #2
  br x9
Lg0:
  mov w0, #0
  ret
Lg1:
  mov w0, #0
  ret
  .cfi_endproc

## Return 0 if the functions return what they return in the input.
  .globl _main
  .p2align 2
_main:
  .cfi_startproc
  stp x20, x19, [sp, #-32]!
  stp x29, x30, [sp, #16]
  add x29, sp, #16
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  .cfi_offset w19, -24
  .cfi_offset w20, -32
  mov w19, #0
  mov x0, #0
  bl _uses_prior
  cmp w0, #31
  cset w8, ne
  orr w19, w19, w8
  mov x0, #1
  bl _uses_prior
  cmp w0, #47
  cset w8, ne
  orr w19, w19, w8
  bl _dump
  cmp w0, #0
  cset w8, ne
  orr w19, w19, w8
  mov w0, w19
  ldp x29, x30, [sp, #16]
  ldp x20, x19, [sp], #32
  ret
  .cfi_endproc
