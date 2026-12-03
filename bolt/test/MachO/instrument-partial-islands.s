## Check the room that llvm-bolt names when it rejects the instrumentation of a
## Mach-O file whose load commands have no room for the branch islands of all
## entries. The new code of this program starts in the reach of a branch from
## its code and ends out of it: the first functions are entered through a branch
## to their new code, the others through an island. The room has an island for
## every entry that may need one, so that one link with it is enough.

# REQUIRES: bolt-runtime-darwin-arm64
# RUN: %clang %macho_cflags -c %s -o %t.o
# DEFINE: %{bolt} = %macho_bolt -instrument --instrumentation-file=%t.fdata
# DEFINE: %{value} = %python %S/Inputs/headerpad-value.py

## Room for the load commands of the new segments and for a few islands.
## The error is on the error stream and counts the entries that the
## line about the redirects counts.
# RUN: %macho_lld_nopad %t.o -headerpad 0x200 -o %t.exe
# RUN: rm -f %t.out
# RUN: not %{bolt} %t.exe -o %t.out > %t.stdout 2> %t.stderr
# RUN: cat %t.stdout %t.stderr | FileCheck %s --check-prefixes=ENTRIES,REJECTED
# RUN: FileCheck %s --check-prefix=ERROR < %t.stderr
# RUN: not ls %t.out
# ENTRIES:      BOLT-INFO: entry redirects: {{[1-9][0-9]*}} direct, {{[1-9][0-9]*}} via branch islands, [[#MISSING:]] not redirected
# ENTRIES-NEXT: BOLT-INFO:   [[#MISSING]] entries: no room for a branch island
# REJECTED:      {{^}}BOLT-ERROR: Mach-O instrumentation: [[#MISSING]] out of 257 functions with counters cannot have their original entry redirected to the new code: calls through these entries would run the original code, which has no counters. The lines of the instrumentation pass above count the functions and the counters that it prepared. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions, or pass --macho-instrument-partial for a profile without the execution of that code{{$}}
# ERROR:        {{^}}BOLT-ERROR: Mach-O instrumentation:
# ERROR-NOT:    BOLT-

## With the option the file is instrumented, and the last line of the run
## says what the profile lacks and names the same room.
# RUN: %{bolt} %t.exe -o %t.part --macho-instrument-partial \
# RUN:   > %t.part.stdout 2> %t.part.stderr
# RUN: cat %t.part.stdout %t.part.stderr \
# RUN:   | FileCheck %s --check-prefixes=ENTRIES,PARTIAL
# RUN: FileCheck %s --check-prefix=WARNING < %t.part.stderr
# RUN: %{value} %t.stdout %t.stderr > %t.pad
# RUN: %{value} %t.part.stdout %t.part.stderr > %t.part.pad
# RUN: cmp %t.pad %t.part.pad
# PARTIAL:      {{^}}BOLT-WARNING: incomplete Mach-O instrumentation profile: 257 out of 257 functions have counters. Calls through the original entries of [[#MISSING]] functions with counters run the original code, which has no counters: the entries cannot be redirected to the new code. An instrumented caller still counts such a call. Execution of code without counters is missing from the profile. The lines of the instrumentation pass above count the functions and the counters that it prepared. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions{{$}}
# WARNING:      {{^}}BOLT-WARNING: incomplete Mach-O instrumentation profile:
# WARNING-NOT:  BOLT-

## The file that is linked with that room is instrumented as a whole.
# RUN: %macho_lld_nopad %t.o -headerpad %{readfile:%t.pad} -o %t.relinked
# RUN: %{bolt} %t.relinked -o %t.all > %t.all.log 2>&1
# RUN: FileCheck %s --check-prefix=RELINKED --implicit-check-not=incomplete \
# RUN:   < %t.all.log
# RUN: %{value} --none %t.all.log
# RELINKED: BOLT-INFO: 257 out of 257 functions (100.0% of the code) were optimized
# RELINKED: BOLT-INFO: entry redirects: {{[1-9][0-9]*}} direct, {{[1-9][0-9]*}} via branch islands, 0 not redirected
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ \
# RUN:   %python %S/Inputs/instrument-verify.py %t.all && %t.exe && %t.all %}

## Blocks that are aligned make the new code larger. The room that the
## error names is room for that code: the file that is linked with it is
## instrumented as a whole with the same option.
# RUN: not %{bolt} %t.exe -o %t.out --align-blocks > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=ERROR < %t.stderr
# RUN: %{value} %t.stdout %t.stderr > %t.pad.aligned
# RUN: %macho_lld_nopad %t.o -headerpad %{readfile:%t.pad.aligned} \
# RUN:   -o %t.relinked.aligned
# RUN: %{bolt} %t.relinked.aligned -o %t.all --align-blocks > %t.all.log 2>&1
# RUN: FileCheck %s --check-prefix=RELINKED --implicit-check-not=incomplete \
# RUN:   < %t.all.log
# RUN: %{value} --none %t.all.log

