## Check that BOLT makes room in the unwind table of an arm64 Mach-O file that
## has none for new code: the table of the output leaves out the entries of
## the input for code that no longer runs, which is the code of the
## input of a function that is emitted and has no other way in than its
## start. The entry before a left-out entry covers that code from then
## on; an entry without unwind information takes its place where the table
## starts and after an entry that names DWARF unwind information.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld_nopad -headerpad 0xc0 -lc++abi %t.o -o %t.starts
## The function start of _alt_inside: a name inside _alt.
# RUN: %python %S/Inputs/drop-function-start.py %t.starts %t.raw 7
# RUN: %python %S/Inputs/tighten-unwind.py %t.raw %t.exe 128 0
# RUN: llvm-nm -n %t.exe > %t.in.txt
# RUN: llvm-objdump --macho --unwind-info %t.exe >> %t.in.txt
# RUN: FileCheck %s --check-prefix=INPUT < %t.in.txt

## The table with all the entries of the input has room for the new code of
## 15 functions.
# RUN: llvm-bolt %t.exe -o %t.keep --macho-reuse-unwind-entries=0 \
# RUN:   | FileCheck %s --check-prefix=KEEP
# KEEP:     BOLT-INFO: the unwind table has room for the new code of 15 out of 21 functions that have unwind information.
# KEEP-NOT: reuses the table entries

# RUN: llvm-bolt %t.exe -o %t.bolt | FileCheck %s
# CHECK-NOT:  the unwind table has room for
# CHECK:      BOLT-INFO: the plan of the unwind table reuses the table entries of 15 moved functions: BOLT expects their original code not to run
# CHECK:      BOLT-INFO: 22 out of 27 functions
# CHECK:      BOLT-INFO: entry redirects: 22 direct, 0 via branch islands, 0 not redirected

# RUN: llvm-nm -n %t.bolt > %t.out.txt
# RUN: llvm-objdump --macho --unwind-info %t.bolt >> %t.out.txt
# RUN: FileCheck %s --check-prefix=OUTPUT < %t.out.txt
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.starts && %t.bolt %}

## With less room not all functions fit. The ones that are skipped are
## ones that need room and make none: three functions that keep their entry,
## and _after_dwarf, whose entry would only change its encoding.
# RUN: %python %S/Inputs/tighten-unwind.py %t.raw %t.less 112 0
# RUN: llvm-bolt %t.less -o %t.less.bolt -v=2 | FileCheck %s --check-prefix=LESS
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.less.bolt %}
# LESS:     BOLT-INFO: the unwind table has room for the new code of 17 out of 21 functions that have unwind information.
# LESS:     BOLT-INFO: the plan of the unwind table reuses the table entries of 14 moved functions
# LESS-DAG: BOLT-INFO: _cmp_target is skipped: no room in the unwind table
# LESS-DAG: BOLT-INFO: _lp_target is skipped: no room in the unwind table
# LESS-DAG: BOLT-INFO: _hider is skipped: no room in the unwind table
# LESS-DAG: BOLT-INFO: _after_dwarf is skipped: no room in the unwind table

## With aligned blocks the address of the new code of a function has no bound
## before the code is emitted: no entry is reused.
# RUN: llvm-bolt %t.exe -o %t.aligned --align-blocks \
# RUN:   | FileCheck %s --check-prefix=ALIGNED
# ALIGNED:      BOLT-INFO: the unwind table has room for the new code of 15 out of 21 functions that have unwind information.
# ALIGNED-NEXT: BOLT-INFO: the unwind table keeps the entries of moved functions: it reuses none with --align-blocks, --preserve-blocks-alignment or --hot-functions-at-end
# ALIGNED-NOT:  reuses the table entries

