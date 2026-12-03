## Check what llvm-bolt does when it instruments a Mach-O file that has no
## room for the new code of all functions. A function without new code has
## no counters, and the profile would lack it without a word: llvm-bolt
## stops and names an option of the linker whose room is enough in one link.
## With --macho-instrument-partial it instruments the functions that fit and
## says what the profile lacks.

# REQUIRES: bolt-runtime-darwin-arm64
# RUN: %clang %macho_cflags -c %s -o %t.o
# DEFINE: %{link} = %macho_lld_nopad %t.o
# DEFINE: %{tighten} = %python %S/Inputs/tighten-unwind.py
# DEFINE: %{bolt} = %macho_bolt -instrument --instrumentation-file=%t.fdata
# DEFINE: %{keep} = %{bolt} --macho-reuse-unwind-entries=0
# DEFINE: %{value} = %python %S/Inputs/headerpad-value.py

## Room for the load commands of the new segments, and 160 bytes after the
## unwind table.
# RUN: %{link} -headerpad 0x200 -o %t.raw
# RUN: %{tighten} %t.raw %t.exe 160

## The table that leaves out the entries of the code that no longer runs has
## room for all functions: nothing is missing, and the run names no room.
# RUN: %{bolt} %t.exe -o %t.reuse > %t.reuse.log 2>&1
# RUN: FileCheck %s --check-prefix=COMPLETE \
# RUN:   --implicit-check-not=incomplete < %t.reuse.log
# RUN: %{value} --none %t.reuse.log
# COMPLETE: BOLT-INFO: the plan of the unwind table reuses the table entries of 41 moved functions
# COMPLETE: BOLT-INFO: 41 out of 41 functions (100.0% of the code) were optimized
# COMPLETE: BOLT-INFO: entry redirects: 41 direct, 0 via branch islands, 0 not redirected

## The same for an image that has a section of data with the name that the
## section of the branch islands gets. The plan of the room for all functions
## checks whether the image has a section number for that section, with a layout
## that cannot be made for this image. That is no reason to end a run that needs
## no island.
# RUN: %clang %macho_cflags -Wa,-defsym,NAMED=1 -c %s -o %t.named.o
# RUN: %macho_lld_nopad %t.named.o -headerpad 0x200 -o %t.raw10
# RUN: %{tighten} %t.raw10 %t.named 160
# RUN: %{bolt} %t.named -o %t.named.out > %t.named.log 2>&1
# RUN: FileCheck %s --check-prefix=COMPLETE \
# RUN:   --implicit-check-not=incomplete < %t.named.log
# RUN: %{value} --none %t.named.log

## The table that keeps all entries has room for some of the functions.
## With the option, the functions that fit are instrumented, and the last
## line of the run, on the error stream, says what the profile lacks.
# RUN: %{keep} %t.exe -o %t.part --macho-instrument-partial -v=2 \
# RUN:   > %t.part.stdout 2> %t.part.stderr
# RUN: cat %t.part.stdout %t.part.stderr \
# RUN:   | FileCheck %s --check-prefixes=COUNTS,PARTIAL
# RUN: FileCheck %s --check-prefix=WARNING < %t.part.stderr
# COUNTS:       BOLT-INSTRUMENTER: Number of function descriptors: 41
# COUNTS:       BOLT-INFO: the unwind table has room for the new code of [[#FIT:]] out of 41 functions that have unwind information. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions{{$}}
# COUNTS:       BOLT-INFO: [[#FIT]] out of 41 functions
# COUNTS-NEXT:  BOLT-INFO:   [[#MISSING:41-FIT]] functions ([[SHARE:[0-9.]+]]% of the code) are skipped: no room in the unwind table
# PARTIAL:      BOLT-INFO: entry redirects: [[#FIT]] direct, 0 via branch islands, 0 not redirected
# PARTIAL:      {{^}}BOLT-WARNING: incomplete Mach-O instrumentation profile: [[#FIT]] out of 41 functions have counters. The unwind table has no room for the new code of the other [[#MISSING]] ([[SHARE]]% of the code). Execution of code without counters is missing from the profile. The lines of the instrumentation pass above count the functions and the counters that it prepared. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions{{$}}
# WARNING:      {{^}}BOLT-WARNING: incomplete Mach-O instrumentation profile:
# WARNING-NOT:  BOLT-