## An unwind table that keeps its entries and has no room for the new code
## of any function. The room that the error names is room for the table
## and for the islands: the file that is linked with it is instrumented as a
## whole as well.
# RUN: %python %S/Inputs/tighten-unwind.py %t.exe %t.tight 0
# RUN: not %{bolt} %t.tight -o %t.out --macho-reuse-unwind-entries=0 \
# RUN:   > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=TABLE < %t.stderr
# RUN: not ls %t.out
# TABLE:     {{^}}BOLT-ERROR: Mach-O instrumentation: the unwind table has no room for the new code of 257 functions with counters (100.0% of the code): 0 out of 257 functions would get counters, and execution of the other functions would not be counted.
# TABLE-NOT: BOLT-
# RUN: %{value} %t.stdout %t.stderr > %t.pad
# RUN: %macho_lld_nopad %t.o -headerpad %{readfile:%t.pad} -o %t.raw
# RUN: %python %S/Inputs/tighten-unwind.py %t.raw %t.relinked 0
# RUN: %{bolt} %t.relinked -o %t.all --macho-reuse-unwind-entries=0 \
# RUN:   > %t.all.log 2>&1
# RUN: FileCheck %s --check-prefix=RELINKED --implicit-check-not=incomplete \
# RUN:   --implicit-check-not='the unwind table has room' < %t.all.log
# RUN: %{value} --none %t.all.log

## A section that is aligned to 1 MiB, right before an address that it
## is aligned to: the link with more room moves it there and the new code
## after it by 1 MiB, out of the reach of a branch from every function. The
## room that the error names is room for the islands of such a link.
# RUN: %clang %macho_cflags -Wa,-defsym,ALIGNED=1 -c %s -o %t.aligned.o
# RUN: %macho_lld_nopad %t.aligned.o -headerpad 0x200 -o %t.aligned
# RUN: not %{bolt} %t.aligned -o %t.out > %t.stdout 2> %t.stderr
# RUN: cat %t.stdout %t.stderr | FileCheck %s --check-prefixes=ENTRIES,REJECTED
# RUN: %{value} %t.stdout %t.stderr > %t.pad
# RUN: %macho_lld_nopad %t.aligned.o -headerpad %{readfile:%t.pad} \
# RUN:   -o %t.aligned.relinked
# RUN: %{bolt} %t.aligned.relinked -o %t.all > %t.all.log 2>&1
# RUN: FileCheck %s --check-prefix=MOVED --implicit-check-not=incomplete \
# RUN:   < %t.all.log
# RUN: %{value} --none %t.all.log
# MOVED: BOLT-INFO: entry redirects: 0 direct, 257 via branch islands, 0 not redirected

## An image with 252 sections has section numbers for the three sections of
## the new segments and none for the section of the islands. This image has
## the room for all functions after its load commands, and its entries
## need islands: the error and the warning name that reason and no room.
# RUN: %clang %macho_cflags -Wa,-defsym,SECTIONS=1 -c %s -o %t.sections.o
# RUN: %macho_lld_nopad %t.sections.o -headerpad 0x200 -o %t.sections
# RUN: not %{bolt} %t.sections -o %t.out > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=NUMBERS < %t.stderr
# RUN: %{value} --none %t.stdout %t.stderr
# RUN: %{bolt} %t.sections -o %t.out --macho-instrument-partial \
# RUN:   > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=NUMBERS-PARTIAL < %t.stderr
# RUN: %{value} --none %t.stdout %t.stderr
# NUMBERS:         {{^}}BOLT-ERROR: Mach-O instrumentation: {{[1-9][0-9]*}} out of 257 functions with counters cannot have their original entry redirected to the new code: calls through these entries would run the original code, which has no counters. The lines of the instrumentation pass above count the functions and the counters that it prepared. No entry of this image gets a branch island: the image has no section ordinal left for the section of the branch islands. Pass --macho-instrument-partial for a profile without the execution of that code{{$}}
# NUMBERS-PARTIAL: {{^}}BOLT-WARNING: incomplete Mach-O instrumentation profile: 257 out of 257 functions have counters. Calls through the original entries of {{[1-9][0-9]*}} functions with counters run the original code, which has no counters: the entries cannot be redirected to the new code. An instrumented caller still counts such a call. Execution of code without counters is missing from the profile. The lines of the instrumentation pass above count the functions and the counters that it prepared. No entry of this image gets a branch island: the image has no section ordinal left for the section of the branch islands{{$}}

