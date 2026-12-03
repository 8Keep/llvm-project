## Check what llvm-bolt does when it rejects a Mach-O file: it says why once, in
## a line that starts with BOLT-ERROR, fails and writes no output. The line goes
## where llvm-bolt prints its other lines: after them in the file that
## --log-file names, or to the standard error stream if there is no such file.
## The reader of a profile prints a line of its own to the standard error stream
## in both cases.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: rm -f %t.out

## A symbol with a name that BOLT uses for its own symbols. BOLT finds it
## when it reads the symbols.
# RUN: %clang %macho_cflags -c %s -o %t.reserved.o -Wa,--defsym,RESERVED=1
# RUN: %macho_lld %t.reserved.o -o %t.reserved
# RUN: not %macho_bolt %t.reserved -o %t.out > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=START --implicit-check-not=BOLT-ERROR < %t.stdout
# RUN: FileCheck %s --check-prefixes=RESERVED,END --implicit-check-not=BOLT-INFO < %t.stderr
# RUN: not %macho_bolt %t.reserved -o %t.out --log-file=%t.log > %t.stdout 2> %t.stderr
# RUN: count 0 < %t.stdout
# RUN: FileCheck %s --allow-empty --check-prefix=TERMINAL < %t.stderr
# RUN: FileCheck %s --check-prefixes=START,RESERVED,END < %t.log

## A profile that cannot be read. BOLT finds it before it disassembles. The
## reader of the profile says where it stopped on the standard error stream,
## also if there is a log file.
# RUN: %macho_lld %t.o -o %t.exe
# RUN: echo "1 main 0 1 main 4 0 notanumber" > %t.fdata
# RUN: not %macho_bolt %t.exe -o %t.out --data %t.fdata > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=START --implicit-check-not=BOLT-ERROR < %t.stdout
# RUN: FileCheck %s --check-prefixes=READER,PROFILE,END --implicit-check-not=BOLT-INFO < %t.stderr
# RUN: not %macho_bolt %t.exe -o %t.out --data %t.fdata --log-file=%t.log > %t.stdout 2> %t.stderr
# RUN: count 0 < %t.stdout
# RUN: FileCheck %s --check-prefix=READER --implicit-check-not=BOLT- < %t.stderr
# RUN: FileCheck %s --check-prefixes=START,PROFILE,END < %t.log

## No room for the load command of the new segment. BOLT finds it in the pass
## that fixes which functions are emitted, after the passes that print what
## they found about the profile.
# RUN: %macho_lld_nopad -headerpad 0 %t.o -o %t.nopad
# RUN: not %macho_bolt %t.nopad -o %t.out > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefixes=START,PASSES --implicit-check-not=BOLT-ERROR < %t.stdout
# RUN: FileCheck %s --check-prefixes=NOPAD,END --implicit-check-not=BOLT-INFO < %t.stderr
# RUN: not %macho_bolt %t.nopad -o %t.out --log-file=%t.log > %t.stdout 2> %t.stderr
# RUN: count 0 < %t.stdout
# RUN: FileCheck %s --allow-empty --check-prefix=TERMINAL < %t.stderr
# RUN: FileCheck %s --check-prefixes=START,PASSES,NOPAD,END < %t.log

## Room for the load command, but not for the header of a section.
# RUN: %macho_lld_nopad -headerpad 0x60 %t.o -o %t.tight
# RUN: not %macho_bolt %t.tight -o %t.out > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefixes=START,PASSES --implicit-check-not=BOLT-ERROR < %t.stdout
# RUN: FileCheck %s --check-prefixes=TIGHT,END --implicit-check-not=BOLT-INFO < %t.stderr
# RUN: not %macho_bolt %t.tight -o %t.out --log-file=%t.log > %t.stdout 2> %t.stderr
# RUN: count 0 < %t.stdout
# RUN: FileCheck %s --allow-empty --check-prefix=TERMINAL < %t.stderr
# RUN: FileCheck %s --check-prefixes=START,PASSES,TIGHT,END < %t.log

## A pointer in the data to the start of the unwind table: the table cannot
## be replaced. BOLT finds it in the pass that fixes which functions are
## emitted, when it looks for room for the table of the new code. The line
## of the error starts a line of its own.
# RUN: %clang %macho_cflags -c %s -o %t.table.o -Wa,--defsym,TABLE=1
# RUN: %macho_lld %t.table.o -o %t.table
# RUN: not %macho_bolt %t.table -o %t.out > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefixes=START,PASSES --implicit-check-not=BOLT-ERROR < %t.stdout
# RUN: FileCheck %s --check-prefixes=TABLE,END --implicit-check-not=BOLT-INFO < %t.stderr
# RUN: not %macho_bolt %t.table -o %t.out --log-file=%t.log > %t.stdout 2> %t.stderr
# RUN: count 0 < %t.stdout
# RUN: FileCheck %s --allow-empty --check-prefix=TERMINAL < %t.stderr
# RUN: FileCheck %s --check-prefixes=START,PASSES,TABLE,END < %t.log

