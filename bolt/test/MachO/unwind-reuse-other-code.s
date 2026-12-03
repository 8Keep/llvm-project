## Check more of the ways into the code of a function that keep its entry
## in the unwind table of an arm64 Mach-O file that reuses entries: a
## branch in a section that has data as well, the address that the entries
## of a jump table of another function are relative to, an address in
## another page than that of the `adrp` that it is computed from, and a
## landing pad of the exception table of a function with DWARF unwind
## information, and code after a call that does not return. With an
## exception table for a personality routine that
## BOLT does not know, no entry is reused. Nor is one with an exception
## table that BOLT does not read as the runtime does.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld_nopad -headerpad 0xc0 -lc++abi %t.o -o %t.raw
# RUN: %python %S/Inputs/tighten-unwind.py %t.raw %t.exe 112 0
# RUN: llvm-nm -n %t.exe > %t.in.txt
# RUN: llvm-objdump --macho --unwind-info %t.exe >> %t.in.txt
# RUN: FileCheck %s --check-prefix=INPUT < %t.in.txt
# RUN: llvm-objdump --macho --section-headers %t.exe \
# RUN:   | FileCheck %s --check-prefix=SECTION
# RUN: llvm-bolt %t.exe -o %t.bolt | FileCheck %s
# RUN: llvm-nm -n %t.bolt > %t.out.txt
# RUN: llvm-objdump --macho --unwind-info %t.bolt >> %t.out.txt
# RUN: FileCheck %s --check-prefix=OUTPUT < %t.out.txt
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.raw && %t.bolt %}

# RUN: %clang %macho_cflags -Wa,-defsym,SIGNED=1 -c %s -o %t.signed.o
# RUN: %macho_lld_nopad -headerpad 0xc0 -lc++abi %t.signed.o -o %t.signed.raw
# RUN: %python %S/Inputs/tighten-unwind.py %t.signed.raw %t.signed.exe 112 0
# RUN: llvm-bolt %t.signed.exe -o %t.signed.bolt \
# RUN:   | FileCheck %s --check-prefix=SIGNED
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.signed.raw && %t.signed.bolt %}

# RUN: %clang %macho_cflags -Wa,-defsym,CUSTOM=1 -c %s -o %t.custom.o
# RUN: %macho_lld_nopad -headerpad 0xc0 -lc++abi %t.custom.o -o %t.custom.raw
# RUN: %python %S/Inputs/tighten-unwind.py %t.custom.raw %t.custom.exe 104 0
# RUN: llvm-bolt %t.custom.exe -o %t.custom.bolt \
# RUN:   | FileCheck %s --check-prefix=CUSTOM
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.custom.raw && %t.custom.bolt %}

# CHECK-NOT: the unwind table has room for
# CHECK:     BOLT-INFO: the plan of the unwind table reuses the table entries of 10 moved functions: BOLT expects their original code not to run
# CHECK:     BOLT-INFO: 16 out of 20 functions

# CUSTOM:     BOLT-INFO: the unwind table has room for the new code of 13 out of 16 functions that have unwind information.
# CUSTOM-NOT: reuses the table entries

# SIGNED:     BOLT-INFO: the unwind table has room for the new code of 13 out of 16 functions that have unwind information.
# SIGNED-NOT: reuses the table entries

## The address of the section is not a multiple of 4.
# SECTION: __mixed {{ *}}0000000a {{[0-9a-f]*[26ae]}} {{.*}}

# INPUT:      [[#%x,PLAIN:]] T _plain1
# INPUT:      [[#%x,MIXED:]] T _mixed_target
# INPUT:      [[#%x,TABLE:]] T _table_target
# INPUT:      [[#%x,FDEOWNER:]] T _fde_owner
# INPUT:      [[#%x,FDETARGET:]] T _fde_target
# INPUT:      [[#%x,ABORTER:]] T _aborter
# INPUT:      [[#%x,MAIN:]] T _main
# INPUT:      [[#%x,PAD:]] T _pad
# INPUT:      [[#%x,PAGE:]] T _page_target
# INPUT:      function offset=0x{{0*}}[[#PLAIN - 0x100000000]], encoding[{{.*}}]=0x02001000
# INPUT:      function offset=0x{{0*}}[[#MIXED - 0x100000000]], encoding[{{.*}}]=0x0200b000
# INPUT-NEXT: function offset=0x{{0*}}[[#TABLE - 0x100000000]], encoding[{{.*}}]=0x0200c000
# INPUT-NEXT: function offset=0x{{0*}}[[#FDEOWNER - 0x100000000]], encoding[{{.*}}]=0x03{{.*}}
# INPUT-NEXT: function offset=0x{{0*}}[[#FDETARGET - 0x100000000]], encoding[{{.*}}]=0x0200e000
# INPUT-NEXT: function offset=0x{{0*}}[[#ABORTER - 0x100000000]], encoding[{{.*}}]=0x0200f000
# INPUT-NEXT: function offset=0x{{0*}}[[#MAIN - 0x100000000]], encoding[{{.*}}]=0x04000000
# INPUT-NEXT: function offset=0x{{0*}}[[#PAD - 0x100000000]], encoding[{{.*}}]=0x00000000
# INPUT-NEXT: function offset=0x{{0*}}[[#PAGE - 0x100000000]], encoding[{{.*}}]=0x0200d000

