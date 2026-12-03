## Far-stub bounds must include alignment, literal copies and the room that
## branches and calls can take after relaxation. Otherwise an ordinary
## linked input can skip the x16 check for a tail branch that needs it.
# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld_nopad %t.o -headerpad 0x6000 -o %t.exe
# RUN: %macho_bolt %t.exe -o %t.out --align-functions=32768 --funcs=_tail \
# RUN:   -v=2 > %t.tail.log 2>&1
# RUN: FileCheck %s --check-prefix=TAIL < %t.tail.log
# RUN: llvm-objdump -d --no-show-raw-insn -j __text %t.out | FileCheck %s --check-prefix=KEPT
# TAIL: _tail is skipped: branch to code that can read x16
# TAIL: 0 out of 3 functions (0.0% of the code) were optimized
# TAIL: 0 functions were emitted, 0 of them are redirected from their original code{{$}}
# KEPT:      <_tail>:
# KEPT-NEXT:   mov x16, #0x29
# KEPT-NEXT:   b 0x{{[0-9a-f]+}} <_stay>

## With only _main selected, its original entry cannot reach the new code
## directly. It gets a branch island. The other two cases still check the
## in-function register-safety decision independently of that entry route.
# RUN: %macho_bolt %t.exe -o %t.main --align-functions=32768 --funcs=_main \
# RUN:   > %t.main.log
# RUN: FileCheck %s --check-prefix=ENTRY < %t.main.log
# RUN: llvm-objdump -d --no-show-raw-insn -j __text %t.main \
# RUN:   | FileCheck %s --check-prefix=ENTRY-CODE
# ENTRY: entry redirects: 0 direct, 1 via branch islands, 0 not redirected{{$}}
# ENTRY-CODE: <_main>:
# ENTRY-CODE-NEXT: b 0x{{[0-9a-f]+}}

## The second input has room for the new segment command and 8,192 calls
## that can grow. A branch to _stay may need a stub, so _tail is skipped;
## _calls and _main still move and their entries reach them directly.
# RUN: %clang %macho_cflags -Wa,-defsym,CALLS=1 -c %s -o %t.calls.o
# RUN: %macho_lld_nopad %t.calls.o -headerpad 0x1000 -o %t.calls
# RUN: %macho_bolt %t.calls -o %t.calls.out --skip-funcs=_stay -v=2 > %t.calls.log 2>&1
# RUN: FileCheck %s --check-prefix=CALLS < %t.calls.log
# RUN: llvm-objdump -d --no-show-raw-insn -j __text %t.calls.out \
# RUN:   | FileCheck %s --check-prefixes=KEPT,MOVED
# CALLS: _tail is skipped: branch to code that can read x16
# CALLS: 2 out of 4 functions ({{.*}} of the code) were optimized
# CALLS: 2 functions were emitted, 2 of them are redirected from their original code{{$}}
# MOVED:      <_calls>:
# MOVED-NEXT:   b 0x{{[0-9a-f]+}} <_calls>
# MOVED:      <_main>:
# MOVED-NEXT:   b 0x{{[0-9a-f]+}} <_main>

## In the third input ten functions precede _tail. With these options every
## copy is aligned to 32,768 bytes: the copy of _tail would be 0x50000 bytes
## after the first copy, where its branch does not reach _stay, while the
## copies of the ten functions are in the reach of their original entries.
## The bound has to include the padding before each function. Without it the
## x16 check is skipped for a branch that needs a long-jump stub.
# RUN: %clang %macho_cflags -Wa,-defsym,ALIGNED=1 -c %s -o %t.aligned.o
# RUN: %macho_lld_nopad %t.aligned.o -headerpad 0x3000 -o %t.aligned
# RUN: %macho_bolt %t.aligned -o %t.aligned.out --skip-funcs=_stay,_main \
# RUN:   --use-compact-aligner=0 --align-functions=32768 \
# RUN:   --align-functions-max-bytes=32768 -v=2 > %t.aligned.log 2>&1
# RUN: FileCheck %s --check-prefix=ALIGNED < %t.aligned.log
# RUN: llvm-nm -n %t.aligned.out | FileCheck %s --check-prefix=COPIES
# ALIGNED: _tail {{.*}}: branch to code that can read x16
# ALIGNED: 10 functions were emitted, 10 of them are redirected from their original code{{$}}
# COPIES: [[#%x,FIRST:]] s _filler0
# COPIES: [[#FIRST+0x48000]] s _filler9

