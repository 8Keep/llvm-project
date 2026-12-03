// Check that BOLT rejects the options that it does not support for a Mach-O
// file. A linked Mach-O image lacks complete relocation information: data stays
// where it is, the value of a pointer to a function is the address of its
// original code, the names of C functions have a prefix, and the unwind
// information of the input describes the frames. A pass that relies on
// something else gives a wrong program or does nothing, so the option that
// requests it is an error. The error names the option, and BOLT reports it
// before it touches the output file.

// RUN: %clang %macho_cflags -O2 -c %s -o %t.o
// RUN: %macho_lld %t.o -o %t.exe
// RUN: rm -f %t.out %t.yaml

// Calls through the PLT: the stubs of a Mach-O file are not PLT entries.
// RUN: not llvm-bolt %t.exe -o %t.out -plt=hot 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=plt
// RUN: not llvm-bolt %t.exe -o %t.out -plt=all 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=plt

// The promotion of indirect calls, in each spelling of the option.
// RUN: not llvm-bolt %t.exe -o %t.out --indirect-call-promotion=calls 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=indirect-call-promotion
// RUN: not llvm-bolt %t.exe -o %t.out --indirect-call-promotion=all 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=indirect-call-promotion
// RUN: not llvm-bolt %t.exe -o %t.out --indirect-call-promotion=jump-tables \
// RUN:   2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=indirect-call-promotion
// RUN: not llvm-bolt %t.exe -o %t.out --icp=calls 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=indirect-call-promotion

// Inlining: the unwind information cannot describe the frame of an inlined
// callee. With these options rejected, the inliner does nothing.
// RUN: not llvm-bolt %t.exe -o %t.out --inline-all 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=inline-all
// RUN: not llvm-bolt %t.exe -o %t.out --inline-small-functions 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=inline-small-functions
// RUN: not llvm-bolt %t.exe -o %t.out --force-inline=odd 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=force-inline

// Passes that recognize memcpy by its name.
// RUN: not llvm-bolt %t.exe -o %t.out --inline-memcpy 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=inline-memcpy
// RUN: not llvm-bolt %t.exe -o %t.out --memcpy1-spec=_main 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=memcpy1-spec

// Symbols that mark hot code and hot data, and the reordering of data.
// RUN: not llvm-bolt %t.exe -o %t.out --hot-text 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=hot-text
// RUN: not llvm-bolt %t.exe -o %t.out --hot-data 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=hot-data
// RUN: not llvm-bolt %t.exe -o %t.out --reorder-data=__DATA,__data 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=reorder-data
// RUN: not llvm-bolt %t.exe -o %t.out --reorder-data=.data 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=reorder-data

// Saving the profile in YAML.
// RUN: not llvm-bolt %t.exe -o %t.out -w %t.yaml 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=w
// RUN: not ls %t.yaml

// Changes of the frame.
// RUN: not llvm-bolt %t.exe -o %t.out --frame-opt=hot 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=frame-opt
// RUN: not llvm-bolt %t.exe -o %t.out --frame-opt=all 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=frame-opt

// Other options that are not supported for a Mach-O file.
// RUN: not llvm-bolt %t.exe -o %t.out --use-old-text 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=use-old-text
// RUN: not llvm-bolt %t.exe -o %t.out --strict 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=strict
// RUN: not llvm-bolt %t.exe -o %t.out --update-debug-sections 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=update-debug-sections

// The other options of the inliner, and options of passes and of steps that
// do not run for a Mach-O file. BOLT finds these options by their names.
// RUN: not llvm-bolt %t.exe -o %t.out --inline-ap 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=inline-ap
// RUN: not llvm-bolt %t.exe -o %t.out --skip-inline=odd 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=skip-inline
// RUN: not llvm-bolt %t.exe -o %t.out --inline-limit=1 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=inline-limit
// RUN: not llvm-bolt %t.exe -o %t.out --inline-max-iters=1 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=inline-max-iters
// RUN: not llvm-bolt %t.exe -o %t.out --inline-small-functions-bytes=4 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION \
// RUN:     -DOPTION=inline-small-functions-bytes
// RUN: not llvm-bolt %t.exe -o %t.out --inline-ignore-cfi 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=inline-ignore-cfi
// RUN: not llvm-bolt %t.exe -o %t.out --inline-ignore-leaf-cfi 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=inline-ignore-leaf-cfi
// RUN: not llvm-bolt %t.exe -o %t.out --trap-old-code 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=trap-old-code
// RUN: not llvm-bolt %t.exe -o %t.out --use-gnu-stack 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=use-gnu-stack
// RUN: not llvm-bolt %t.exe -o %t.out --enable-bat 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=enable-bat
// RUN: not llvm-bolt %t.exe -o %t.out --relax-with-clusters 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=relax-with-clusters
// RUN: not llvm-bolt %t.exe -o %t.out --compact-code-model 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=compact-code-model
// RUN: not llvm-bolt %t.exe -o %t.out --pad-funcs=odd:4 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=pad-funcs
// RUN: not llvm-bolt %t.exe -o %t.out --pad-funcs-before=odd:4 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=pad-funcs-before
// RUN: not llvm-bolt %t.exe -o %t.out --time-rewrite 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=time-rewrite
// RUN: not llvm-bolt %t.exe -o %t.out --dump-dot-func=odd 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=dump-dot-func
// Such an option is rejected also with a value that turns it off.
// RUN: not llvm-bolt %t.exe -o %t.out --inline-all=0 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=inline-all

