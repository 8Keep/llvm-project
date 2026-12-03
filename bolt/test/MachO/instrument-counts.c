// Check that an instrumented arm64 Mach-O executable writes its profile when
// main returns, even without a usable atexit import, and that the profile has
// the counts of the run. The program keeps one indirect call instruction: the
// back edge is taken 16 times, the call 17 times. The target of the call also
// uses the red zone of a Darwin leaf function.

// REQUIRES: bolt-runtime-darwin-arm64
// RUN: %clang %macho_cflags -O2 -fno-unroll-loops -c %s -o %t.o
// RUN: %clang %macho_cflags -c %S/Inputs/instrument-red-zone.s -o %t.rz.o
// RUN: %macho_lld_nopad -headerpad 0x100000 %t.o %t.rz.o -o %t.exe
// RUN: llvm-nm --undefined-only %t.exe | FileCheck %s --check-prefix=IMPORTS --implicit-check-not=atexit
// RUN: rm -f %t.fdata
// RUN: %macho_bolt %t.exe -instrument -o %t.instr --instrumentation-file=%t.fdata 2>&1 | FileCheck %s --check-prefix=FALLBACK
// RUN: llvm-objdump --macho --private-headers %t.instr | FileCheck %s --check-prefix=SEG --implicit-check-not='initprot rwx' --implicit-check-not='maxprot rwx'
// RUN: llvm-objdump -d --no-show-raw-insn %t.exe > %t.dis

// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ \
// RUN:   %t.exe > %t.orig && FileCheck %s --check-prefix=OUTPUT < %t.orig && \
// RUN:   %python %S/Inputs/instrument-verify.py %t.exe %t.instr && \
// RUN:   %t.instr > %t.out && diff %t.orig %t.out && \
// RUN:   %python %S/Inputs/instrument-counts.py %t.dis %t.fdata && \
// RUN:   llvm-bolt %t.exe -data %t.fdata -o %t.opt --reorder-blocks=ext-tsp --reorder-functions=cdsort --split-functions --print-cfg --print-only=_red_leaf > %t.log && \
// RUN:   FileCheck %s --check-prefix=PROFILE < %t.log && \
// RUN:   %python %S/Inputs/instrument-verify.py %t.opt && %t.opt > %t.opt.out && diff %t.orig %t.opt.out %}

// IMPORTS: {{^}}_printf{{$}}
// FALLBACK: {{[Ff]all.?back|[Rr]eturn.*main|main.*return}}
// SEG:      segname __BOLT{{$}}
// SEG:      maxprot r-x
// SEG-NEXT: initprot r-x
// SEG:      segname __BOLT_DATA{{$}}
// SEG:      maxprot rw-
// SEG-NEXT: initprot rw-
// OUTPUT: checksum=38216
// PROFILE: Binary Function "_red_leaf" after building cfg
// PROFILE: Exec Count : 17{{$}}
// PROFILE: Profile Acc : 100.0%

int printf(const char *, ...);
int red_leaf(int, int, double);
int (*volatile target)(int, int, double) = red_leaf;

__attribute__((noinline)) int run_loop(int n) {
  int sum = 0;
  for (int i = 0; i < n; ++i)
    sum += target(222, 2018 + i, 7.0);
  return sum;
}

int main(int argc, char **argv) {
  int sum = run_loop(17);
  printf("checksum=%d\n", sum);
  return sum != 38216 || argc != 1 || !argv[0];
}