## Without the option llvm-bolt rejects the file, with the same counts and
## on the error stream, and writes no output.
# RUN: rm -f %t.out
# RUN: not %{keep} %t.exe -o %t.out > %t.stdout 2> %t.stderr
# RUN: not ls %t.out
# RUN: cat %t.part.stdout %t.stderr \
# RUN:   | FileCheck %s --check-prefixes=COUNTS,REJECTED
# RUN: FileCheck %s --check-prefix=ERROR < %t.stderr
# REJECTED:      {{^}}BOLT-ERROR: Mach-O instrumentation: the unwind table has no room for the new code of [[#MISSING]] functions with counters ([[SHARE]]% of the code): [[#FIT]] out of 41 functions would get counters, and execution of the other functions would not be counted. The lines of the instrumentation pass above count the functions and the counters that it prepared, not the ones that get new code. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions, or pass --macho-instrument-partial for a profile of a part of the program{{$}}
# ERROR:        {{^}}BOLT-ERROR: Mach-O instrumentation: the unwind table has no room for the new code of {{[1-9][0-9]*}} functions with counters ({{[0-9.]+}}% of the code): {{[0-9]+}} out of 41 functions would get counters, and execution of the other functions would not be counted. The lines of the instrumentation pass above count the functions and the counters that it prepared, not the ones that get new code. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions, or pass --macho-instrument-partial for a profile of a part of the program{{$}}
# ERROR-NOT:    BOLT-

## The run names one room, and the same one with the option. A run that
## writes no file says what the profile lacks as well.
# RUN: %{value} %t.stdout %t.stderr > %t.pad
# RUN: %{value} %t.part.stdout %t.part.stderr > %t.part.pad
# RUN: cmp %t.pad %t.part.pad
# RUN: %{keep} %t.exe -o /dev/null --macho-instrument-partial 2>&1 \
# RUN:   | FileCheck %s --check-prefix=WARNING

## A file that is linked with that room is instrumented as a whole by the
## same command, which names no room then.
# RUN: %{link} -headerpad %{readfile:%t.pad} -o %t.raw2
# RUN: %{tighten} %t.raw2 %t.relinked 160
# RUN: %{keep} %t.relinked -o %t.all > %t.all.log 2>&1
# RUN: FileCheck %s --check-prefix=RELINKED --implicit-check-not=incomplete \
# RUN:   --implicit-check-not='the unwind table has room' < %t.all.log
# RUN: %{value} --none %t.all.log
# RELINKED: BOLT-INFO: 41 out of 41 functions (100.0% of the code) were optimized
# RELINKED: BOLT-INFO: entry redirects: 41 direct, 0 via branch islands, 0 not redirected

## The program runs, and the profile that it writes has the calls that
## _main makes, of functions with counters and of functions without, and no
## record that starts in a function without counters.
# RUN: llvm-nm -n %t.exe > %t.nm
# DEFINE: %{check} = %python %S/Inputs/instrument-partial-check.py \
# DEFINE:   %t.part.stdout
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ \
# RUN:   rm -f %t.fdata && %t.raw && %t.part && %{check} %t.fdata %t.nm %}

## The check accepts such a profile, and no profile with a record that starts
## in a function without counters, that is not in a function of the program,
## or that lacks one of the two kinds of calls.
# RUN: echo "1 _main c 1 _leaf0 0 0 1" > %t.calls
# RUN: echo "1 _main a8 1 _frame19 0 0 1" >> %t.calls
# RUN: %{check} %t.calls %t.nm
# RUN: cp %t.calls %t.wrong
# RUN: echo "1 _frame19 4 1 _main 0 0 1" >> %t.wrong
# RUN: not %{check} %t.wrong %t.nm
# RUN: cp %t.calls %t.wrong
# RUN: echo "1 _main ffffffff 1 _leaf1 0 0 1" >> %t.wrong
# RUN: not %{check} %t.wrong %t.nm
# RUN: cp %t.calls %t.wrong
# RUN: echo "1 _main 10 1 _nonexistent 0 0 1" >> %t.wrong
# RUN: not %{check} %t.wrong %t.nm
# RUN: echo "1 _main c 1 _leaf0 0 0 1" > %t.wrong
# RUN: not %{check} %t.wrong %t.nm
# RUN: echo "1 _main a8 1 _frame19 0 0 1" > %t.wrong
# RUN: not %{check} %t.wrong %t.nm

## The option is for an instrumenting run.
# RUN: not %macho_bolt %t.exe -o %t.out --macho-instrument-partial 2>&1 \
# RUN:   | FileCheck %s --check-prefix=OPTION
# OPTION: --macho-instrument-partial requires --instrument