// OPTION: BOLT-ERROR: -[[OPTION]] is not supported for Mach-O files

// An instruction is 4 bytes long, an alignment is a power of two, and the
// alignment of a function is a 16-bit number.
// RUN: not llvm-bolt %t.exe -o %t.out --align-functions=0 2>&1 \
// RUN:   | FileCheck %s --check-prefix=ALIGN
// RUN: not llvm-bolt %t.exe -o %t.out --align-functions=1 2>&1 \
// RUN:   | FileCheck %s --check-prefix=ALIGN
// RUN: not llvm-bolt %t.exe -o %t.out --align-functions=2 2>&1 \
// RUN:   | FileCheck %s --check-prefix=ALIGN
// RUN: not llvm-bolt %t.exe -o %t.out --align-functions=24 2>&1 \
// RUN:   | FileCheck %s --check-prefix=ALIGN
// RUN: not llvm-bolt %t.exe -o %t.out --align-functions=96 2>&1 \
// RUN:   | FileCheck %s --check-prefix=ALIGN
// RUN: not llvm-bolt %t.exe -o %t.out --align-functions=65536 2>&1 \
// RUN:   | FileCheck %s --check-prefix=ALIGN
// ALIGN: BOLT-ERROR: -align-functions has to be a power of two from 4 to 32768

// The alignment of a block is a 16-bit number as well, and the new code is
// aligned to a page at most.
// RUN: not llvm-bolt %t.exe -o %t.out --block-alignment=3 2>&1 \
// RUN:   | FileCheck %s --check-prefix=BLOCK
// RUN: not llvm-bolt %t.exe -o %t.out --block-alignment=65536 2>&1 \
// RUN:   | FileCheck %s --check-prefix=BLOCK
// BLOCK: BOLT-ERROR: -block-alignment has to be a power of two that is not greater than 32768
// RUN: not llvm-bolt %t.exe -o %t.out --align-text=3 2>&1 \
// RUN:   | FileCheck %s --check-prefix=TEXT
// RUN: not llvm-bolt %t.exe -o %t.out --align-text=32768 2>&1 \
// RUN:   | FileCheck %s --check-prefix=TEXT
// TEXT: BOLT-ERROR: -align-text has to be a power of two that is not greater than the page size

// A function has at most a hot and a cold fragment.
// RUN: not llvm-bolt %t.exe -o %t.out --split-functions \
// RUN:   --split-strategy=cdsplit 2>&1 | FileCheck %s --check-prefix=SPLIT
// RUN: not llvm-bolt %t.exe -o %t.out --split-functions \
// RUN:   --split-strategy=randomN 2>&1 | FileCheck %s --check-prefix=SPLIT
// RUN: not llvm-bolt %t.exe -o %t.out --split-functions \
// RUN:   --split-strategy=all 2>&1 | FileCheck %s --check-prefix=SPLIT
// SPLIT: BOLT-ERROR: splitting functions into more than two fragments is not supported for Mach-O files

// None of these runs creates the output file.
// RUN: not ls %t.out

// A file that has the name of the output stays as it is.
// RUN: echo keep > %t.keep
// RUN: not llvm-bolt %t.exe -o %t.keep --hot-text 2>&1 \
// RUN:   | FileCheck %s --check-prefix=OPTION -DOPTION=hot-text
// RUN: not llvm-bolt %t.exe -o %t.keep --align-functions=24 2>&1 \
// RUN:   | FileCheck %s --check-prefix=ALIGN
// RUN: FileCheck %s --check-prefix=KEEP --input-file=%t.keep
// KEEP: keep

// The values of the same options that BOLT supports are accepted.
// RUN: llvm-bolt %t.exe -o %t.a4 --align-functions=4 \
// RUN:   | FileCheck %s --check-prefix=ACCEPTED
// RUN: llvm-bolt %t.exe -o %t.a64 --align-functions=64 \
// RUN:   | FileCheck %s --check-prefix=ACCEPTED
// RUN: llvm-bolt %t.exe -o %t.split --reorder-blocks=reverse \
// RUN:   --split-functions --split-strategy=random2 --bolt-seed=1 \
// RUN:   | FileCheck %s --check-prefix=ACCEPTED
// RUN: llvm-bolt %t.exe -o %t.none --indirect-call-promotion=none \
// RUN:   --frame-opt=none --split-strategy=profile2 -plt=none \
// RUN:   | FileCheck %s --check-prefix=ACCEPTED
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.exe 3 && %t.a4 3 && %t.a64 3 %}
// RUN: %if system-darwin && host={{(aarch64|arm64)-.*}} %{ %t.split 3 && %t.none 3 %}

// ACCEPTED: BOLT-INFO: 3 out of 3 functions (100.0% of the code) were optimized

__attribute__((noinline)) int odd(int x) { return x * 3 + 1; }

__attribute__((noinline)) int even(int x) { return x / 2; }

int main(int argc, char **argv) {
  int x = argc + 25;
  int steps = 0;
  while (x != 1) {
    x = x & 1 ? odd(x) : even(x);
    ++steps;
  }
  return steps != 111;
}