## An image without function starts does not show where its functions
## are: no entry is reused.
# RUN: %macho_lld_nopad -headerpad 0xc0 -lc++abi -no_function_starts %t.o \
# RUN:   -o %t.nostarts.raw
# RUN: %python %S/Inputs/tighten-unwind.py %t.nostarts.raw %t.nostarts 128 0
# RUN: llvm-bolt %t.nostarts -o %t.nostarts.bolt \
# RUN:   | FileCheck %s --check-prefix=NOSTARTS
# NOSTARTS:     BOLT-INFO: the unwind table has room for the new code of
# NOSTARTS-NOT: reuses the table entries

## Neither does an image whose table of function starts has no start.
# RUN: %python %S/Inputs/empty-function-starts.py %t.nostarts %t.empty
# RUN: llvm-bolt %t.empty -o %t.empty.bolt \
# RUN:   | FileCheck %s --check-prefix=NOSTARTS

## The table of the input: an entry for every function, one for the two
## twins, one for the pair, and one without an encoding for _alt.
# INPUT:      [[#%x,FIRST:]] T _first
# INPUT:      [[#%x,MOVED:]] T _moved
# INPUT:      [[#%x,TWIN:]] T _twin1
# INPUT:      [[#%x,PAIR:]] T _pair_moved
# INPUT:      [[#%x,ALT:]] T _alt
# INPUT:      [[#%x,TARGET:]] T _target
# INPUT:      [[#%x,BRANCHER:]] T _brancher
# INPUT:      [[#%x,SELF:]] T _selfaddr
# INPUT:      [[#%x,CMPTARGET:]] T _cmp_target
# INPUT:      [[#%x,CMPBRANCHER:]] T _cmp_brancher
# INPUT:      [[#%x,LPOWNER:]] T _lp_owner
# INPUT:      [[#%x,LPTARGET:]] T _lp_target
# INPUT:      [[#%x,HIDER:]] T _hider
# INPUT:      [[#%x,PLAIN:]] T _plain1
# INPUT:      [[#%x,PERSONALITY:]] t _personality
# INPUT:      [[#%x,DWARF:]] T _dwarf
# INPUT:      [[#%x,AFTER:]] T _after_dwarf
# INPUT:      [[#%x,MAIN:]] T _main
# INPUT:      function offset=0x{{0*}}[[#FIRST - 0x100000000]], encoding[{{.*}}]=0x02001000
# INPUT-NEXT: function offset=0x{{0*}}[[#MOVED - 0x100000000]], encoding[{{.*}}]=0x02002000
# INPUT-NEXT: function offset=0x{{0*}}[[#TWIN - 0x100000000]], encoding[{{.*}}]=0x02003000
# INPUT-NEXT: function offset=0x{{0*}}[[#PAIR - 0x100000000]], encoding[{{.*}}]=0x02004000
# INPUT-NEXT: function offset=0x{{0*}}[[#ALT - 0x100000000]], encoding[{{.*}}]=0x00000000
# INPUT-NEXT: function offset=0x{{0*}}[[#TARGET - 0x100000000]], encoding[{{.*}}]=0x02000000
# INPUT-NEXT: function offset=0x{{0*}}[[#BRANCHER - 0x100000000]], encoding[{{.*}}]=0x04000000
# INPUT-NEXT: function offset=0x{{0*}}[[#SELF - 0x100000000]], encoding[{{.*}}]=0x02006000
# INPUT-NEXT: function offset=0x{{0*}}[[#CMPTARGET - 0x100000000]], encoding[{{.*}}]=0x02008000
# INPUT-NEXT: function offset=0x{{0*}}[[#CMPBRANCHER - 0x100000000]], encoding[{{.*}}]=0x02000000
# INPUT-NEXT: function offset=0x{{0*}}[[#LPOWNER - 0x100000000]], encoding[{{.*}}]=0x52009000
# INPUT-NEXT: function offset=0x{{0*}}[[#LPTARGET - 0x100000000]], encoding[{{.*}}]=0x0200a000
# INPUT-NEXT: function offset=0x{{0*}}[[#HIDER - 0x100000000]], encoding[{{.*}}]=0x0200b000
# INPUT-NEXT: function offset=0x{{0*}}[[#PLAIN - 0x100000000]], encoding[{{.*}}]=0x0200c000
# INPUT:      function offset=0x{{0*}}[[#PERSONALITY - 0x100000000]], encoding[{{.*}}]=0x00000000
# INPUT-NEXT: function offset=0x{{0*}}[[#DWARF - 0x100000000]], encoding[{{.*}}]=0x03{{.*}}
# INPUT-NEXT: function offset=0x{{0*}}[[#AFTER - 0x100000000]], encoding[{{.*}}]=0x02007000
# INPUT-NEXT: function offset=0x{{0*}}[[#MAIN - 0x100000000]], encoding[{{.*}}]=0x04000000