## An option that is not supported for a Mach-O file. BOLT rejects it when
## it reads the options.
# RUN: not %macho_bolt %t.exe -o %t.out --inline-memcpy > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=START --implicit-check-not=BOLT-ERROR < %t.stdout
# RUN: FileCheck %s --check-prefixes=OPTION,END -DOPTION=inline-memcpy --implicit-check-not=BOLT-INFO < %t.stderr
# RUN: not %macho_bolt %t.exe -o %t.out --inline-memcpy --log-file=%t.log > %t.stdout 2> %t.stderr
# RUN: count 0 < %t.stdout
# RUN: FileCheck %s --allow-empty --check-prefix=TERMINAL < %t.stderr
# RUN: FileCheck %s --check-prefixes=START,OPTION,END -DOPTION=inline-memcpy < %t.log
# RUN: not %macho_bolt %t.exe -o %t.out --memcpy1-spec=_main > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=START --implicit-check-not=BOLT-ERROR < %t.stdout
# RUN: FileCheck %s --check-prefixes=OPTION,END -DOPTION=memcpy1-spec --implicit-check-not=BOLT-INFO < %t.stderr
# RUN: not %macho_bolt %t.exe -o %t.out --memcpy1-spec=_main --log-file=%t.log > %t.stdout 2> %t.stderr
# RUN: count 0 < %t.stdout
# RUN: FileCheck %s --allow-empty --check-prefix=TERMINAL < %t.stderr
# RUN: FileCheck %s --check-prefixes=START,OPTION,END -DOPTION=memcpy1-spec < %t.log

# RUN: not %macho_bolt %t.exe -o %t.out -plt=hot > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefix=START --implicit-check-not=BOLT-ERROR < %t.stdout
# RUN: FileCheck %s --check-prefixes=OPTION,END -DOPTION=plt --implicit-check-not=BOLT-INFO < %t.stderr
# RUN: not %macho_bolt %t.exe -o %t.out -plt=hot --log-file=%t.log > %t.stdout 2> %t.stderr
# RUN: count 0 < %t.stdout
# RUN: FileCheck %s --allow-empty --check-prefix=TERMINAL < %t.stderr
# RUN: FileCheck %s --check-prefixes=START,OPTION,END -DOPTION=plt < %t.log

## A pass that returns a fatal error: a list of functions
## that cannot be opened. The passes before it have run.
# RUN: rm -f %t.order
# DEFINE: %{order} = --reorder-functions=hfsort --function-order=%t.order
# RUN: not %macho_bolt %t.exe -o %t.out %{order} > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefixes=START,PASSES --implicit-check-not=BOLT-ERROR < %t.stdout
# RUN: FileCheck %s --check-prefixes=ORDER,END --implicit-check-not=BOLT-INFO < %t.stderr
# RUN: not %macho_bolt %t.exe -o %t.out %{order} --log-file=%t.log > %t.stdout 2> %t.stderr
# RUN: count 0 < %t.stdout
# RUN: FileCheck %s --allow-empty --check-prefix=TERMINAL < %t.stderr
# RUN: FileCheck %s --check-prefixes=START,PASSES,ORDER,END < %t.log

## An error on which llvm-bolt exits where it is found, in code that the
## rewriter calls: a pass that rejects its option, a list of functions that
## cannot be opened when the functions are selected, and two options that
## exclude each other. What llvm-bolt printed up to there, and the error, are in
## the log file.
# RUN: not %macho_bolt %t.exe -o %t.out --reg-reassign > %t.stdout 2> %t.stderr
# RUN: FileCheck %s --check-prefixes=START,PASSES --implicit-check-not=BOLT-ERROR < %t.stdout
# RUN: FileCheck %s --check-prefixes=REG-REASSIGN,END --implicit-check-not=BOLT-INFO < %t.stderr
## Without a log file, the lines of the two standard streams are in the
## order in which they were printed when both go to one place.
# RUN: not %macho_bolt %t.exe -o %t.out --reg-reassign 2>&1 \
# RUN:   | FileCheck %s --check-prefixes=START,PASSES,REG-REASSIGN,END
# DEFINE: %{log} = not %macho_bolt %t.exe -o %t.out --log-file=%t.log
# RUN: %{log} --reg-reassign 2>&1 | FileCheck %s --allow-empty --check-prefix=TERMINAL
# RUN: FileCheck %s --check-prefixes=START,PASSES,REG-REASSIGN,END < %t.log
# RUN: %{log} --three-way-branch 2>&1 | FileCheck %s --allow-empty --check-prefix=TERMINAL
# RUN: FileCheck %s --check-prefixes=START,PASSES,THREE-WAY,END < %t.log
# RUN: %{log} --cmov-conversion 2>&1 | FileCheck %s --allow-empty --check-prefix=TERMINAL
# RUN: FileCheck %s --check-prefixes=START,PASSES,CMOV,END < %t.log
# RUN: %{log} --jt-footprint-reduction 2>&1 | FileCheck %s --allow-empty --check-prefix=TERMINAL
# RUN: FileCheck %s --check-prefixes=START,PASSES,JT-FOOTPRINT,END < %t.log
# RUN: %{log} --insert-retpolines 2>&1 | FileCheck %s --allow-empty --check-prefix=TERMINAL
# RUN: FileCheck %s --check-prefixes=START,PASSES,RETPOLINES,END < %t.log
# RUN: %{log} --stoke 2>&1 | FileCheck %s --allow-empty --check-prefix=TERMINAL
# RUN: FileCheck %s --check-prefixes=START,PASSES,STOKE,END < %t.log
# RUN: %{log} --reorder-functions=user --function-order=%t.order 2>&1 | FileCheck %s --allow-empty --check-prefix=TERMINAL
# RUN: FileCheck %s --check-prefixes=START,ORDER,END < %t.log
# RUN: %{log} --funcs=_main --skip-funcs=_main 2>&1 | FileCheck %s --allow-empty --check-prefix=TERMINAL
# RUN: FileCheck %s --check-prefixes=START,SELECTION,END < %t.log