## Without room for the commands of the new segments the message for the same
## image names the room for all functions, with or without the option, and says
## that no entry gets an island. One link with that room gives the image of the
## case above.
# RUN: %macho_lld_nopad %t.sections.o -headerpad 0x40 -o %t.sections.tight
# RUN: not %{bolt} %t.sections.tight -o %t.out > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=COMMANDS < %t.stderr
# RUN: %{value} %t.stdout %t.stderr > %t.pad
# RUN: not %{bolt} %t.sections.tight -o %t.out --macho-instrument-partial \
# RUN:   > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=COMMANDS < %t.stderr
# RUN: %{value} %t.stdout %t.stderr | cmp - %t.pad
# RUN: %macho_lld_nopad %t.sections.o -headerpad %{readfile:%t.pad} \
# RUN:   -o %t.sections.relinked
# RUN: not %{bolt} %t.sections.relinked -o %t.out > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=NUMBERS < %t.stderr
# RUN: %{value} --none %t.stdout %t.stderr
# RUN: %{bolt} %t.sections.relinked -o %t.out --macho-instrument-partial \
# RUN:   > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=NUMBERS-PARTIAL < %t.stderr
# RUN: %{value} --none %t.stdout %t.stderr
# COMMANDS: {{^}}BOLT-ERROR: 'Mach-O layout': not enough room for the __BOLT and __BOLT_DATA segment commands: {{[0-9]+}} bytes are free, 384 are required. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions; even then no entry gets a branch island: the image has no section ordinal left for the section of the branch islands.{{$}}

## The message about the unwind table names that limit as well.
# RUN: %python %S/Inputs/tighten-unwind.py %t.sections %t.sections.table 0
# RUN: not %{bolt} %t.sections.table -o %t.out \
# RUN:   --macho-reuse-unwind-entries=0 2>&1 \
# RUN:   | FileCheck %s --check-prefix=NUMBERS-TABLE
# NUMBERS-TABLE: {{^}}BOLT-ERROR: Mach-O instrumentation: the unwind table has no room for the new code of {{[0-9]+}} functions with counters ({{.*}}% of the code): {{[0-9]+}} out of 257 functions would get counters, and execution of the other functions would not be counted. The lines of the instrumentation pass above count the functions and the counters that it prepared, not the ones that get new code. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions; even then no entry gets a branch island: the image has no section ordinal left for the section of the branch islands. Pass --macho-instrument-partial for a profile of a part of the program{{$}}

## The image has no section number for the islands whether its entries need
## islands or not: the limit is named for an image whose code a branch
## reaches from the end of the new code as well. With the room that image
## is instrumented.
# RUN: %clang %macho_cflags -Wa,-defsym,SECTIONS=1 -Wa,-defsym,NEAR=1 -c %s \
# RUN:   -o %t.near.o
# RUN: %macho_lld_nopad %t.near.o -headerpad 0x40 -o %t.near
# RUN: not %{bolt} %t.near -o %t.out > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=COMMANDS < %t.stderr
# RUN: %{value} %t.stdout %t.stderr > %t.pad
# RUN: %macho_lld_nopad %t.near.o -headerpad %{readfile:%t.pad} \
# RUN:   -o %t.near.relinked
# RUN: %{bolt} %t.near.relinked -o %t.all > %t.all.log 2>&1
# RUN: FileCheck %s --check-prefix=NEAR --implicit-check-not=incomplete \
# RUN:   < %t.all.log
# NEAR: BOLT-INFO: entry redirects: 257 direct, 0 via branch islands, 0 not redirected

## An image with 255 sections has no section number for the section of the
## new code either. A run that optimizes can do without one, with
## --macho-allow-sectionless: the message that names the room says what the
## room does not give.
# RUN: %python -c "open(r'%t.more.s', 'w').write(''.join('.section __DATA,__m%%d\n.byte 1\n' %% i for i in range(3)))"
# RUN: %clang %macho_cflags -c %t.more.s -o %t.more.o
# RUN: %macho_lld_nopad %t.near.o %t.more.o -headerpad 0x20 -o %t.full
# RUN: not %macho_bolt --lite=0 %t.full -o %t.out 2>&1 \
# RUN:   | FileCheck %s --check-prefix=FULL
# FULL: {{^}}BOLT-ERROR: 'Mach-O layout': no room for the load command of a new segment: {{[0-9]+}} bytes are free, 72 are required. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions; even then the new code gets no section: the image has no section ordinal left for it; even then no entry gets a branch island: the image has no section ordinal left for the section of the branch islands.{{$}}