## The table of the output. Its first entry describes dead code: the table
## starts where it started, without unwind information, and that entry extends
## over _moved and the twins. The pair keeps its entry for _pair_kept, which is
## skipped. The functions whose code in the input can still be entered keep
## theirs: a symbol is inside _alt, _brancher calls an address inside _target,
## _selfaddr forms an address in its own code, _cmp_brancher branches into
## _cmp_target, the exception table of _lp_owner has a landing pad in
## _lp_target, and nothing leads to the last instructions of _hider. The entry
## of _brancher is gone, and so are those of the eight functions after
## _hider. _dwarf is skipped; the entry of _after_dwarf is after an entry for
## an FDE: it has no unwind information now and extends over _main. An entry
## without unwind information ends the code that the table of the input
## describes, as it always does.
# OUTPUT:      [[#%x,FIRST:]] T _first
# OUTPUT:      [[#%x,PAIR:]] T _pair_moved
# OUTPUT:      [[#%x,ALT:]] T _alt
# OUTPUT:      [[#%x,TARGET:]] T _target
# OUTPUT:      [[#%x,SELF:]] T _selfaddr
# OUTPUT:      [[#%x,CMPTARGET:]] T _cmp_target
# OUTPUT:      [[#%x,CMPBRANCHER:]] T _cmp_brancher
# OUTPUT:      [[#%x,LPOWNER:]] T _lp_owner
# OUTPUT:      [[#%x,LPTARGET:]] T _lp_target
# OUTPUT:      [[#%x,HIDER:]] T _hider
# OUTPUT:      [[#%x,PERSONALITY:]] t _personality
# OUTPUT:      [[#%x,DWARF:]] T _dwarf
# OUTPUT:      [[#%x,AFTER:]] T _after_dwarf
# OUTPUT:      [[#%x,NEW:]] s _first
# OUTPUT:      LSDA descriptors:
# OUTPUT-NEXT: [0]: function offset=0x{{0*}}[[#LPOWNER - 0x100000000]]
# OUTPUT:      Second level index[0]
# OUTPUT:      [0]: function offset=0x{{0*}}[[#FIRST - 0x100000000]], encoding[{{.*}}]=0x00000000
# OUTPUT-NEXT: function offset=0x{{0*}}[[#PAIR - 0x100000000]], encoding[{{.*}}]=0x02004000
# OUTPUT-NEXT: function offset=0x{{0*}}[[#ALT - 0x100000000]], encoding[{{.*}}]=0x00000000
# OUTPUT-NEXT: function offset=0x{{0*}}[[#TARGET - 0x100000000]], encoding[{{.*}}]=0x02000000
# OUTPUT-NEXT: function offset=0x{{0*}}[[#SELF - 0x100000000]], encoding[{{.*}}]=0x02006000
# OUTPUT-NEXT: function offset=0x{{0*}}[[#CMPTARGET - 0x100000000]], encoding[{{.*}}]=0x02008000
# OUTPUT-NEXT: function offset=0x{{0*}}[[#CMPBRANCHER - 0x100000000]], encoding[{{.*}}]=0x02000000
# OUTPUT-NEXT: function offset=0x{{0*}}[[#LPOWNER - 0x100000000]], encoding[{{.*}}]=0x52009000
# OUTPUT-NEXT: function offset=0x{{0*}}[[#LPTARGET - 0x100000000]], encoding[{{.*}}]=0x0200a000
# OUTPUT-NEXT: function offset=0x{{0*}}[[#HIDER - 0x100000000]], encoding[{{.*}}]=0x0200b000
# OUTPUT-NEXT: function offset=0x{{0*}}[[#PERSONALITY - 0x100000000]], encoding[{{.*}}]=0x00000000
# OUTPUT-NEXT: function offset=0x{{0*}}[[#DWARF - 0x100000000]], encoding[{{.*}}]=0x03{{.*}}
# OUTPUT-NEXT: function offset=0x{{0*}}[[#AFTER - 0x100000000]], encoding[{{.*}}]=0x00000000
# OUTPUT-NEXT: function offset=0x{{.*}}, encoding[{{.*}}]=0x00000000
## The new code has the entries of the functions, in the order of the code.
# OUTPUT-NEXT: function offset=0x{{0*}}[[#NEW - 0x100000000]], encoding[{{.*}}]=0x02001000
# OUTPUT-NEXT: function offset={{.*}}, encoding[{{.*}}]=0x02002000
# OUTPUT-NEXT: function offset={{.*}}, encoding[{{.*}}]=0x02003000
# OUTPUT-NEXT: function offset={{.*}}, encoding[{{.*}}]=0x02004000
# OUTPUT-NEXT: function offset={{.*}}, encoding[{{.*}}]=0x00000000
# OUTPUT-NEXT: function offset={{.*}}, encoding[{{.*}}]=0x02000000
# OUTPUT-NEXT: function offset={{.*}}, encoding[{{.*}}]=0x04000000
# OUTPUT-NEXT: function offset={{.*}}, encoding[{{.*}}]=0x02006000
# OUTPUT-NEXT: function offset={{.*}}, encoding[{{.*}}]=0x02008000
# OUTPUT-NEXT: function offset={{.*}}, encoding[{{.*}}]=0x0200a000
# OUTPUT-NEXT: function offset={{.*}}, encoding[{{.*}}]=0x0200b000
# OUTPUT-NEXT: function offset={{.*}}, encoding[{{.*}}]=0x0200c000
# OUTPUT:      function offset={{.*}}, encoding[{{.*}}]=0x02013000
# OUTPUT-NEXT: function offset={{.*}}, encoding[{{.*}}]=0x02007000
# OUTPUT-NEXT: function offset={{.*}}, encoding[{{.*}}]=0x04000000

  .text