## An image without function starts does not show where its functions are,
## and its table keeps all entries: the default options reject it. Linked
## with the room that the error names, it is instrumented as a whole.
# RUN: %{link} -headerpad 0x200 -no_function_starts -o %t.raw3
# RUN: %{tighten} %t.raw3 %t.nostarts 160
# RUN: not %{bolt} %t.nostarts -o %t.out > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=ERROR < %t.stderr
# RUN: not ls %t.out
# RUN: %{value} %t.stdout %t.stderr > %t.pad
# RUN: %{link} -headerpad %{readfile:%t.pad} -no_function_starts -o %t.raw4
# RUN: %{tighten} %t.raw4 %t.relinked 160
# RUN: %{bolt} %t.relinked -o %t.all > %t.all.log 2>&1
# RUN: FileCheck %s --check-prefix=RELINKED --implicit-check-not=incomplete \
# RUN:   --implicit-check-not='the unwind table has room' < %t.all.log
# RUN: %{value} --none %t.all.log

## The load commands of this file have no room for the commands of the new
## segments, and its unwind table has room for the new code of all functions
## in the padding after it. Another link has other padding: the room that
## the error names has room for the table as well.
# RUN: %{link} -headerpad 0x60 -o %t.raw7
# RUN: %{tighten} %t.raw7 %t.nocmds 240
# RUN: not %{keep} %t.nocmds -o %t.out > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=COMMANDS < %t.stderr
# RUN: not ls %t.out
# COMMANDS:     {{^}}BOLT-ERROR: 'Mach-O layout': not enough room for the __BOLT and __BOLT_DATA segment commands: {{[0-9]+}} bytes are free, 384 are required. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions.{{$}}
# COMMANDS-NOT: BOLT-
# RUN: %{value} %t.stdout %t.stderr > %t.pad
# RUN: %{link} -headerpad %{readfile:%t.pad} -o %t.raw8
# RUN: %{tighten} %t.raw8 %t.relinked 0
# RUN: %{keep} %t.relinked -o %t.all > %t.all.log 2>&1
# RUN: FileCheck %s --check-prefix=RELINKED --implicit-check-not=incomplete \
# RUN:   --implicit-check-not='the unwind table has room' < %t.all.log
# RUN: %{value} --none %t.all.log

## An image whose new code is out of the reach of a branch from its code
## needs an island for every entry. No entry of its table can be left out,
## and the room that the error names has room for the islands as well.
# RUN: %clang %macho_cflags -Wa,-defsym,FAR=1 -c %s -o %t.far.o
# RUN: %macho_lld_nopad %t.far.o -headerpad 0x200 -o %t.raw5
# RUN: %{tighten} %t.raw5 %t.far 160
# RUN: not %{bolt} %t.far -o %t.out > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=ERROR < %t.stderr
# RUN: not ls %t.out
# RUN: %{value} %t.stdout %t.stderr > %t.pad
# RUN: %macho_lld_nopad %t.far.o -headerpad %{readfile:%t.pad} -o %t.raw6
# RUN: %{tighten} %t.raw6 %t.relinked 160
# RUN: %{bolt} %t.relinked -o %t.all > %t.all.log 2>&1
# RUN: FileCheck %s --check-prefix=FAR --implicit-check-not=incomplete \
# RUN:   --implicit-check-not='the unwind table has room' < %t.all.log
# RUN: %{value} --none %t.all.log
# FAR: BOLT-INFO: 41 out of 41 functions (100.0% of the code) were optimized
# FAR: BOLT-INFO: entry redirects: 0 direct, 41 via branch islands, 0 not redirected

## The data of this image has a pointer to the end of the constants before
## its unwind table, which is the address of the table: the table has to
## stay where it is, and room after the load commands is not room for a
## larger one. The messages name that reason and no room.
# RUN: %clang %macho_cflags -Wa,-defsym,KEEP=1 -c %s -o %t.keep.o
# RUN: %macho_lld_nopad %t.keep.o -headerpad 0x200 -o %t.raw9
# RUN: %{tighten} %t.raw9 %t.keep 160
# RUN: not %{keep} %t.keep -o %t.out > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=FIXED-INFO < %t.stdout
# RUN: FileCheck %s --check-prefix=FIXED < %t.stderr
# RUN: %{value} --none %t.stdout %t.stderr
# RUN: not ls %t.out
# FIXED-INFO: BOLT-INFO: the unwind table has room for the new code of {{[0-9]+}} out of 41 functions that have unwind information. The unwind table has to keep its address and cannot use room after the load commands{{$}}
# FIXED:      {{^}}BOLT-ERROR: Mach-O instrumentation: the unwind table has no room for the new code of {{[0-9]+}} functions with counters ({{[0-9.]+}}% of the code): {{[0-9]+}} out of 41 functions would get counters, and execution of the other functions would not be counted. The lines of the instrumentation pass above count the functions and the counters that it prepared, not the ones that get new code. The unwind table has to keep its address and cannot use room after the load commands. Pass --macho-instrument-partial for a profile of a part of the program{{$}}
# FIXED-NOT:  BOLT-
## More room after the load commands changes nothing.
# RUN: %macho_lld_nopad %t.keep.o -headerpad 0x4000 -o %t.raw10
# RUN: %{tighten} %t.raw10 %t.keep.padded 160
# RUN: not %{keep} %t.keep.padded -o %t.out > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=FIXED < %t.stderr
# RUN: %{value} --none %t.stdout %t.stderr
## With the option the warning names the reason as well, and no room.
# RUN: %{keep} %t.keep.padded -o %t.out --macho-instrument-partial \
# RUN:   > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=FIXED-PARTIAL < %t.stderr
# RUN: %{value} --none %t.stdout %t.stderr
# FIXED-PARTIAL: {{^}}BOLT-WARNING: incomplete Mach-O instrumentation profile: {{[0-9]+}} out of 41 functions have counters.{{.*}} The unwind table has to keep its address and cannot use room after the load commands{{$}}

