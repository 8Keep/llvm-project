## Check that llvm-bolt gives the branch islands that fit into the header
## padding of an arm64 Mach-O executable to the functions that are executed most
## often. All candidates have the same compact unwind encoding, and every leaf
## returns a different constant, so that its copy is identifiable even without
## symbols. The one hot leaf comes after the cold ones, so an allocation in
## address order fails the test.

# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: echo 'no_lbr cycles' > %t.fdata
# RUN: echo '1 _cold23 0 1000' >> %t.fdata
# DEFINE: %{link} = %macho_lld_nopad %t.o
# DEFINE: %{input} = %t.partial
# DEFINE: %{run-opt} = %macho_bolt %{input} -lite=0 -data %t.fdata -o %{input}.opt > %t.log
# DEFINE: %{check} = %python %S/Inputs/far-island-check.py llvm-objdump %{input} %{input}.opt %t.log
# DEFINE: %{native} = %python %S/Inputs/instrument-verify.py %{input} %{input}.opt && %{input} && %{input}.opt

## The 152-byte new segment command plus the 80-byte island section header
## leave 96 bytes: six islands. The unwind table fits in its original section.
# RUN: %{link} -headerpad 0x148 -o %{input}
# RUN: %{run-opt} && %{check}
# RUN: FileCheck %s --check-prefix=SIX < %t.log
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %{native} %}

## With a smaller budget only the profile-hot leaf should get an island.
# REDEFINE: %{input} = %t.one
# RUN: %{link} -headerpad 0xf8 -o %{input}
# RUN: %{run-opt} && %{check}
# RUN: FileCheck %s --check-prefix=ONE < %t.log
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %{native} %}

## The old sectionless fixture still has 25 new function starts. The 24 bytes
## after its 72-byte command used to hold a naked island. It must now have
## none; the optimizer can emit the copies and leave every old entry alone.
## Code without a section needs --macho-allow-sectionless.
# REDEFINE: %{input} = %t.bare
# RUN: %{link} -headerpad 0x60 -o %{input}
# RUN: %{run-opt} --macho-allow-sectionless 2> %t.zero.err && %{check} --sectionless
# RUN: FileCheck %s --check-prefix=WARNING < %t.zero.err
# RUN: FileCheck %s --check-prefix=ZERO < %t.log
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %{native} %}

## 384 bytes fit the named __BOLT (152) and __BOLT_DATA (232) commands,
## but not the extra 80-byte island section header. Do not write an output.
# RUN: %{link} -headerpad 0x180 -o %t.none
# RUN: rm -f %t.instr
# RUN: cp %t.none %t.original
# RUN: %if bolt-runtime-darwin-arm64 %{ not %macho_bolt %t.none -instrument -o %t.instr 2>&1 | FileCheck %s --check-prefix=NONE %}
# RUN: cmp %t.original %t.none
# RUN: %python -c "import os, sys; sys.exit(os.path.lexists(sys.argv[1]))" %t.instr

## The header padding that these runs advise has room for all 25 branch
## islands.
# REDEFINE: %{input} = %t.all
# RUN: %{link} -headerpad 0x280 -o %{input}
# RUN: %{run-opt}
# RUN: FileCheck %s --check-prefix=ALL --implicit-check-not=entries: --implicit-check-not=headerpad < %t.log
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %{native} %}

# SIX: BOLT-INFO: entry redirects: 0 direct, 6 via branch islands, 19 not redirected{{$}}
# SIX-NEXT: BOLT-INFO: 19 entries: no room for a branch island{{$}}
# SIX-NEXT: BOLT-INFO: link the input with -Wl,-headerpad,0x280 to make room for all branch islands and the unwind table; branch reach is checked separately{{$}}
# ONE: BOLT-INFO: entry redirects: 0 direct, 1 via branch islands, 24 not redirected{{$}}
# ONE-NEXT: BOLT-INFO: 24 entries: no room for a branch island{{$}}
# ONE-NEXT: BOLT-INFO: link the input with -Wl,-headerpad,0x280 to make room for all branch islands and the unwind table; branch reach is checked separately{{$}}
# ZERO: BOLT-INFO: entry redirects: 0 direct, 0 via branch islands, 25 not redirected{{$}}
# ZERO-NEXT: BOLT-INFO: 25 entries: no branch island for new code without a section{{$}}
# WARNING: BOLT-WARNING: no entry was redirected: the output runs the code of the input; link the input with -Wl,-headerpad,0x280 to make room for all branch islands and the unwind table; branch reach is checked separately{{$}}
# ALL: BOLT-INFO: entry redirects: 0 direct, 25 via branch islands, 0 not redirected{{$}}
# NONE-DAG: BOLT-INFO: entry redirects: 0 direct, 0 via branch islands, 25 not redirected{{$}}
# NONE-DAG: no instrumented function is reachable

  .text
  .p2align 2
  .macro leaf
  .globl _cold\@
_cold\@:
  .cfi_startproc
  mov w0, #(\@ + 1)
  ret
  .cfi_endproc
  .endm
  .rept 24
  leaf
  .endr

  .globl _main
_main:
  .cfi_startproc
  mov w0, #0
  ret
  .cfi_endproc

  .zerofill __DATA,__bss,_far_gap,200*1024*1024,4
  .subsections_via_symbols