## A function without calls that moves the stack pointer by \frame bytes:
## every size is another compact encoding.
  .macro leaf name, frame
  .globl \name
  .p2align 2
\name:
  .cfi_startproc
  sub sp, sp, #\frame
  .cfi_def_cfa_offset \frame
  add w0, w0, #1
  add sp, sp, #\frame
  ret
  .cfi_endproc
  .endm

  leaf _first, 16
  leaf _moved, 32
  leaf _twin1, 48
  leaf _twin2, 48
  leaf _pair_moved, 64

## Is skipped: a debugger continues after this trap.
  .globl _pair_kept
  .p2align 2
_pair_kept:
  .cfi_startproc
  sub sp, sp, #64
  .cfi_def_cfa_offset 64
  cbnz w0, Lno_trap
  brk #0xf000
Lno_trap:
  add w0, w0, #1
  add sp, sp, #64
  ret
  .cfi_endproc

## A second name inside a function, which has no unwind information:
## another image can call it. The linker gives both names one entry without
## an encoding; the function start of the second name is removed.
  .globl _alt
  .p2align 2
_alt:
  add w0, w0, #1
  .globl _alt_inside
_alt_inside:
  ret

## _brancher calls the second instruction of _target.
  .globl _target
  .p2align 2
_target:
  .cfi_startproc
  add w0, w0, #1