## The same table in an image that needs an island for every entry and has
## no room for them after its load commands. The table has room where it
## is, in the padding that this link left after it. The message that names
## the room says that the table gets none of it: a link with that room has
## other padding after the table, and nothing says that it is enough.
# RUN: %clang %macho_cflags -Wa,-defsym,KEEP=1 -Wa,-defsym,FAR=1 -c %s \
# RUN:   -o %t.keepfar.o
# RUN: %macho_lld_nopad %t.keepfar.o -headerpad 0x200 -o %t.keepfar
# RUN: not %{bolt} %t.keepfar -o %t.out > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=FIXED-FAR < %t.stderr
# RUN: %{value} %t.stdout %t.stderr
# FIXED-FAR: {{^}}BOLT-ERROR: Mach-O instrumentation: {{[0-9]+}} out of 41 functions with counters cannot have their original entry redirected to the new code: calls through these entries would run the original code, which has no counters. The lines of the instrumentation pass above count the functions and the counters that it prepared. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions; even then the unwind table gets none of it: it has to keep its address. Pass --macho-instrument-partial for a profile without the execution of that code{{$}}

## A file in which no function with counters gets new code is rejected with
## the option as well. With --conservative-instrumentation only the last
## function of this program has counters, and the table has room for the
## new code of 22 other functions.
# RUN: %clang %macho_cflags -Wa,-defsym,NONE=1 -c %s -o %t.none.o
# RUN: %macho_lld_nopad %t.none.o -headerpad 0x200 -o %t.raw9
# RUN: %{tighten} %t.raw9 %t.none 160
# RUN: not %{keep} %t.none -o %t.out --conservative-instrumentation \
# RUN:   --macho-instrument-partial 2>&1 | FileCheck %s --check-prefix=NONE
# NONE: BOLT-INFO: 22 out of 42 functions
# NONE: no eligible functions for Mach-O instrumentation: none of the 1 functions with counters gets new code. The unwind table has no room for the new code of 1 of them. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions.{{$}}

  .text

## The program calls every function and returns 0. It is the first function
## of the image, which has room in every table of this test.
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
.ifndef NONE
  .irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19
  bl _leaf\n
  bl _frame\n
  .endr
  subs w0, w0, #60
.endif
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc

## Two functions with different unwind information, which keeps the linker
## from describing consecutive functions with one entry of the table.
  .irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19
  .globl _leaf\n
  .p2align 2
_leaf\n:
  .cfi_startproc
  add w0, w0, #1
  ret
  .cfi_endproc

  .globl _frame\n
  .p2align 2
_frame\n:
  .cfi_startproc
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  add w0, w0, #2
  ldp x29, x30, [sp], #16
  ret
  .cfi_endproc
  .endr

## The last function of the image, and the only one with a branch.
.ifdef NONE
  .globl _last
  .p2align 2
_last:
  .cfi_startproc
  cbz w0, Llast
  nop
Llast:
  ret
  .cfi_endproc
.endif

## Data that puts the new code out of the reach of a branch from the code.
.ifdef FAR
  .zerofill __DATA,__bss,_far_gap,200*1024*1024,4
.endif

## Data in a section with the name of the section of the islands.
.ifdef NAMED
  .section __TEXT,__bolt_islands
  .p2align 2
  .long 1, 2, 3, 4
.endif

## A pointer to the end of the constants before the unwind table.
.ifdef KEEP
  .section __TEXT,__const
  .p2align 2
_constants:
  .long 1, 2, 3, 4
  .section __DATA,__data
  .globl _constants_end
  .p2align 3
_constants_end:
  .quad _constants + 16
.endif

.subsections_via_symbols
