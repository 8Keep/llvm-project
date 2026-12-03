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

## An instrumented program does not count the calls through an original
## entry that has no room for an island. llvm-bolt rejects such a file and
## writes no output; with --macho-instrument-partial it instruments the file
## and says what the profile lacks. Link the same input with the room that
## the error names: all 25 entries must then be covered.
# DEFINE: %{instr} = %macho_bolt -instrument --instrumentation-file=%t.i.fdata
# RUN: rm -f %t.isix.none
# RUN: %if bolt-runtime-darwin-arm64 %{ %{link} -headerpad 0x230 -o %t.isix && not %{instr} %t.isix -o %t.isix.none > %t.isix.stdout 2> %t.isix.stderr && FileCheck %s --check-prefix=IREJECTED < %t.isix.stderr && not ls %t.isix.none %}
# RUN: %if bolt-runtime-darwin-arm64 %{ %{instr} %t.isix --macho-instrument-partial -o %t.isix.out > %t.isix.log 2>&1 && FileCheck %s --check-prefix=IPART < %t.isix.log %}
# RUN: %if bolt-runtime-darwin-arm64 %{ %python %S/Inputs/headerpad-value.py %t.isix.stdout %t.isix.stderr %t.isix.log > %t.isix.pad %}
# RUN: %if bolt-runtime-darwin-arm64 %{ %{link} -headerpad %{readfile:%t.isix.pad} -o %t.iall && %{instr} %t.iall -o %t.iall.out > %t.iall.log 2>&1 && FileCheck %s --check-prefix=IFULL --implicit-check-not='incomplete Mach-O instrumentation profile' < %t.iall.log && %python %S/Inputs/headerpad-value.py --none %t.iall.log %}
# RUN: %if bolt-runtime-darwin-arm64 && system-darwin && host={{(aarch64|arm64)-.*}} %{ %python %S/Inputs/instrument-verify.py %t.isix.out %t.iall.out && %t.isix.out && %t.iall.out %}
# IREJECTED:     {{^}}BOLT-ERROR: Mach-O instrumentation: 19 out of 25 functions with counters cannot have their original entry redirected to the new code: calls through these entries would run the original code, which has no counters. The lines of the instrumentation pass above count the functions and the counters that it prepared. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions, or pass --macho-instrument-partial for a profile without the execution of that code{{$}}
# IREJECTED-NOT: BOLT-
# IPART:      entry redirects: 0 direct, 6 via branch islands, 19 not redirected
# IPART:      {{^}}BOLT-WARNING: incomplete Mach-O instrumentation profile: 25 out of 25 functions have counters. Calls through the original entries of 19 functions with counters run the original code, which has no counters: the entries cannot be redirected to the new code. An instrumented caller still counts such a call. Execution of code without counters is missing from the profile. The lines of the instrumentation pass above count the functions and the counters that it prepared. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions{{$}}
# IPART-NOT:  BOLT-
# IFULL: entry redirects: 0 direct, 25 via branch islands, 0 not redirected

## The header padding that BOLT advises has room for all 25 branch islands.
# RUN: %python %S/Inputs/headerpad-value.py %t.log %t.zero.err > %t.all.pad
# REDEFINE: %{input} = %t.all
# RUN: %{link} -headerpad %{readfile:%t.all.pad} -o %{input}
# RUN: %{run-opt}
# RUN: FileCheck %s --check-prefix=ALL --implicit-check-not=entries: --implicit-check-not=headerpad < %t.log
# RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %{native} %}

# SIX: BOLT-INFO: entry redirects: 0 direct, 6 via branch islands, 19 not redirected{{$}}
# SIX-NEXT: BOLT-INFO: 19 entries: no room for a branch island{{$}}
# SIX-NEXT: BOLT-INFO: link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions{{$}}
# ONE: BOLT-INFO: entry redirects: 0 direct, 1 via branch islands, 24 not redirected{{$}}
# ONE-NEXT: BOLT-INFO: 24 entries: no room for a branch island{{$}}
# ONE-NEXT: BOLT-INFO: link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions{{$}}
# ZERO: BOLT-INFO: entry redirects: 0 direct, 0 via branch islands, 25 not redirected{{$}}
# ZERO-NEXT: BOLT-INFO: 25 entries: no branch island for new code without a section{{$}}
# WARNING: BOLT-WARNING: no entry was redirected: the output runs the code of the input. Link the input with -Wl,-headerpad,0x{{[0-9a-f]+}} to make room for all functions{{$}}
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