## The ten functions that nothing else leads into no longer have entries.
## The four targets and _aborter keep theirs, and so do the functions that
## are skipped: _fde_owner, and the two that share an entry with _main.
# OUTPUT:      [[#%x,PLAIN:]] T _plain1
# OUTPUT:      [[#%x,MIXED:]] T _mixed_target
# OUTPUT:      [[#%x,TABLE:]] T _table_target
# OUTPUT:      [[#%x,FDEOWNER:]] T _fde_owner
# OUTPUT:      [[#%x,FDETARGET:]] T _fde_target
# OUTPUT:      [[#%x,ABORTER:]] T _aborter
# OUTPUT:      [[#%x,MAIN:]] T _main
# OUTPUT:      [[#%x,PAD:]] T _pad
# OUTPUT:      [[#%x,PAGE:]] T _page_target
# OUTPUT:      Second level index[0]
# OUTPUT:      [0]: function offset=0x{{0*}}[[#PLAIN - 0x100000000]], encoding[{{.*}}]=0x00000000
# OUTPUT-NEXT: function offset=0x{{0*}}[[#MIXED - 0x100000000]], encoding[{{.*}}]=0x0200b000
# OUTPUT-NEXT: function offset=0x{{0*}}[[#TABLE - 0x100000000]], encoding[{{.*}}]=0x0200c000
# OUTPUT-NEXT: function offset=0x{{0*}}[[#FDEOWNER - 0x100000000]], encoding[{{.*}}]=0x03{{.*}}
# OUTPUT-NEXT: function offset=0x{{0*}}[[#FDETARGET - 0x100000000]], encoding[{{.*}}]=0x0200e000
# OUTPUT-NEXT: function offset=0x{{0*}}[[#ABORTER - 0x100000000]], encoding[{{.*}}]=0x0200f000
# OUTPUT-NEXT: function offset=0x{{0*}}[[#MAIN - 0x100000000]], encoding[{{.*}}]=0x04000000
# OUTPUT-NEXT: function offset=0x{{0*}}[[#PAD - 0x100000000]], encoding[{{.*}}]=0x00000000
# OUTPUT-NEXT: function offset=0x{{0*}}[[#PAGE - 0x100000000]], encoding[{{.*}}]=0x0200d000
# OUTPUT-NEXT: function offset=0x{{.*}}, encoding[{{.*}}]=0x00000000

  .text

## A function without calls that moves the stack pointer by \frame bytes:
## every size is another compact encoding. \inside is its second
## instruction.
  .macro leaf name, frame, inside
  .globl \name
  .p2align 2
\name:
  .cfi_startproc
  sub sp, sp, #\frame
  .cfi_def_cfa_offset \frame
\inside:
  add w0, w0, #1
  add sp, sp, #\frame
  ret
  .cfi_endproc
  .endm

  .macro frame_begin
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  .endm

  .macro frame_end
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc
  .endm

  leaf _plain1, 16, Lplain1
  leaf _plain2, 32, Lplain2
  leaf _plain3, 48, Lplain3
  leaf _plain4, 64, Lplain4
  leaf _plain5, 80, Lplain5
  leaf _plain6, 96, Lplain6
  leaf _plain7, 112, Lplain7
  leaf _plain8, 128, Lplain8
  leaf _plain9, 144, Lplain9
  leaf _plain10, 160, Lplain10
  leaf _mixed_target, 176, Lmixed_inside
  leaf _table_target, 192, Ltable_inside

## DWARF unwind information that has no compact form, with an exception
## table that has a landing pad in _fde_target: it is skipped.
  .globl _fde_owner
  .p2align 2
_fde_owner:
  .cfi_startproc
  .cfi_personality 155, ___gxx_personality_v0
  .cfi_lsda 16, Lfde_table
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

  leaf _fde_target, 224, Lfde_inside