## The errors of the instrumentation runtime: an option that this runtime
## does not have, and an archive that is not the runtime.
# RUN: %{log} --instrument --instrumentation-sleep-time=3 2>&1 | count 0
# RUN: FileCheck %s --check-prefixes=START,OPTION,END -DOPTION=instrumentation-sleep-time < %t.log
# RUN: rm -f %t.other.a
# RUN: llvm-ar crs %t.other.a %t.o
# RUN: %{log} --instrument --runtime-instrumentation-lib=%t.other.a 2>&1 | count 0
# RUN: FileCheck %s --check-prefixes=START,PASSES,RUNTIME,END -DARCHIVE=%t.other.a -DMEMBER=%basename_t.tmp.o < %t.log

# RUN: not ls %t.out

# TERMINAL-NOT: BOLT-
# START:    BOLT-INFO: Target architecture: aarch64
# PASSES:   BOLT-INFO: 0 out of 1 functions in the binary (0.0%) have non-empty execution profile
# RESERVED: {{^}}BOLT-ERROR: the input defines the symbol __BOLT_reserved. Names that start with __BOLT_ are reserved
# READER:   expected decimal number
# PROFILE:  {{^}}BOLT-ERROR: 'cannot pre-process profile':
# NOPAD:    {{^}}BOLT-ERROR: 'Mach-O layout': no room for the load command of a new segment: {{[0-9]+}} bytes are free, 72 are required. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions.{{$}}
# TIGHT:    {{^}}BOLT-ERROR: 'Mach-O layout': no room for the section header of the new code. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions, or pass --macho-allow-sectionless
# TABLE:    {{^}}BOLT-ERROR: 'cannot plan Mach-O layout': Mach-O writer: cannot replace referenced or patched original __unwind_info.
# OPTION:   {{^}}BOLT-ERROR: -[[OPTION]] is not supported for Mach-O files
# REG-REASSIGN: {{^}}BOLT-ERROR: reg-reassign is specific to X86
# THREE-WAY:    {{^}}BOLT-ERROR: three way branch is supported only on X86
# CMOV:         {{^}}BOLT-ERROR: CMOV conversion is specific to X86
# JT-FOOTPRINT: {{^}}BOLT-ERROR: jt-footprint-reduction is supported only on X86
# RETPOLINES:   {{^}}BOLT-ERROR: retpoline-insertion is specific to X86
# STOKE:        {{^}}BOLT-ERROR: stoke-get-stat is specific to X86
# ORDER:        {{^}}FATAL BOLT-ERROR: Ordered functions file "{{.*}}.order" can't be opened.
# SELECTION:    {{^}}BOLT-ERROR: cannot select functions to process and skip at the same time. Please use only one type of selection.
# RUNTIME:      {{^}}BOLT-ERROR: Mach-O instrumentation: [[ARCHIVE]]([[MEMBER]]): expected a little-endian AArch64 ELF relocatable object;
# RUNTIME-SAME: use --runtime-instrumentation-lib to specify a Darwin arm64 runtime built on Linux or an arm64 Mac
# END-NOT:  BOLT-

  .text
  .globl _main
  .p2align 2
_main:
  .cfi_startproc
  mov w0, #0
  ret
  .cfi_endproc
.ifdef RESERVED
  .globl __BOLT_reserved
  .p2align 2
__BOLT_reserved:
  .cfi_startproc
  ret
  .cfi_endproc
.endif
.ifdef TABLE
  .section __DATA,__data
  .p2align 3
  .quad section$start$__TEXT$__unwind_info
.endif