Ltarget_inside:
  add w0, w0, #1
  ret
  .cfi_endproc

  .globl _brancher
  .p2align 2
_brancher:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  bl Ltarget_inside
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## Forms an address in its own code.
  .globl _selfaddr
  .p2align 2
_selfaddr:
  .cfi_startproc
  sub sp, sp, #96
  .cfi_def_cfa_offset 96
  adr x1, Lselfaddr_inside
Lselfaddr_inside:
  add w0, w0, #1
  add sp, sp, #96
  ret
  .cfi_endproc

## _cmp_brancher branches to the second instruction of _cmp_target, which
## is 12 bytes before the branch, with an instruction that BOLT does
## not rewrite: it is skipped. No processor of a Mac executes the
## instruction, and nothing calls the function.
  leaf _cmp_target, 128

  .globl _cmp_brancher
  .p2align 2
_cmp_brancher:
  .cfi_startproc
  .long 0x75003fa0 // cbgt w0, #0, _cmp_target + 4
  ret
  .cfi_endproc

## The exception table of _lp_owner has a landing pad in the code of the
## function after it. BOLT does not read such a table: _lp_owner is
## skipped.
  .globl _lp_owner
  .p2align 2
_lp_owner:
  .cfi_startproc
  .cfi_personality 155, ___gxx_personality_v0
  .cfi_lsda 16, Llp_table
  sub sp, sp, #144
  .cfi_def_cfa_offset 144
  add w0, w0, #1
  add sp, sp, #144
  ret
  .cfi_endproc

  leaf _lp_target, 160

## Code after the end of the function that nothing in the image leads to:
## something that BOLT does not see can.
  .globl _hider
  .p2align 2
_hider:
  .cfi_startproc
  sub sp, sp, #176
  .cfi_def_cfa_offset 176
  add w0, w0, #1
  add sp, sp, #176
  ret
  sub sp, sp, #176
  add w0, w0, #2
  add sp, sp, #176
  ret
  .cfi_endproc

## Functions that have nothing special, to make the code that no longer runs
## worth more than what the other functions need.
  leaf _plain1, 192
  leaf _plain2, 208
  leaf _plain3, 224
  leaf _plain4, 240
  leaf _plain5, 256
  leaf _plain6, 272
  leaf _plain7, 288
  leaf _plain8, 304

  .p2align 2
_personality:
  mov w0, #8
  ret

## DWARF unwind information that has no compact form: is skipped.
  .globl _dwarf
  .p2align 2
_dwarf:
  .cfi_startproc
  .cfi_personality 155, _personality
  .cfi_signal_frame
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  add w0, w0, #1
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

  leaf _after_dwarf, 112

## Returns 0 if every function added what it adds.
  .globl _main
  .p2align 2
_main:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  mov w0, #0
  bl _first
  bl _moved
  bl _twin1
  bl _twin2
  bl _pair_moved
  bl _pair_kept
  bl _alt
  bl _target
  bl _brancher
  bl _selfaddr
  bl _cmp_target
  bl _lp_owner
  bl _lp_target
  bl _hider
  bl _plain1
  bl _plain2
  bl _plain3
  bl _plain4
  bl _plain5
  bl _plain6
  bl _plain7
  bl _plain8
  bl _dwarf
  bl _after_dwarf
  sub w0, w0, #25
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## One call site: the first instruction of _lp_owner, with a landing pad 20
## bytes after the start of the function, which is the second instruction
## of _lp_target, and no action.
  .section __TEXT,__gcc_except_tab
  .p2align 2
Llp_table:
  .byte 0xff
  .byte 0xff
  .byte 1
  .uleb128 Llp_sites_end - Llp_sites
Llp_sites:
  .uleb128 0
  .uleb128 4
  .uleb128 20
  .uleb128 0
Llp_sites_end:

  .subsections_via_symbols