## An image without an unwind table gets no islands, and a branch reaches the
## new code from none of the entries of this one: the message of an optimizing
## run names the room for the section of the new code, and says that no entry
## gets an island. With that room it leaves all entries as they are and names
## the reason and no room.
# RUN: %clang %macho_cflags -Wa,-defsym,NOCFI=1 -c %s -o %t.nocfi.o
# RUN: %macho_lld_nopad %t.nocfi.o -headerpad 0x40 -o %t.nocfi
# DEFINE: %{optimize} = %macho_bolt --lite=0 --macho-no-unwind-functions=all
# RUN: not %{optimize} %t.nocfi -o %t.out > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=NOTABLE < %t.stderr
# RUN: %{value} %t.stdout %t.stderr > %t.pad
# RUN: %{optimize} %t.nocfi -o %t.out --macho-allow-sectionless \
# RUN:   > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=BARE < %t.stderr
# RUN: %{value} %t.stdout %t.stderr | cmp - %t.pad
# RUN: %macho_lld_nopad %t.nocfi.o -headerpad %{readfile:%t.pad} \
# RUN:   -o %t.nocfi.relinked
# RUN: %{optimize} %t.nocfi.relinked -o %t.out > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=NOISLANDS < %t.stderr
# RUN: %{value} --none %t.stdout %t.stderr
# NOTABLE:   {{^}}BOLT-ERROR: 'Mach-O layout': no room for the section header of the new code. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions; even then no entry gets a branch island: the image has no unwind table, and only an image that has one gets branch islands. Pass --macho-allow-sectionless
# BARE:      {{^}}BOLT-WARNING: no entry was redirected: the output runs the code of the input. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions; even then no entry gets a branch island: the image has no unwind table, and only an image that has one gets branch islands{{$}}
# NOISLANDS: {{^}}BOLT-WARNING: no entry was redirected: the output runs the code of the input. No entry of this image gets a branch island: the image has no unwind table, and only an image that has one gets branch islands{{$}}

## For an image without an unwind table, the message says that it gets no
## islands even where a branch reaches its new code from all entries.
# RUN: %clang %macho_cflags -Wa,-defsym,NOCFI=1 -Wa,-defsym,NEAR=1 -c %s \
# RUN:   -o %t.nocfi.near.o
# RUN: %macho_lld_nopad %t.nocfi.near.o -headerpad 0x20 -o %t.nocfi.near
# RUN: not %{optimize} %t.nocfi.near -o %t.out 2>&1 \
# RUN:   | FileCheck %s --check-prefix=NOTABLE-NEAR
# NOTABLE-NEAR: {{^}}BOLT-ERROR: 'Mach-O layout': no room for the load command of a new segment: {{[0-9]+}} bytes are free, 72 are required. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions; even then no entry gets a branch island: the image has no unwind table, and only an image that has one gets branch islands.{{$}}

  .text

  .altmacro

## An image without unwind information has no unwind table.
  .macro CFI_START
.ifndef NOCFI
  .cfi_startproc
.endif
  .endm
  .macro CFI_END
.ifndef NOCFI
  .cfi_endproc
.endif
  .endm

## Functions whose instrumented code is several times as large as their
## code.
  .macro FUNCTION
  .p2align 2
_f\@:
  CFI_START
  .rept 64
  cbz w0, 1f
  add w0, w0, #1
1:
  .endr
  ret
  CFI_END
  .endm

  .rept 256
  FUNCTION
  .endr

## The program calls the first and the last function and returns 0.
  .globl _main
  .p2align 2
_main:
  CFI_START
  stp x29, x30, [sp, #-16]!
  mov x29, sp
.ifndef NOCFI
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
.endif
  mov w0, #1
  bl _f0
  bl _f255
  subs w0, w0, #129
  ldp x29, x30, [sp], #16
  ret
  CFI_END

.ifdef SECTIONS
## With the code, the unwind table and the data without contents, 252
## sections.
  .macro SECTION n
  .section __DATA,__s\n
  .byte 1
  .endm
  .set i, 0
  .rept 249
  SECTION %i
  .set i, i + 1
  .endr
.endif

.ifdef NOCFI
.ifndef NEAR
  .zerofill __DATA,__bss,_gap,200*1024*1024,4
.endif
.else
.ifdef ALIGNED
  .section __TEXT,__const
  .p2align 2
  .space 0x2174, 1
  .section __DATA,__before
  .p2align 2
  .space 0xdbff8, 1
  .section __DATA,__aligned
  .p2align 20
  .quad 1
  .zerofill __DATA,__bss,_gap,0x7eb0000,4
.else
.ifdef NEAR
  .zerofill __DATA,__bss,_gap,16,4
.else
## Data that puts the end of the new code out of the reach of a branch from
## the code, but not its start.
  .zerofill __DATA,__bss,_gap,0x7fc0000,4
.endif
.endif
.endif

.subsections_via_symbols
