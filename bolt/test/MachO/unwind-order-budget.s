## Check the order in which BOLT admits functions to an unwind table that has no
## room for all of them. Four leaves of each family have identical unwind
## information. A user order interleaves all eight families, and splits each
## leaf into two fragments. At this tight budget only the first leaf fits if
## equally hot functions are admitted in output order. All four from the first
## input family fit instead, without changing either their final fragment order
## or the unwind estimate.
# RUN: %clang %macho_cflags -c %s -o %t.o
# RUN: %macho_lld_nopad -headerpad 0xc0 %t.o -o %t.raw
# RUN: %python %S/Inputs/tighten-unwind.py %t.raw %t.exe 80
# RUN: %python -c "import sys; print('\n'.join('_main' if g == r == 0 else f'_f{g}_{r}' for r in range(4) for g in range(8)))" > %t.order
# DEFINE: %{rewrite} = %macho_bolt --no-threads --reorder-functions=user --function-order=%t.order --split-functions --split-eh --split-strategy=random2 --bolt-seed=7
# DEFINE: %{keep} = %{rewrite} --macho-reuse-unwind-entries=0
# RUN: %{keep} %t.exe -o %t.out | FileCheck %s
# RUN: llvm-nm -nm %t.out | FileCheck %s --check-prefix=FAMILY
# CHECK: the unwind table has room for the new code of 4 out of 32 functions that have unwind information.
# CHECK: entry redirects: 4 direct, 0 via branch islands, 0 not redirected
# FAMILY-DAG: (__BOLT,__text) {{.*}}_main{{$}}
# FAMILY-DAG: (__BOLT,__text) {{.*}}_f0_1{{$}}
# FAMILY-DAG: (__BOLT,__text) {{.*}}_f0_2{{$}}
# FAMILY-DAG: (__BOLT,__text) {{.*}}_f0_3{{$}}

## A single hot function takes priority over a larger but colder family.
# RUN: echo 'no_lbr cycles' > %t.fdata
# RUN: echo '1 _f7_3 0 1000' >> %t.fdata
# RUN: %{keep} %t.exe -lite=0 -data %t.fdata -o %t.hot | FileCheck %s --check-prefix=HOT
# RUN: llvm-nm -nm %t.hot | FileCheck %s --check-prefix=HOT-SYM
# HOT: entry redirects: 1 direct, 0 via branch islands, 0 not redirected
# HOT-SYM: (__BOLT,__text) {{.*}}_f7_3{{$}}

  .text
  .macro leaf name, frame
  .globl \name
\name:
  .cfi_startproc
  sub sp, sp, #\frame
  .cfi_def_cfa_offset \frame
  cbz w0, Lzero\@
  add w0, w0, #1
  b Lend\@
Lzero\@:
  add w0, w0, #2
Lend\@:
  add sp, sp, #\frame
  ret
  .cfi_endproc
  .endm
  leaf _main, 16
  leaf _f0_1, 16
  leaf _f0_2, 16
  leaf _f0_3, 16
  .macro family g, frame
  leaf _f\g\()_0, \frame
  leaf _f\g\()_1, \frame
  leaf _f\g\()_2, \frame
  leaf _f\g\()_3, \frame
  .endm
  family 1, 32
  family 2, 48
  family 3, 64
  family 4, 80
  family 5, 96
  family 6, 112
  family 7, 128
  .subsections_via_symbols
