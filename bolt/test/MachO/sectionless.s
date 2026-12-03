## Check what BOLT does with an arm64 Mach-O file whose load commands have no
## room for the section header of the new code. The new code of a Mach-O file
## gets a section and symbols. Tools that rebuild a file from its sections,
## llvm-strip and llvm-objcopy among them, drop code that has none and say
## nothing. Without room for the section header, BOLT stops unless
## --macho-allow-sectionless allows such code.

# RUN: %clang %macho_cflags -c %s -o %t.o
# DEFINE: %{link} = %macho_lld_nopad %t.o
# DEFINE: %{bolt} = %macho_bolt --macho-keep-uuid
# DEFINE: %{no-tmp} = %python -c "import glob, sys; sys.exit(len(glob.glob(sys.argv[1] + '.tmp-*')))"

## 96 bytes fit the 72-byte command of a segment, but not the 80 bytes of the
## header of its section. The error names the total pad to link with and the
## option. It leaves the input and an output of an earlier run alone.
# RUN: %{link} -headerpad 0x60 -o %t.tight
# RUN: cp %t.tight %t.saved
# RUN: echo earlier > %t.out
# RUN: not %{bolt} %t.tight -o %t.out > %t.log 2>&1
# RUN: FileCheck %s --check-prefix=REJECT --implicit-check-not='no section or symbols' < %t.log
# RUN: cmp %t.tight %t.saved
# RUN: echo earlier | cmp - %t.out
# RUN: %{no-tmp} %t.out
# REJECT: BOLT-ERROR: 'Mach-O layout': no room for the section header of the new code. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions, or pass --macho-allow-sectionless to emit the code without a section or symbols; llvm-strip, llvm-objcopy and other section-based tools drop sectionless code without a diagnostic.

## The pad that the error names is enough for all the new code.
# RUN: %python %S/Inputs/headerpad-value.py %t.log > %t.pad
# RUN: %{link} -headerpad %{readfile:%t.pad} -o %t.fit
# RUN: %{bolt} %t.fit -o %t.fit.out | FileCheck %s --check-prefix=NAMED --implicit-check-not='no section or symbols' --implicit-check-not='are skipped'
# RUN: llvm-objdump --macho --private-headers %t.fit.out | FileCheck %s --check-prefix=NAMED-HEADERS
# RUN: llvm-nm %t.fit.out | FileCheck %s --check-prefix=NAMED-SYMBOLS
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.fit.out %}
# NAMED: entry redirects: 3 direct, 0 via branch islands, 0 not redirected
# NAMED-HEADERS:      sectname __text
# NAMED-HEADERS:      sectname __text
# NAMED-HEADERS-NEXT:  segname __BOLT
# NAMED-SYMBOLS: T _main
# NAMED-SYMBOLS: s _main

## The option has no effect on an input that has room for the header.
# RUN: %{bolt} %t.fit -o %t.fit.allow --macho-allow-sectionless | FileCheck %s --check-prefix=NAMED --implicit-check-not='no section or symbols'
# RUN: cmp %t.fit.out %t.fit.allow

## With the option the code of the tight input has no section and no symbols.
# RUN: %{bolt} %t.tight -o %t.bare --macho-allow-sectionless | FileCheck %s --check-prefix=BARE
# RUN: llvm-objdump --macho --private-headers %t.bare | FileCheck %s --check-prefix=BARE-HEADERS
# RUN: llvm-nm %t.bare | FileCheck %s --check-prefix=BARE-SYMBOLS --implicit-check-not='s _main'
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.bare %}
# BARE: BOLT-INFO: the new code has no section or symbols. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions. Section-based strip and edit tools cannot preserve sectionless code{{$}}
# BARE: entry redirects: 3 direct, 0 via branch islands, 0 not redirected
# BARE-HEADERS:      segname __BOLT
# BARE-HEADERS:      nsects 0
# BARE-SYMBOLS: T _main

## An output without new code has no sectionless code: nothing to reject.
# RUN: %clang %macho_cflags -Wa,-defsym,NOUNWIND=1 -c %s -o %t.none.o
# RUN: %macho_lld_nopad %t.none.o -headerpad 0x60 -o %t.none
# RUN: %{bolt} %t.none --macho-no-unwind-functions=none -o %t.none.out 2>&1 | FileCheck %s --check-prefix=NONE
# RUN: llvm-objdump --macho --private-headers %t.none.out | FileCheck %s --check-prefix=NONE-HEADERS --implicit-check-not=__BOLT
# NONE: BOLT-WARNING: no functions were emitted
# NONE-HEADERS: segname __TEXT

## Instrumentation needs its sections. The option is an error there, also for
## an input that has room for them, and so it is for an ELF file.
# RUN: %macho_lld %t.o -o %t.room
# RUN: rm -f %t.instr
# RUN: not %{bolt} %t.room -instrument --macho-allow-sectionless -o %t.instr 2>&1 | FileCheck %s --check-prefix=INSTRUMENT
# RUN: not %{bolt} %t.tight -instrument --macho-allow-sectionless -o %t.instr 2>&1 | FileCheck %s --check-prefix=INSTRUMENT
# RUN: %python -c "import os, sys; sys.exit(os.path.lexists(sys.argv[1]))" %t.instr
# RUN: %{no-tmp} %t.instr
# INSTRUMENT: --macho-allow-sectionless is not supported with --instrument: Mach-O instrumentation requires section headers for __BOLT and __BOLT_DATA

# RUN: echo '.globl _start' > %t.elf.s
# RUN: echo '_start: ret' >> %t.elf.s
# RUN: %clang --target=aarch64-unknown-linux-gnu -c %t.elf.s -o %t.elf.o
# RUN: ld.lld %t.elf.o -o %t.elf
# RUN: rm -f %t.elf.out
# RUN: not llvm-bolt %t.elf --macho-allow-sectionless -o %t.elf.out 2>&1 | FileCheck %s --check-prefix=ELF
# RUN: %python -c "import os, sys; sys.exit(os.path.lexists(sys.argv[1]))" %t.elf.out
# ELF: --macho-allow-sectionless requires an arm64 Mach-O input

  .macro BEGIN
  .ifndef NOUNWIND
  .cfi_startproc
  .endif
  .endm
  .macro END
  .ifndef NOUNWIND
  .cfi_endproc
  .endif
  .endm

  .text
  .p2align 2
_one:
  BEGIN
  mov w0, #1
  ret
  END

  .p2align 2
_two:
  BEGIN
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .ifndef NOUNWIND
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  .endif
  bl _one
  ldp x29, x30, [sp], #16
  ret
  END

  .globl _main
  .p2align 2
_main:
  BEGIN
  stp x29, x30, [sp, #-16]!
  mov x29, sp
  .ifndef NOUNWIND
  .cfi_def_cfa w29, 16
  .cfi_offset w30, -8
  .cfi_offset w29, -16
  .endif
  bl _two
  sub w0, w0, #1
  ldp x29, x30, [sp], #16
  ret
  END
  .subsections_via_symbols
