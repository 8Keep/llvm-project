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

# RUN: not ls %t.out

# TERMINAL-NOT: BOLT-
# START:    BOLT-INFO: Target architecture: aarch64
# RESERVED: {{^}}BOLT-ERROR: the input defines the symbol __BOLT_reserved. Names that start with __BOLT_ are reserved
# READER:   expected decimal number
# PROFILE:  {{^}}BOLT-ERROR: 'cannot pre-process profile':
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
