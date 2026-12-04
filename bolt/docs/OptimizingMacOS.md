# Optimizing macOS Binaries with BOLT

## Introduction

BOLT can optimize arm64 programs for macOS. It reads a linked Mach-O file and
writes a new one whose code is laid out according to an execution profile, as
it does for ELF binaries on Linux.

Unlike on Linux, a linked Mach-O file does not keep enough relocations for
BOLT to update every reference to its code (there is no `--emit-relocs` step),
so the original code stays where it is. Instead:

- BOLT puts an optimized *copy* of a function into a new segment, `__BOLT`.
  Such a function is *moved*; a function without a copy is *skipped*.
- Every function keeps its address. Where it can, BOLT replaces the first
  instruction of a moved function with a branch that leads to its copy: the
  entry is *redirected*. Otherwise a call to that address runs the original
  code.
- Direct calls from one copy to another normally go straight to the copy. A
  call from a skipped function, from a dynamic library or through a pointer (a
  virtual call, `std::function`, a callback, an Objective-C message send)
  arrives at the original entry. If that entry is redirected, the call takes
  one extra branch, or three if the copy is too far away for one branch and
  BOLT redirects the entry through a *branch island*.

These branches cost time, and only a better layout earns it back, so give BOLT
a profile of a representative run.

:::{important}
Support for macOS is experimental. BOLT assumes things about a program that it
cannot check, so the output can be wrong: read
[What Your Program Must Not Do](#what-your-program-must-not-do) and test the
optimized program before you ship it. BOLT was tested on macOS 27 on Apple
silicon, on virtual Macs and on one laptop that enforces code signatures;
not with a Developer ID signature, the hardened runtime, notarization or a
debugger. Report problems in the
[LLVM issue tracker](https://github.com/llvm/llvm-project/issues).
:::

A Release build of Clang compiled C++ in about 17% less wall time after BOLT;
see [Optimizing Clang on macOS](#optimizing-clang-on-macos).

## What Is Supported

- Arm64 Mach-O files for macOS with one architecture (*thin* files):
  executables, dynamic libraries, and bundles (loadable `MH_BUNDLE` files such
  as plug-ins, not `.app` directories).
- Profiles from BOLT's own instrumentation (`--instrument`), for executables
  only; `perf2bolt` does not process Mach-O files. So there is no supported way
  yet to profile a library, and we do not recommend optimizing one without a
  profile.

Not supported:

- Universal files, which hold several architectures; see
  [Universal Files](#universal-files).
- arm64e files (arm64 with pointer authentication, as Apple's system uses it),
  and files for iOS and the other Apple platforms.
- x86-64 Mach-O files: an older rewriter (not covered here) handles them and
  does not sign its output.
- Systems that enforce branch target identification (BTI): an indirect call to
  a redirected entry fails there. The systems that we tested did not enforce
  BTI for arm64 processes.

## Building BOLT on a Mac

Get the sources as described in {doc}`GettingStarted`, and build with AArch64
among the targets:

```console
> cmake -G Ninja -S llvm-project/llvm -B build -DCMAKE_BUILD_TYPE=Release -DLLVM_ENABLE_PROJECTS="bolt" -DLLVM_TARGETS_TO_BUILD="AArch64"
> ninja -C build llvm-bolt merge-fdata
```

The tools are in `build/bin`; add it to your `PATH`. The build also makes the
runtime library for `--instrument`, `libbolt_rt_instr_osx.a`, in `build/lib`.
To install, add `-DCMAKE_INSTALL_PREFIX=<prefix>` to the `cmake` line and run
`ninja -C build install-bolt`.

## Quick Start

Save this program as `prog.c`:

```c
#include <stdio.h>
__attribute__((noinline)) int work(int x) { return x * 3 + 1; }
int main(int argc, char **argv) { int n = work(argc); if (n == 4) puts("ok"); return n != 4; }
```

Link it with *header padding*, free space after its load commands; see
[Header Padding](#header-padding).

```bash
$ clang prog.c -o prog -Wl,-headerpad,0x8000
$ ./prog
ok
```

Instrument the program:

```bash
$ llvm-bolt prog --instrument -o prog.instr --instrumentation-file=prog.fdata
```

```text
BOLT-INFO: Target architecture: aarch64
...
BOLT-INSTRUMENTER: Profile will be saved to file prog.fdata
...
BOLT-INFO: 2 out of 2 functions (100.0% of the code) were optimized
BOLT-INFO: entry redirects: 2 direct, 0 via branch islands, 0 not redirected
...
BOLT-WARNING: Mach-O instrumentation: profiles are written only when main returns: no atexit import or exit() stub is usable, so exit() itself will not write a final profile. --instrumentation-dump-function=<symbol> replaces a dedicated int(void) function with a profile dump
```

BOLT prints the same summary when it instruments and when it optimizes: "were
optimized" counts the moved functions. The warning says that this program
writes its profile only when `main` returns, which ours does; see
[Collecting the Profile](#collecting-the-profile) if yours ends differently.
Run the instrumented program. It writes `prog.fdata` into its working
directory.

```bash
$ ./prog.instr
ok
```

Optimize the original program with that profile:

```bash
$ llvm-bolt prog -o prog.bolt --data=prog.fdata --reorder-blocks=ext-tsp \
    --reorder-functions=cdsort --split-functions --split-eh
```

```text
...
BOLT-INFO: 2 out of 2 functions in the binary (100.0%) have non-empty execution profile
...
BOLT-INFO: 2 out of 2 functions (100.0% of the code) were optimized
BOLT-INFO: entry redirects: 2 direct, 0 via branch islands, 0 not redirected
```

```bash
$ ./prog.bolt
ok
```

The options `--split-all-cold` and `--dyno-stats` of {doc}`GettingStarted` are
accepted too, and `--icf` when you optimize, not when you instrument.

## What Your Program Must Not Do

BOLT runs copies of your code at other addresses, so a program that depends on
the addresses of its code can break. If a program breaks one of the rules below
and BOLT does not detect it, BOLT prints no warning about it, and the optimized
program can crash or compute wrong results. The rules apply to the whole linked
program, static libraries included. {doc}`MachOAssumptions` says for each rule
how to check your code and what to do.

1. **The program does not read its own code as data in a way that BOLT cannot
   see**, as a self-check does that computes a checksum over the text section
   at run time. A redirected function has a branch where its first instruction
   was. ({ref}`Rule 1 <macho-rule-1>`)
2. **It does not change its own code while it runs**, as a hooking library does
   that patches the first instructions of a function. The patch can overwrite
   the redirect, and direct calls to the copy bypass it.
   ({ref}`Rule 2 <macho-rule-2>`)
3. **It does not test a return address, or a code address that it computed,
   against an address or bounds from the original layout**, as in a check that
   a return address lies between two functions: a call from a copy returns into
   `__BOLT`. Function pointers still point to the original entry and compare as
   before. ({ref}`Rule 3 <macho-rule-3>`)
4. **It does not use the bounds of its text section, or of its `__TEXT`
   segment, as a test for its own code.** The copies are outside
   `section$start$__TEXT$__text` and `section$end$__TEXT$__text`. Reading the
   bounds for another purpose is fine. ({ref}`Rule 4 <macho-rule-4>`)

### Hand-Written Assembly and Custom Stacks

Ten more rules ({ref}`Rules 5 to 14 <macho-rules>`) concern the machine code
itself. The compiled programs that we tested worked after BOLT, which does not
prove that compiled code always keeps these rules; assembly is more likely to
break them. In the assembly that you link, look for a routine that changes
one of x19 to x28 and does not restore it, returns through a helper that it
calls, changes its return address, branches through a table, runs functions on
a stack that it allocated, keeps a value in x16 across a branch to another
routine or across a call, reads its own instructions as data, or keeps
constants among them. {ref}`macho-assembly` says for each of these whether it
breaks a rule and what to do. Keeping a function out is not always enough:
BOLT still reads it, and often the callers are the ones to keep out
({ref}`macho-keep-out`).

Small stacks of a program's own, like those of coroutines, also matter in
training, even without branch islands: in our tests the counting code needed
by default 144 writable bytes below the stack pointer at each counter that
runs, and 352 where it records the target of a call through a pointer. Give
such stacks that room, or keep the functions that run on them out in both
runs; otherwise do not instrument the program ({ref}`macho-instr-needs`).

### Keeping Functions Out

To keep a function out, name it with `--skip-funcs` when you instrument and
when you optimize: BOLT then does not move, redirect or instrument it (except
the dump function, if you name one; see
[Collecting the Profile](#collecting-the-profile)). The option takes regular
expressions that have to match a function's whole name: the symbol as `nm`
prints it, plus a suffix like `/1` if the symbol is local (`t` in `nm`). So
write `--skip-funcs='_work(/[0-9]+)?'`. BOLT does not warn about a pattern that
matches nothing; the summary of an instrumenting run counts the functions that
you kept out, as `are skipped: excluded`.

If you cannot judge the assembly of a library routine by routine, follow the
steps of {ref}`macho-library`. The first is to keep the whole library out,
with the three options that make BOLT most careful, in both runs:

```bash
$ nm libfoo.a | sed -n 's/^[0-9a-f]* [TtSs] //p' | sort -u \
    | sed 's/[][(){}.*+?^$|\\]/\\&/g; s|$|(/[0-9]+)?|' > skip.txt
$ llvm-bolt prog --instrument -o prog.instr --instrumentation-file=prog.fdata \
    --skip-funcs-file=skip.txt --macho-strict-jump-tables \
    --macho-reuse-unwind-entries=0 --macho-indirect-targets-read-x16=all
$ llvm-bolt prog -o prog.bolt --data=prog.fdata --reorder-blocks=ext-tsp \
    --reorder-functions=cdsort --split-functions --split-eh \
    --skip-funcs-file=skip.txt --macho-strict-jump-tables \
    --macho-reuse-unwind-entries=0 --macho-indirect-targets-read-x16=all
```

The list is an approximation: the linker can leave out, fold or rename
routines. Compare it with `nm prog`, and check with `-v=1` which functions
BOLT kept out. A name that also matches a local function elsewhere only costs
optimization. Then go on with the other steps.

## Optimizing Your Own Program

### Header Padding

BOLT needs free space between the load commands and the first section of the
file: for its own load commands, and often for a larger unwind table and for
branch islands. A default link usually leaves too little. Ask the linker for
more with `-Wl,-headerpad,<value>`; in a CMake build, with
`-DCMAKE_EXE_LINKER_FLAGS=-Wl,-headerpad,<value>`. `0x8000` (32 KiB) is a value
to start with for a few hundred functions; we linked Clang with `0x800000`
(8 MiB). The file grows by about the padding.

Too little padding shows in one of two ways:

- **BOLT rejects the file**, because not even its load commands fit:

  ```text
  BOLT-ERROR: 'Mach-O layout': no room for the load command of a new segment: 56 bytes are free, 72 are required. Link the input with -Wl,-headerpad,0x3b0 to make room for all functions.
  ```

  Link again with the value that BOLT prints, or with more. It is the total to
  pass to the linker, and an upper bound for this link. The new link is a
  different program, so BOLT can print a value again.

- **BOLT goes on with fewer functions.** It prints, for example, `the unwind
  table has room for the new code of N out of M functions`, with a value if
  more padding helps, and skips the rest as `no room in the unwind table`. When
  you instrument, BOLT normally stops instead; `--macho-instrument-partial`
  lets it go on, for a profile that lacks some functions or calls
  ({ref}`macho-instr-needs`).

A message can also name something that more padding cannot fix (`even then
...`); see {ref}`macho-even-then`.

### Unwind Tables

**If you compile C++ with `-fno-exceptions`, also pass `-funwind-tables`.**
BOLT cannot instrument a program that has no unwind table (the section
`__TEXT,__unwind_info`; `otool -l` lists the sections):

```text
llvm-bolt: 'prog': Mach-O instrumentation needs __TEXT,__unwind_info to describe the startup routine.
```

In our test, C++ that Apple clang built with `-fno-exceptions` had no such
table until we added `-funwind-tables`. The Rust equivalent is
`-Cforce-unwind-tables=yes`. A function without unwind information, like an
assembly routine without unwind directives, is moved by default only if it is
the entry point or BOLT finds a direct call or tail call to it
({ref}`macho-skipped`).

### Collecting the Profile

The instrumented program writes its profile when `main` returns. Where it can,
BOLT also arranges for the profile to be written at `exit`, and warns when you
instrument if it could not. A program that ends with `_Exit`, `abort` or a
signal, or by default with `_exit`, writes nothing then
({ref}`macho-profile-written`). There is no periodic writer on macOS: BOLT
rejects a nonzero `--instrumentation-sleep-time`.

For such a program, or one that never ends, add a *dump function*: an empty
function that you call where you want the profile written. Define it in a
source file of its own, outside link-time optimization, so that the compiler
cannot inline it:

```c
__attribute__((noinline)) int snapshot(void) { return 0; }
```

In C++, declare it `extern "C"`. Pass
`--instrumentation-dump-function=_snapshot` when you instrument. BOLT replaces
the function with code that writes the profile collected so far; the call
returns 0 on success. It must be a function of its own that the linker cannot
fold with another: BOLT replaces every function at its address. Every dump
replaces the file with all counts so far. Do not call the function in a signal
handler (the writer is not async-signal-safe) or in a `vfork` child before
`exec`.

Each run or process replaces the file. To train with several, pass
`--instrumentation-file-append-pid`, write into a new directory, and merge the
files:

```bash
$ mkdir prof
$ llvm-bolt prog --instrument -o prog.instr \
    --instrumentation-file="$PWD/prof/p" --instrumentation-file-append-pid
$ ./prog.instr          # as often as you like, with your own arguments
$ merge-fdata prof/p.*.fdata -o prog.fdata
```

The option only changes the file's name; do not merge a `fork` child's file
with its parent's. If your program needs entitlements, sign the instrumented
program with them before you train.

### Universal Files

BOLT processes one architecture at a time: take the arm64 part out, optimize
it, put the file together again, and sign the result (ad hoc here):

```bash
$ lipo prog -thin arm64 -output prog.arm64
$ lipo prog -thin x86_64 -output prog.x86_64
# ... instrument, run and optimize prog.arm64; the output is prog.arm64.bolt
$ lipo -create prog.arm64.bolt prog.x86_64 -output prog.opt
$ codesign -f -s - prog.opt
```

## Shipping an Optimized Program

We did not test a Developer ID signature, the hardened runtime or
notarization: test the program as you ship it. The steps of a release, in
order:

1. **Build and link**, with header padding and unwind tables, and without
   stripping: BOLT finds functions by their symbols.
2. **Run `dsymutil`** if you keep a dSYM. BOLT does not update debug
   information, so the dSYM describes the original code only.
3. **Run BOLT**, and keep the file that it writes: you need it to read crash
   reports.
4. **Strip**, if you strip. In our tests Apple's `strip` and `strip -x` kept
   the copies and removed their names.
5. **Sign**, with the identity, entitlements and hardened runtime that your
   program needs. BOLT signs its output only ad hoc and does not keep the
   signature of the input.

A tool that adds a load command, like `install_name_tool -add_rpath`, works
before BOLT, and after BOLT if enough header padding is left.

### Reading a Crash Report

A crash report for a stripped program has only addresses. In its `.ips` file,
find your program in the list of images; its `base` is the load address, in
decimal. Each frame names an image and an `imageOffset`; the address is that
image's base plus the offset. In our test, frames in copies were listed under
an image without a name whose base is 0. Give the load address and the
addresses to `atos`, with the file that BOLT wrote. For a program `trap2` that
we made crash in its function `work`:

```bash
$ atos -o trap2.bolt -l 0x1043c8000 0x1043d8080 0x1043d8020
work.cold.0 (in trap2.bolt) + 0
main (in trap2.bolt) + 32
```

Copies have no file and line; for a frame in original code, `atos` with the
dSYM of the input gives them. If `atos` only prints the addresses back, as on
a Mac that had first run the stripped file (it has the same UUID), there is
{ref}`another way <macho-the-output>`, with `nm`.

## Checking the Result

Run your tests with the output. Two checks of the file itself:

```bash
$ codesign --verify --strict --verbose=2 prog.bolt
$ dyld_info -validate_only prog.bolt
```

The first should say `valid on disk`, the second should print only
`prog.bolt [arm64]:`. Then read the summary at the end of BOLT's output, here
for Clang:

```text
BOLT-INFO: 24801 out of 243542 functions (21.9% of the code) were optimized
BOLT-INFO:   218515 functions (77.9% of the code) are skipped: not in the profile or excluded
...
BOLT-INFO: entry redirects: 24801 direct, 0 via branch islands, 0 not redirected
```

- The percentages are shares of the bytes of the original code, not of the
  running time.
- **`are skipped`** is printed once for each reason. `not in the profile or
  excluded` is expected: by default BOLT moves only functions that the profile
  has data for. In our tests BOLT did not move a function with a computed
  `goto`, like the loop of an interpreter: it skipped each one as `pointer in
  data to an address inside the function`. {ref}`macho-skipped` has every
  reason, with what you can do.
- **`entry redirects`** says how the original entries reach the copies: with
  one branch (`direct`), through a branch island, or not at all. If entries are
  `not redirected`, the lines that follow say why, and how much padding helps
  if any does.

Then measure: time the same workload with both programs, alternating them.

## When Something Goes Wrong

### BOLT Rejects the File

An error begins with `BOLT-ERROR:`, or with the name of the tool and of the
file concerned, as in `llvm-bolt: 'prog': ...`.

:::{list-table}
:header-rows: 1
:widths: 55 45

* - Message
  - What it means, and what to do
* - `no room for the load command of a new segment`, `not enough room for the
    __BOLT and __BOLT_DATA segment commands`, `no room for the section header of
    the new code`
  - The header padding is too small. Link again with the value in the message;
    see [Header Padding](#header-padding). The third message also offers
    `--macho-allow-sectionless`: prefer to link again, because `llvm-strip` and
    `llvm-objcopy` silently drop the copies from such an output.
* - `Mach-O instrumentation: ... functions with counters ...`
  - BOLT cannot instrument every function: there is too little room, or a pass
    such as `--icf` removed instrumented copies. Follow the advice at the end
    of the message; `--macho-instrument-partial` accepts an incomplete profile
    ({ref}`macho-instr-needs`).
* - `Mach-O instrumentation needs __TEXT,__unwind_info to describe the startup
    routine`
  - See [Unwind Tables](#unwind-tables).
* - `manual dump function '<name>': input symbol not found`
  - Give the name of the symbol as `nm` prints it; see
    [Collecting the Profile](#collecting-the-profile).
* - `library not found: <path>`
  - `--instrument` did not find the runtime library. `llvm-bolt` looks for it
    in the `lib` directory next to its own `bin`; you can also pass
    `--runtime-instrumentation-lib=<path>`.
* - `universal files are not supported. Extract the arm64 part with lipo -thin
    arm64, if the file has one`
  - See [Universal Files](#universal-files).
* - `Mach-O instrumentation requires an executable with LC_MAIN; dylibs and
    bundles are not supported`, `arm64e Mach-O files are not supported`, `only
    Mach-O files for macOS are supported`, `instrumentation of x86-64 Mach-O
    files is not supported`, `the code section <name> is in a segment that the
    program can write, ...`, `the segments of the image take more than 1.75 GiB
    of address space`
  - Not supported; see [What Is Supported](#what-is-supported).
    {ref}`macho-rejected-inputs` has the last two, and the other files that
    BOLT rejects.
* - `-<option> is not supported for Mach-O files`, `splitting functions into
    more than two fragments is not supported for Mach-O files`
  - Remove the option. BOLT rejects the options for what does not work on
    Mach-O: updating debug information, inlining, `--plt`, indirect-call
    promotion, reordering data, `--hugify`, `--use-old-text`, BAT, and the
    periodic and fork options of the instrumentation.
    {ref}`macho-rejected-options` has the complete list.
* - `profiles of Mach-O files cannot be aggregated` (from `perf2bolt`)
  - Sampled profiles are not supported. Use `--instrument`.
* - `BOLT-WARNING: no entry was redirected: the output runs the code of the
    input`
  - Not an error, but no copy is used: BOLT could not redirect any entry.
    Follow the advice after the message if there is one; otherwise use the
    original program.
:::

### There Is No Profile After the Run

First make sure that the instrumented program ran at all: BOLT signs it only ad
hoc, so it has none of your entitlements unless you sign it again. If it ran,
three things can have happened:

- **The file is somewhere else.** A relative name is relative to the working
  directory of the instrumented program: pass an absolute path. With
  `--instrumentation-file-append-pid` the name is `<file>.<pid>.fdata`.
- **The program could not write it.** It then prints `BOLT: could not publish
  instrumentation profile` on stderr. The directory has to exist and be
  writable.
- **The program never wrote one**, because of the way it ended; see
  [Collecting the Profile](#collecting-the-profile). To check, run it in a way
  that ends at once, with `--version` for example.

When you optimize, a missing file gives `llvm-bolt: 'prog.fdata': No such file
or directory.` An empty file gives `WARNING: empty profile data file` and then
`BOLT-ERROR: 'cannot pre-process profile': Input/output error.`: check that it
is the file that the run wrote, and that the run reached code with counters.

### The Instrumented or the Optimized Program Misbehaves

Test the instrumented program too. If either misbehaves, first keep the
assembly of your libraries out; see
[What Your Program Must Not Do](#what-your-program-must-not-do). Then narrow it
down, with everything else unchanged, your skip list included:

1. Add `--max-funcs=N`: BOLT then considers only the first N functions, in
   address order. Find, by halving, the smallest N with which the test fails.
   BOLT prints `BOLT-INFO: processing ending on <function>` for the Nth: your
   candidate.
2. Drop `--max-funcs` and keep the candidate out too, with `--skip-funcs` and
   its name as BOLT printed it (escape characters like `$`). If the test passes
   now, check the function against the rules. If it still fails, the candidate
   is not the cause, or not the only one: leave it out and search again.

This narrows the candidates; it does not prove which function is at fault. If
the function breaks no rule, report it as a possible bug in BOLT, with the
original file, the profile, the `llvm-bolt` commands and their output with
`-v=2`, the unstripped output, and the failing test.

## Optimizing Clang on macOS

This is the macOS counterpart of {doc}`OptimizingClang`. We build Clang with
header padding:

```bash
$ cmake -G Ninja -S llvm-project/llvm -B build-clang \
    -DCMAKE_BUILD_TYPE=Release -DLLVM_ENABLE_PROJECTS="clang" \
    -DLLVM_TARGETS_TO_BUILD="AArch64" \
    -DCMAKE_EXE_LINKER_FLAGS=-Wl,-headerpad,0x800000
$ ninja -C build-clang clang
```

We instrument it, compile 43 files of `llvm/lib/Support` with the instrumented
compiler, each like the one below, merge the profiles, and optimize:

```bash
$ mkdir prof
$ llvm-bolt build-clang/bin/clang --instrument -o clang.instr \
    --instrumentation-file="$PWD/prof/p" --instrumentation-file-append-pid
$ ./clang.instr -O2 -c -std=c++17 -fno-exceptions -fno-rtti \
    -isysroot "$(xcrun --show-sdk-path)" \
    -resource-dir build-clang/lib/clang/24 \
    -Illvm-project/llvm/include -Ibuild-clang/include \
    llvm-project/llvm/lib/Support/APFixedPoint.cpp -o APFixedPoint.o
$ merge-fdata prof/p.*.fdata -o train.fdata
$ llvm-bolt build-clang/bin/clang -o clang.bolt --data=train.fdata \
    --reorder-blocks=ext-tsp --reorder-functions=cdsort --split-functions \
    --split-eh
```

BOLT moved 24,801 of Clang's 243,542 functions, and the file grew from 166 MB
to 192 MB, because the original code stays. We did the same with a Clang built
with PGO and ThinLTO. Two timing sessions compared the wall time for 32 C++
files before and after BOLT:

| Clang build | Session of 2026-12-02 | Session of 2026-12-03 |
| ----------- | --------------------- | --------------------- |
| Release | 17.4% less (17.2% to 17.6%) | 16.7% less (16.4% to 17.3%) |
| Release, with PGO and ThinLTO | 1.3% less (0.9% to 2.4%) | 1.3% less (0.8% to 1.6%) |

Each number is one session's median, over 21 rounds, of the ratio of the two
compilers' total wall times for 32 files of `llvm/lib/Analysis`, with its 95%
bootstrap interval; for an identical copy of a compiler, that interval lay
within 0.61% of zero. The sessions ran on two virtual Macs (Apple M4 Pro,
macOS 27.0). For the Release build, each session's median lies outside the
other session's interval: an interval shows how much the rounds of one session
vary, not how much two sessions can differ. Other programs can gain more or
less, or get slower.