## Code after a call that does not return: nothing in the function leads
## to it.
  .globl _aborter
  .p2align 2
_aborter:
  .cfi_startproc
  sub sp, sp, #240
  .cfi_def_cfa_offset 240
  cbnz w0, Laborter_returns
  bl _abort
  add w0, w0, #2
  add sp, sp, #240
  ret
Laborter_returns:
  add w0, w0, #1
  add sp, sp, #240
  ret
  .cfi_endproc

## Returns 0 if every function added what it adds.
  .globl _main
  .p2align 2
_main:
  frame_begin
  mov w0, #0
  bl _plain1
  bl _plain2
  bl _plain3
  bl _plain4
  bl _plain5
  bl _plain6
  bl _plain7
  bl _plain8
  bl _plain9
  bl _plain10
  bl _mixed_target
  bl _table_target
  bl _fde_owner
  bl _fde_target
  bl _aborter
  bl _page_target
.ifdef CUSTOM
  bl _custom_owner
.endif
.ifdef SIGNED
  bl _signed_owner
.endif
  sub w0, w0, #16
  frame_end

## Branches to an entry of a table whose entries are relative to an address in
## _table_target: it is skipped. Nothing calls it.
  .globl _dispatcher
  .p2align 2
_dispatcher:
  frame_begin
  adr x10, Ltable_inside
  ldrb w11, [x1, x0]
  add x10, x10, x11, lsl #2
  br x10
  frame_end

## Computes an address in the page of _page_target from the page before
## it, and branches there: it is skipped. Nothing calls it.
  .globl _page_computer
  .p2align 2
_page_computer:
  frame_begin
  adrp x8, Lpad_inside@PAGE
  add x8, x8, #1, lsl #12
  add x8, x8, Lpage_inside@PAGEOFF
  br x8
  frame_end

.ifdef CUSTOM
## The personality routine of _custom_owner, with an exception table in a
## format of its own that reads as one of the C++ runtime without call
## sites.
  .p2align 2
_custom_pers:
  mov w0, #8
  ret

  .globl _custom_owner
  .p2align 2
_custom_owner:
  .cfi_startproc
  .cfi_personality 155, _custom_pers
  .cfi_lsda 16, Lcustom_table
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  bl _plain1
  sub w0, w0, #1
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc
.endif

.ifdef SIGNED
## An exception table of the C++ runtime whose call sites are signed
## numbers. The runtime reads them; BOLT reads the landing pads of tables
## with unsigned ones only, so the landing pads of this one can be anywhere.
  .globl _signed_owner
  .p2align 2
_signed_owner:
  .cfi_startproc
  .cfi_personality 155, ___gxx_personality_v0
  .cfi_lsda 16, GCC_except_table1
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
Lsigned_call:
  bl _plain1
  sub w0, w0, #1
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc
.endif

## A page without code between the functions above and _page_target.
  .globl _pad
_pad:
  .space 4096
Lpad_inside:
  .space 4096

  leaf _page_target, 208, Lpage_inside

## A section with instructions and data that starts two bytes before
## an address that an instruction can have.
  .section __TEXT,__prefix,regular
  .byte 0x61, 0x62
  .section __TEXT,__mixed,regular
  .byte 0, 0
  .globl _mixed_brancher
_mixed_brancher:
  b Lmixed_inside
  .long 0

## One call site: the first instruction of _fde_owner, with a landing pad
## 24 bytes after the start of the function, which is the second
## instruction of _fde_target, and no action.
  .section __TEXT,__gcc_except_tab
  .p2align 2
Lfde_table:
  .byte 0xff
  .byte 0xff
  .byte 1
  .uleb128 Lfde_sites_end - Lfde_sites
Lfde_sites:
  .uleb128 0
  .uleb128 4
  .uleb128 24
  .uleb128 0
Lfde_sites_end:

.ifdef CUSTOM
  .p2align 2
Lcustom_table:
  .byte 0xff, 0xff, 0x01, 0x00
  .long Lplain2 - Lcustom_table
.endif

.ifdef SIGNED
## One call site in the encoding DW_EH_PE_sdata4: the call in
## _signed_owner, without a landing pad and without an action. The table
## has a symbol, like the tables of a compiler: the linker finds the table
## of a function by the symbol.
  .p2align 2
GCC_except_table1:
  .byte 0xff, 0xff, 0x0b
  .uleb128 Lsigned_sites_end - Lsigned_sites
Lsigned_sites:
  .long Lsigned_call - _signed_owner
  .long 4
  .long 0
  .byte 0
Lsigned_sites_end:
.endif

  .subsections_via_symbols