## The padding before the new code counts when llvm-bolt decides
## whether a branch of the new code can need a stub.
## The new segment of this program starts 16 KiB after the reach of a
## branch from the first instruction of the program, and the section of
## functions that are aligned to 32 KiB starts 16 KiB after that. A branch
## from _tail to _stay, which is skipped and reads the register x16,
## then needs a stub that changes x16: _tail has to be skipped.
# RUN: %macho_bolt %t.exe -o %t.room --align-functions=32768 \
# RUN:   --skip-funcs=_stay -v=2 > %t.room.log 2>&1
# RUN: FileCheck %s --check-prefix=ROOM < %t.room.log
## The room for all functions is room for the function that is skipped
## as well: another link can be one in which no branch needs a stub. Its
## new code is counted with a landing, two entries of the unwind table for
## each of two fragments, and an exception table for each.
# ROOM: BOLT-INFO: bounds of the room for all functions: 2 entries, 1 of them of functions that are skipped because a branch could need a stub; new code of 640 bytes that ends at 0x10804c290; relinking may move the code up to 81944 bytes farther than the requested padding; an unwind table of 792 bytes with 24 entries and 2 exception tables; branch islands of 288 bytes{{$}}
# ROOM: BOLT-INFO: 1 functions ({{.*}}% of the code) are skipped: branch to code that can read x16, which a long-jump stub changes
# ROOM: BOLT-INFO: entry redirects: 0 direct, 1 via branch islands, 0 not redirected

## An instrumenting run is not rejected for the function that is
## skipped for the register, which the pass gave counters: the line above
## counts it.
# RUN: %if bolt-runtime-darwin-arm64 %{ %macho_bolt %t.exe -o %t.instr --align-functions=32768 --skip-funcs=_stay -instrument --instrumentation-file=%t.fdata 2>&1 | FileCheck %s --check-prefix=INSTRUMENT --implicit-check-not=incomplete --implicit-check-not=BOLT-ERROR %}
# INSTRUMENT: BOLT-INSTRUMENTER: Number of function descriptors: 2
# INSTRUMENT: BOLT-INFO: 1 functions ({{.*}}% of the code) are skipped: branch to code that can read x16, which a long-jump stub changes
# INSTRUMENT: BOLT-INFO: entry redirects: 0 direct, 1 via branch islands, 0 not redirected

## A call that does not reach its target takes three instructions, which
## moves the code after it. With 8,192 calls to _stay in its new code,
## this program is in the reach of a branch from the end of its new code
## only if none of them does: _tail has to be skipped. The size of the
## data is in the middle of the 64 KiB for which that is so.
# RUN: %macho_lld_nopad %t.calls.o -headerpad 0x6000 -o %t.calls.pad
# RUN: %macho_bolt %t.calls.pad -o %t.calls.pad.out --skip-funcs=_stay \
# RUN:   | FileCheck %s --check-prefix=PADDED
# PADDED: BOLT-INFO: 2 out of 4 functions
# PADDED: BOLT-INFO: 1 functions ({{.*}}% of the code) are skipped: branch to code that can read x16, which a long-jump stub changes
# PADDED: BOLT-INFO: entry redirects: 2 direct, 0 via branch islands, 0 not redirected

## The addresses that make the case: the code of the input, and the new
## code of _main more than 128 MiB after it.
# RUN: llvm-nm -n %t.room | FileCheck %s --check-prefix=LAYOUT
# LAYOUT: 00000001000063{{[0-9a-f]+}} T _stay
# LAYOUT: 0000000108008000 {{[a-zA-Z]}} _main

  .text
  .globl _stay
  .p2align 2
_stay:
  .cfi_startproc
  add x0, x0, x16
  ret
  .cfi_endproc

.ifdef ALIGNED
.macro FILLER n
  .globl _filler\n
  .p2align 2
_filler\n:
  .cfi_startproc
  ret
  .cfi_endproc
.endm
.irp n,0,1,2,3,4,5,6,7,8,9
  FILLER \n
.endr
.endif

  .globl _tail
_tail:
  .cfi_startproc
  mov x16, #41
  b _stay
  .cfi_endproc

.ifdef CALLS
  .globl _calls
_calls:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  .rept 8192
  bl _stay
  .endr
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc
.endif

  .globl _main
_main:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  bl _stay
  bl _tail
.ifdef CALLS
  bl _calls
.endif
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

.ifdef CALLS
  .zerofill __DATA,__bss,_gap,0x7fa0000,4
.else
.ifdef ALIGNED
## Data that puts the new code at 0x107fb8000.
  .zerofill __DATA,__bss,_gap,0x7fb0000,4
.else
## Data that puts the new segment at 0x108004000.
  .zerofill __DATA,__bss,_gap,0x7ffc000,4
.endif
.endif

.subsections_via_symbols
