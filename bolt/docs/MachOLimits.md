# Mach-O Rewriting: Limits

This page says why BOLT skips a function of an arm64 Mach-O program, why it
rejects a file or an option, and what its messages about header padding and
instrumentation mean. {doc}`OptimizingMacOS` is the guide.
{doc}`MachOAssumptions` has the rules that a program has to keep, and the terms
that this page uses. {doc}`MachODesign` explains how the rewriter works.

(macho-skipped)=
## Functions That BOLT Skips

BOLT moves a function unless it finds a reason to skip it. The rules of
{doc}`MachOAssumptions` say what BOLT takes for granted when it does. BOLT
prints the reasons in its summary:

```text
BOLT-INFO: N out of M functions (P% of the code) were optimized
BOLT-INFO:   N functions (P% of the code) are skipped: <reason>
BOLT-INFO: entry redirects: N direct, N via branch islands, N not redirected
```

- The first line counts the moved functions. `P` is the share of their original
  code in the original code of all functions, not a share of the execution time.
  An instrumenting run prints the same line, whether the copies have counters or
  not. The lines that start with `BOLT-INSTRUMENTER` count the functions and
  counters that the instrumentation pass prepared, before a later step can
  remove a function.
- The second line appears once for each reason. A function that a later pass
  removes from the output has no reason; BOLT counts these in a line
  `N functions are skipped: not emitted by a pass`.
- The third line says how the original code of the moved functions reaches their
  copies. It does not count a dump function or the import stubs that an
  instrumenting run redirects. A call that arrives at the original code of a
  function that is not redirected runs the original code.
- With `-v=2`, BOLT also prints `BOLT-INFO: <function> is skipped: <reason>` for
  each function that it skips for one of these reasons.

The table lists the reasons and what you can do. "No option" in its last column
means that no option of BOLT makes the function eligible; a change to the source
or to the link still can.

| Reason that BOLT prints | What it means | What you can do |
| ----------------------- | ------------- | --------------- |
| `excluded` | an option of yours leaves the function out: `--skip-funcs`, `--funcs`, `--max-funcs` and their variants | change the option |
| `not in the profile or excluded` | the profile has no data for the function, or an option of yours leaves it out | `--lite=0` makes functions without profile data eligible; it does not override the other options |
| `replaced by the requested profile dump function` | the function is the dump function | nothing to do: you named it |
| `code outside the __TEXT segment` | BOLT moves only code of `__TEXT` | no option |
| `pointer in data to an address inside the function` | the data of the program has a pointer to an address inside the function, so BOLT leaves the function as it is | no option |
| `a load of its first instruction`, `no unwind information and a load of its bytes` | BOLT found code that can read the function as data | see {ref}`Rule 1 <macho-rule-1>` |
| `data in code` | the linker recorded data among the instructions of the function | keep the data in a data section |
| `code or data with the address of the end of its section` | the program has the address of the end of the section of the function | see {ref}`Rule 4 <macho-rule-4>` |
| `no unwind information` | the function has no unwind information, and you passed `--macho-no-unwind-functions=none` | compile with unwind tables, or change the option |
| `no unwind information and no call to it` | the function has no unwind information, and BOLT found no call to it | compile with unwind tables, or see `--macho-no-unwind-functions` below |
| `no unwind information and no symbol`, `no unwind information and bytes that are not instructions` | the function has no unwind information, and it has no symbol or its bytes do not look like instructions | compile with unwind tables, and keep the symbols; no value of `--macho-no-unwind-functions` helps |
| `DWARF unwind information that has no compact encoding`, `DWARF unwind information without an entry of the unwind table`, `unwind information of another function`, `unsupported unwind information`, `several unwind entries` | BOLT cannot give the copy unwind information | no option; {ref}`Unwind Information <macho-design-unwind>` has the case of signed return addresses |
| `no room in the unwind table` | the unwind table has no room for the entry that the copy needs | link with more header padding, unless BOLT says that the table gets none of it (see [Header Padding](#macho-padding)) |
| `unsupported exception table`, `exception table for an unknown personality routine` | BOLT cannot rewrite the exception table of the function | no option |
| `too many personality routines` | the unwind table can name three personality routines, and the function would need a fourth | no option |
| `no instructions`, `unsupported instruction`, `cannot be disassembled`, `no instruction that ends the function`, `branch to an address without code`, `branch to the padding that follows it`, `internal call to a non-entry address in the same function`, `unsupported control flow`, `debugger trap (brk #0xf000)` | BOLT cannot rebuild the function from its instructions; `unsupported instruction` is given for `bc.cond` and for the branches that compare two registers or a register and a number, and for no other instruction | no option; for a branch to code in a section that is not declared as code, see [Code in Sections That Are Not Declared as Code](#macho-sections) |
| `a pac-ret+pc instruction or a pacm hint` | the function has an instruction that signs or checks a return address with the address of an instruction, or a `pacm` hint | for compiled code, compile without `+pc` |
| `PC-relative load of a variable`, `PC-relative load of a constant in a large function`, `PC-relative load with the zero register as destination`, `PC-relative address with the zero register as destination` | BOLT cannot emit a PC-relative instruction of the function for the copy | no option; see "PC-relative loads" below |
| `jump table that could not be analyzed` | BOLT cannot work out a jump table of the function | see {ref}`A Branch Through a Table <macho-table-branch>` |
| `branch to code that can read x16, which a long-jump stub changes`, `a caller can read x16 after the call, and a long-jump stub changes x16` | a far branch of the copy could change a value in x16 that other code reads | see {ref}`Rule 14 <macho-rule-14>` |

More about some of the reasons:

- **Where BOLT finds functions.** BOLT finds functions in the regular sections
  that are declared as code (`pure_instructions`), from the symbol table, the
  function starts (`LC_FUNCTION_STARTS`) and the unwind table. Keep the symbol
  table: BOLT accepts a stripped program, but it may move fewer of its
  functions. BOLT moves only code of the `__TEXT` segment: it skips the
  functions in code sections of other segments. The functions that call them can
  still be moved.
- **Compact unwind information.** The *compact form* of unwind information is an
  entry of the unwind table that describes the frame of a function in 32 bits;
  where it cannot describe a frame, the entry refers to DWARF unwind
  information. A function is eligible if its unwind information has the compact
  form, or if BOLT can convert it to that form. BOLT skips a function whose
  DWARF unwind information has no compact form; many Swift `async` functions are
  of this kind.
- **No unwind information.** `--macho-no-unwind-functions` decides. With
  `called`, the default, such a function is eligible in two cases: it is the
  entry point of the program, or BOLT finds a direct call or tail call to its
  start in code that it knows to be code. Code counts as known if it can be
  reached from the first instruction of a function that BOLT had not skipped
  when it examined the calls; the rule applies transitively. A later reason can
  still skip that caller. BOLT skips every other function without unwind
  information, like one that the program reaches only through pointers. With
  `none`, BOLT skips every function without unwind information. With `all`, BOLT
  does not require such a call; it still requires a symbol, bytes that look like
  instructions and no load of these bytes, and the other reasons still apply.
  The option asserts that the symbols in the code sections name functions, and
  not data that the program reads.
- **Compilers and unwind information.** Code can lack unwind information: in the
  tests, Rust code built with `-Cpanic=abort` and C++ code that Apple clang 21
  compiled with `-fno-exceptions` did. `-Cforce-unwind-tables=yes` for Rust and
  `-funwind-tables` for C++ can give such code unwind information, which makes a
  function eligible if the compact form can describe its frame. `-v=2` shows the
  reason for each function that BOLT skips for one of the reasons above.
- **Exception tables.** BOLT knows four personality routines by name:
  `___gxx_personality_v0`, `___objc_personality_v0`, `___gcc_personality_v0` and
  `_rust_eh_personality`. The unwind table can name three personality routines;
  BOLT skips a function whose routine would be a fourth.
- **PC-relative loads.** BOLT detects a PC-relative load, such as
  `ldr x9, Lconst`. A load into a general-purpose register is no reason to skip
  a function: the copy forms the address of the same bytes and loads them from
  there. A load into another register, such as `ldr d1, Lconst`, needs a copy of
  the bytes next to the new code. For such a load, BOLT skips the function
  unless all the bytes are in the file, in a section that the program cannot
  write (`PC-relative load of a variable`), and it skips the function if its
  original code is 256 KiB or larger
  (`PC-relative load of a constant in a large function`). Whether the program
  can write a section is decided by the maximum protection of its segment, which
  is what the program may give the segment later, as well as by the protection
  that the segment is loaded with. BOLT also skips a function for a load, an
  `adr` or an `adrp` whose destination is the zero register. A PC-relative
  prefetch (`prfm` with a label), which only hand-written assembly has, is no
  reason to skip a function. BOLT moves the function unless another reason
  applies, and if the copy is more than 1 MiB from the address that the prefetch
  names, the run fails with `BOLT-ERROR: JITLink failed:` and a relocation that
  is `out of range of LDRLiteral19 fixup`, with exit status 1 and without an
  output file. The copies are placed after the code and the data of the program,
  so this is the usual case in a program of more than 1 MiB. The message does
  not name the function; keep it out with `--skip-funcs`.
- **Constants after the code of a routine.** BOLT treats the bytes from the
  start of a function to the start of the next one as its instructions, apart
  from `nop`s and zeros at the end. So it reads constants that a hand-written
  routine keeps after its code as instructions, and what it does with the
  routine depends on their values. In the tests, BOLT moved one such routine and
  skipped others, with `cannot be disassembled` or
  `PC-relative load of a variable`. In a test with constants that the source
  marks as data (`.data_region` in assembly), the reason was `data in code`. The
  mark does not guarantee that reason: without unwind information, the same
  routine was skipped for a load of its bytes. In each case the original code
  and its constants stay where they are.
- **Control flow.** One common cause of `unsupported control flow` in compiled
  code is a tail call through a pointer in a basic block that does not itself
  restore the link register: a path without a frame reaches a tail call that it
  shares with a path that has one. This is a rule of BOLT's AArch64 support, not
  of the Mach-O rewriter. In hand-written code, a cause is a branch through a
  register that BOLT treats neither as a branch through a jump table nor as a
  tail call ({ref}`A Branch Through a Table <macho-table-branch>`).

Other lines that concern the result:

- `the unwind table has room for the new code of N out of M functions that have unwind information`
  is printed before the code is emitted; the summary has the final counts.
- `BOLT-WARNING: no functions were emitted: the output runs the code of the input`.
- `BOLT-WARNING: no entry was redirected: the output runs the code of the input`:
  BOLT redirected no moved function.
- BOLT prints a paragraph about `--macho-no-unwind-functions` if the functions
  that it skipped for `no unwind information and no call to it` have 1% of the
  code or more.

(macho-sections)=
## Code in Sections That Are Not Declared as Code

A linked program can have code in two kinds of section that are not declared as
code.

**A section with the attribute `S_ATTR_SOME_INSTRUCTIONS`.** An assembler gives
this attribute to a section with instructions that the source does not declare
as code. BOLT leaves the code of such a section unchanged. BOLT skips the
functions that branch to that code or call it directly
(`branch to an address without code`).

Code *belongs to no function* if BOLT finds no function at its address: for
example the code before the first function of a section, or the code of a code
section of a type other than the regular one, like a coalesced section. In the
instructions of such a section, and in code that belongs to no function, BOLT
looks for three things only; it misses anything else that this code does with
the functions that BOLT moves, such as other loads of their bytes
({ref}`Rule 1 <macho-rule-1>`). The three things are:

- a way into the code of a function after its start, which keeps BOLT from
  reusing the entry of the unwind table of that function, and from confirming
  another jump table with the jump table of that function;
- a load among the instructions that BOLT reads at the target of a branch
  ({ref}`Rule 1 <macho-rule-1>`);
- a direct call that such code makes, if the code is in a section that is
  declared as code, for {ref}`Rule 14 <macho-rule-14>`.

**A section without an attribute.** A source can place code in a section by the
name of the section alone: `__attribute__((section("__TEXT,__name")))` in C, and
the section attributes of Rust and Swift with the same string. In the tests,
Apple's ld (Xcode 27.1) gave such a section no attribute. LLD 24 gave it the
attributes of the first input that has the section: `S_ATTR_SOME_INSTRUCTIONS`
if that input has instructions there, none if it has only data.

BOLT finds no functions in a section of either kind, and it does not read the
code of a section that has no attribute. BOLT leaves the code unchanged and
skips the functions that call it or branch to it directly
(`branch to an address without code`). BOLT does not see a read of code that the
code of a section without an attribute makes (Rule 1).

To make such code eligible, give it a section of its own, without data, and
declare the section as code:
`__attribute__((section("__TEXT,__name,regular,pure_instructions")))`, and the
same string in Rust and Swift.

(macho-rejected-inputs)=
## Rejected Inputs

- **Other kinds of file.** BOLT rejects an arm64e file. BOLT rejects a universal
  file; extract the arm64 part first:
  `lipo prog -thin arm64 -output prog.arm64`. BOLT rejects a file for a platform
  other than macOS, such as iOS. For x86-64 Mach-O files, BOLT only has an older
  rewriter, which changes code in place and rejects `--instrument`; this page is
  not about it. That rewriter does not sign its output: sign a file that it
  changed before you run it.
- **Size.** BOLT rejects a file in which `__LINKEDIT` starts more than 1.75 GiB
  after the start of `__TEXT`. Header padding counts for that distance. BOLT
  says so when it prints a value for the header padding that can make the
  program that large.
- **Writable code.** See {ref}`Rule 2 <macho-rule-2>`.
- **The import format with 64-bit addends.** BOLT rejects a file whose chained
  fixups use the import format `DYLD_CHAINED_IMPORT_ADDEND64`. LLVM's reader of
  chained fixups can return wrong names for imports in this format.
  {ref}`Limits That Are Decisions of the Design <macho-design-limits>` says when
  a linker chooses this format.
- **Tables of other runtimes.** BOLT rejects a file in which it finds Go tables,
  LLVM stack maps or OCaml frame tables. BOLT recognizes Go tables and stack
  maps by the names of their sections (`__gopclntab`, `__go_buildinfo`,
  `__llvm_stackmaps`). BOLT recognizes OCaml frame tables by the symbol
  `_caml_frametable`, so it does not recognize them in a program that is
  stripped of that symbol.
- **Unwind information.** BOLT rejects a file whose unwind table does not cover
  code that has DWARF unwind information. A program that LLD links can have such
  code in its last function. BOLT rejects a file whose DWARF unwind information
  it cannot read; the error starts with `cannot read __eh_frame`. In a program
  that has DWARF unwind information and no unwind table (Apple's ld has the
  option `-no_compact_unwind` for such a program), BOLT skips the functions with
  DWARF unwind information.
- **The entry point.** BOLT rejects an executable whose entry point is not in
  `__TEXT`.

(macho-rejected-options)=
## Rejected Options

BOLT rejects the options below for an arm64 Mach-O file, in addition to what its
general checks of the command line reject. For most of them the error is
`BOLT-ERROR: -<name> is not supported for Mach-O files`, with the name of the
option. BOLT reports one rejected option, the first in the order of its checks,
not all of them.

- **Options that need relocations, or that are not safe without them.**
  `--use-old-text`, `--hugify`, `--update-debug-sections` and `--reorder-data`.
- **Splitting into more than two fragments.** `--split-strategy` accepts
  `profile2` and `random2`. For another strategy the error is
  `splitting functions into more than two fragments is not supported for Mach-O files`.
- **Other options, with a value that enables them.** `--strict`, `--hot-text`,
  `--hot-data`, `--inline-memcpy`, `--memcpy1-spec`, `-w` (save the profile to a
  file), `--indirect-call-promotion`, `--frame-opt` and `--plt`. BOLT accepts
  `none` for the last three.
- **Inlining.** BOLT rejects every option of the inliner, also one that turns
  something off: `--inline-all`, `--inline-small-functions`, `--inline-ap`,
  `--force-inline`, `--skip-inline`, `--inline-limit`, `--inline-max-iters`,
  `--inline-small-functions-bytes`, `--inline-ignore-cfi` and
  `--inline-ignore-leaf-cfi`. If the inliner would run for another reason, the
  error is `inlining is not supported for Mach-O files`.
- **Options of passes that do not run for a Mach-O file, with any value.**
  `--trap-old-code`, `--use-gnu-stack`, `--enable-bat`, `--relax-with-clusters`,
  `--compact-code-model`, `--pad-funcs`, `--pad-funcs-before`, `--time-rewrite`
  and `--dump-dot-func`.
- **Alignment.** BOLT rejects a value that is out of range:
  `-align-functions has to be a power of two from 4 to 32768`;
  `-block-alignment has to be a power of two that is not greater than 32768`;
  `-align-text has to be a power of two that is not greater than the page size`.
- **Options of the instrumentation.** `--instrumentation-sleep-time`,
  `--instrumentation-wait-forks`, `--instrumentation-no-counters-clear` and
  `--instrumentation-binpath`, with a value that enables them: the runtime
  library for Mach-O has no periodic writer.
- **Options that need `--instrument`.**
  `--macho-instrument-partial requires --instrument`;
  `--macho-instrument-posix-exit requires --instrument`;
  `--instrumentation-dump-function requires --instrument and a nonempty input symbol`.
- **`--macho-allow-sectionless` with `--instrument`.** The error starts with
  `--macho-allow-sectionless is not supported with --instrument`: an
  instrumented program needs section headers for its new segments.
- **Profiles from `perf`.** llvm-bolt rejects `-p`
  (`-p is not supported for Mach-O files`), and `perf2bolt` rejects a Mach-O
  file (`profiles of Mach-O files cannot be aggregated`).
- **The JSON report of a run.** llvm-bolt rejects `--report-json`
  (`--report-json is not supported for Mach-O files`): BOLT writes that report
  for ELF files only.
- **The Mach-O options for another input.** The options of the section
  [Options](#macho-options) are for arm64 Mach-O files. llvm-bolt rejects each
  of them for any other input.

(macho-padding)=
## Header Padding

BOLT puts into the header padding the new load commands, the unwind table of the
copies if that table fits nowhere else, and, in a large program, the branch
islands. BOLT needs the padding in two tiers:

1. **The new load commands.** If they do not fit, BOLT rejects the file. No
   option waives the commands of the new segments. A run that emits no copy can
   add no segment, but it does not always pass without the room: in a test, BOLT
   rejected a file without the room although no function of the file would get a
   copy.
2. **The unwind table and the branch islands.** If the load commands fit and the
   rest does not, an optimizing run normally moves or redirects fewer functions;
   the summary shows how many. An instrumenting run rejects the file if that
   concerns a function with counters, unless `--macho-instrument-partial` is
   given.

A default link leaves little header padding: 32 to 56 bytes in the links of the
tests, with Apple's ld (Xcode 27.1) and with LLD 24. With so little, BOLT
rejects the file: the load command of the new segment does not fit, or the
section header of the copies does not. If only the section header does not fit,
`--macho-allow-sectionless` lets an optimizing run emit the copies without a
section. The option has no effect on a program that has room for the section
header. `-Wl,-headerpad_max_install_names`, which CMake passes when it links C
and C++ programs, left about 1 KiB for each library that the program loads in
the tests. That is room for the section header. `-Wl,-headerpad,0x8000` is a
value to start with for a program of a few hundred functions.

When padding is missing and more of it would help, BOLT prints
`Link the input with -Wl,-headerpad,<value> to make room for all functions`. If
no function would get a copy either way, the message says
`to make room for the new load commands` instead.

- The value is the padding to link with, not the number of bytes that are
  missing. It is the same in every message of a run.
- If BOLT prints a value, link the program with it and run BOLT again.
- The value is an upper bound for this program; a smaller value can be enough.
  BOLT allows 8 bytes for each entry of the unwind table and, if a branch may
  not reach the end of the copies from the lowest entry, a branch island for
  every entry and the room that the islands keep free. `-v=2` prints these
  bounds.
- The program that is linked with the value is a different program: other
  functions can be eligible in it, and the room after its sections can differ.
  So BOLT can print a value again for the new program.

(macho-even-then)=
### What More Padding Cannot Fix

The same message says what more padding cannot fix. Each case starts with
`even then` or names a number of entries. An "entry" in these messages is the
first instruction of a function that BOLT would redirect, or of a dump function
or an import stub that an instrumenting run redirects. A *landing* is the second
half of a branch island: a few instructions near the copies, to which the island
branches and which branch to the copy.

| Words of the message | What it means |
| -------------------- | ------------- |
| `even then the unwind table gets none of it: it has to keep its address` | BOLT cannot move the unwind table (see below) |
| `even then no entry gets a branch island` | the program has no unwind table, no section number is left for the section of the islands, or BOLT can plan no layout with that section; BOLT names the reason |
| `entries can still be out of reach of the branch islands` | in the program that is linked with the value, these entries can be more than 128 MiB after the load commands |
| `entries still have no landing in reach of their new code or of the branch islands` | BOLT finds no place for a landing that the island reaches and that reaches the copy |
| `entries can still lack a landing` | the places for landings can be too few |
| `the segments of the image can then take more address space than llvm-bolt accepts` | with the value, `__LINKEDIT` can start more than 1.75 GiB after `__TEXT` (see [Rejected Inputs](#macho-rejected-inputs)); a smaller value can be enough |
| `even then the new code gets no section: the image has no section ordinal left for it` | a program can have 255 sections; `--macho-allow-sectionless` lets an optimizing run emit the copies without a section |
| `even then the functions whose instrumented copies a later pass removed get no new code` | a pass such as `--icf` removed functions that had counters; run without that pass, or see [What an Instrumenting Run Needs](#macho-instr-needs) |
| `even then no function of the input gets new code` | BOLT found no function to move |

BOLT cannot move the unwind table if the data of the program has a pointer to
its address, which is also the end of the constants before it. Such a table has
only its own room and the free room that the link left after it, so more header
padding alone does not help.

BOLT prints a value only where padding is missing: the layout with the unwind
table and with a branch island for every entry does not fit, or an entry found
every branch island in use. For a program that has the padding, BOLT can print a
reason alone, without a value: an entry that is only out of reach of the branch
islands gets none. [Large Programs](#macho-large) explains the reasons that
concern branch islands.

### Reuse of Unwind Entries

Without header padding, the new unwind table has only the room of the old table,
the room that the linker left free after it, and free room after the last
section of `__TEXT`. If the table has no room for an entry for every copy, BOLT
can make room in the table itself: the new table leaves out the entries of
original code that BOLT expects not to run. BOLT then prints
`the plan of the unwind table reuses the table entries of N moved functions: BOLT expects their original code not to run`.
{ref}`Rule 13 <macho-rule-13>` says what follows if the expectation is wrong.
BOLT does not reuse entries in these cases:

- `--hot-functions-at-end`, `--align-blocks` or `--preserve-blocks-alignment` is
  in effect; BOLT prints
  `the unwind table keeps the entries of moved functions`.
- The program has no function starts (`-no_function_starts`), or it has
  exception tables that BOLT cannot read or that are not in the encodings that
  compilers use.
- `--macho-reuse-unwind-entries=0` is given; BOLT then keeps all entries of the
  input and may move fewer functions.

If the copies turn out larger than BOLT planned the unwind table for, original
code whose entry BOLT wanted to reuse can stay in use. If the table then has no
room for the entries of that code, BOLT rejects the file with
`the new code is larger than the bound that the unwind table was planned with`
and says how to link it, or to pass `--macho-reuse-unwind-entries=0`.

A copy that ends in a call to a function that does not return gets a branch
after that call, to the code that follows the function in the input. If BOLT
reused the entry of the code there, that code has no unwind information; the
branch is reached only if the call returns.

(macho-large)=
## Large Programs

In a large program, a copy can be far from the code that leads to it.

- **Split functions.** More than 128 MiB of copies with split functions can fail
  with `Unable to relax non-call branch beyond 128MiB`.
- **Branch islands.** A function whose copy is far needs a branch island in the
  header padding. A function that is more than 128 MiB after the load commands
  can be too far from the islands as well. BOLT counts such functions in the
  message that gives the padding for the islands. An optimizing run leaves these
  functions without a redirect and counts them as `not redirected`; an
  instrumenting run needs `--macho-instrument-partial` if one of them has
  counters.
- **Other room.** In a program with a section that is aligned to more than a
  page, room before that section could bring a function into reach of an island.
  BOLT does not search for it.
- **Programs without branch islands.** A program gets no branch islands if it
  has no unwind table, if its copies have no section
  (`--macho-allow-sectionless`), or if no section number is left for the section
  of the islands: a program can have 255 sections, and an instrumented output
  gets three or more new ones, and one more for the islands. BOLT then redirects
  the functions that a direct branch reaches. A program also gets no branch
  islands if the unwind table has no room for the entries that describe them:
  BOLT prints
  `no room in the unwind table for the entries of the branch islands` for the
  entries that need an island. An instrumenting run needs more of the table than
  an optimizing run does, for the code that calls the runtime, and can print
  this reason for a program that an optimizing run gives branch islands. The
  unwind table needs room then, and not only the islands: link the program with
  the value that BOLT prints, which allows for both ([Header
  Padding](#macho-padding)). [What More Padding Cannot Fix](#macho-even-then)
  describes a table that has to keep its address.
- **The register x16.** See {ref}`Rule 14 <macho-rule-14>`.
- **Identical code folding.** `--icf` was slow on some large programs that LLD
  linked.

(macho-instrumentation)=
## Instrumentation

BOLT can instrument executables only. The executable has to have the entry point
command `LC_MAIN` and an unwind table. The instrumented program writes the
profile when it ends, or when it asks for it; the runtime library has no
periodic writer.

(macho-instr-needs)=
### What an Instrumenting Run Needs

An instrumenting run needs a copy and a redirected entry for every function that
has counters, and the header padding that these take. A function *has counters*
if the instrumentation pass added counters, or the recording of the targets of
indirect calls, to its copy. An instrumenting run stops, and says how many
functions would have counters, in three cases:

- a function with counters has no room for its copy;
- the entry of a function with counters cannot be redirected;
- a later pass removes a function from the output after it got its counters, as
  identical code folding (`--icf`) does with the functions that it folds.

That no function gets counters does not by itself make BOLT reject a run, as in
a run with `--instrument-hot-only` and no profile, and it does not guarantee
success: BOLT rejects a program in which no function is eligible for a copy
(`no eligible functions for Mach-O instrumentation`).
`--macho-instrument-partial` instruments a program with one of the three cases
anyway. llvm-bolt then says at the end of the run what the profile lacks. A run
that optimizes with that profile has at most call counts, from callers that have
counters, for code without counters. Even with the option, BOLT rejects a file
without room for the load commands of the two new segments, a program in which
no function with counters gets a copy or no entry can be redirected, and a
program whose unwind table turns out to need more room than it has.

A large program that is linked without header padding usually cannot be
instrumented as a whole: the unwind table needs entries for the copies, and the
entries that BOLT can reuse are not enough. If the link of such a program has to
stay as it is, link its objects a second time with `-Wl,-headerpad,<value>` for
training: instrument and run that file, and use its profile for the file without
the padding. BOLT matches the profile to functions by their names, so both files
have to keep their symbols and be linked from the same objects in the same
order. BOLT names a function without a symbol by its address, which can differ
between the two files. The line
`N out of M functions in the binary (P%) have non-empty execution profile` of
the optimizing run counts the functions for which BOLT found data in the
profile; it does not show that the data fits their code.

The code that counts uses the stack of the function in which it runs. At each
counter, the copy moves the stack pointer down, saves registers there, and moves
it back before the function continues. In the tests with this build, the
counting code needed these writable bytes below the stack pointer at the place
where it runs:

- 144 bytes at a counter;
- 160 bytes at a counter with `--no-lse-atomics`;
- 352 bytes where the target of a call through a pointer is recorded. BOLT
  records these targets by default; `--instrument-calls=0` turns that off and
  leaves the counters.

The room is needed at every such place that runs, not once for each function,
and it does not add up from one place to the next. It is needed with or without
branch islands. The numbers are measurements, not a guarantee. A program with
small stacks of its own, like the stacks of coroutines, can fail there: give
those stacks the room, or keep the functions that run on them out, so that they
have no counters. If you can do neither, do not instrument the program. The
counting code does not change the flags, and it leaves the 128 bytes below the
stack pointer of the function as they are.

### The Runtime Library

An instrumenting run needs the runtime library `libbolt_rt_instr_osx.a`.
llvm-bolt takes it from the path of `--runtime-instrumentation-lib` if that file
exists, and otherwise normally from the `lib` directory next to the directory of
`llvm-bolt`, or of the file that `llvm-bolt` points to if it is a symbolic link.
A file with the name of the library in the working directory is taken before the
library next to the tool. A build of BOLT with Clang on an arm64 Mac that
targets AArch64 and has BOLT's runtime libraries enabled (`BOLT_ENABLE_RUNTIME`)
builds and installs the library. A build on Linux does so only with
`-DBOLT_ENABLE_DARWIN_RUNTIME=ON` and under the same conditions (Clang, the
AArch64 target, the runtime libraries); without the option, only BOLT's tests
build the library, if the tests are enabled. Under these conditions, a build on
an Intel Mac installs an x86-64 library under the same name, which llvm-bolt
rejects for an arm64 file. To instrument on an Intel Mac, build the library on
Linux or on an arm64 Mac and name it with `--runtime-instrumentation-lib`.

### Options of the Instrumentation

`--instrumentation-file-append-pid` adds the process ID to the name of the
profile: `<name>.<pid>.fdata`. `--instrument-calls=0` turns off the counting of
calls between functions and the recording of the targets of calls through
pointers; the other counters stay. `--instrument-hot-only` needs an existing
profile: without one, no function gets a counter. [Rejected
Options](#macho-rejected-options) has the options that BOLT rejects.

(macho-profile-written)=
### When the Profile Is Written

The instrumented program writes the profile when `main` returns. For a program
that ends with `exit`, BOLT sets up one of two hooks:

- If the program has an import of `atexit` or `__cxa_atexit` from the system
  library that BOLT can use, the instrumented program registers the profile
  writer with it when it starts. If the registration succeeds, the profile is
  written whenever the process exits through `exit`: also when another library
  calls `exit`, and when the process exits after its main thread has ended with
  `pthread_exit`. If the registration fails, the profile is written when `main`
  returns.
- Otherwise BOLT redirects the import stubs through which the program itself
  calls `exit`, as far as it can redirect them. The profile is then written only
  when the program calls `exit` through such a stub: not when it calls `exit`
  through a pointer, and not when another library calls it.

llvm-bolt prints which hook it set up. If it could set up none for `exit`, it
warns that `profiles are written only when main returns`.

A program that ends in another way writes a profile only in two cases:

- **It ends with `_exit`, and was instrumented with
  `--macho-instrument-posix-exit`.** BOLT then also redirects the import stubs
  through which the executable calls `_exit`. A call of `_exit` through a
  pointer or from another library writes no profile. Do not use the option if
  such a stub can be called in a signal handler, or in a `vfork` child before
  `exec`.
- **A dump function wrote the profile earlier.** What the program did after the
  last successful dump is not in the profile.

A program that ends through `_Exit`, `abort` or a signal writes a profile only
through an earlier dump. llvm-bolt warns if the program imports `_Exit`.

The profile goes to the file that `--instrumentation-file` names. A relative
name is relative to the working directory that the instrumented program has when
it writes the profile. The program writes a temporary file into the directory of
the profile and renames it when it is complete; it does not create a directory.
If the program cannot write the file when it tries to, it prints
`BOLT: could not publish instrumentation profile` on its standard error and ends
with its own exit status. A profile that an earlier dump wrote stays as it was.
If the name of the profile is a symbolic link, the program replaces the link
with the profile; it does not write to the file that the link names. The runtime
takes the memory for a profile from a reserve whose size is the value of
`--instrumentation-max-size`, 100 MiB by default. The copy of the counters that
it writes from takes 8 bytes of the reserve for each counter: 100 MiB hold about
13 million counters. If a profile needs more memory than the reserve has, the
program prints `allocator ran out of memory` and writes no profile; instrument
the program again with a larger value of the option. A profile can be an empty
file, if no counter is above zero; llvm-bolt rejects an empty profile.

(macho-dump-function)=
### The Dump Function

`--instrumentation-dump-function=<symbol>` names a function of the program with
the type `int(void)`. BOLT replaces that function with a request to write the
profile that the program has collected so far. `<symbol>` is the name in the
symbol table: `_dump_profile` for a C function `dump_profile`. BOLT skips the
function and replaces its first instruction with a branch to the profile writer,
also if you keep the function out. Use a function that exists only for this
purpose, and make sure that the linker does not fold it with another function,
as identical code folding does (`--icf` of LLD): BOLT replaces an address, and
with it every function that the linker folded into that address.

- Call the function from ordinary program code. It returns 0 after it has
  written the file, and another value if it has not. It does not clear the
  counters.
- A dump reads the counters while the program runs: other threads can change
  them during the dump, and a function that is still running has counts for the
  code that it has executed so far.
- Define the function in a source file of its own: a compiler that sees its body
  can replace a call with the result. With link-time optimization, also keep the
  function out of interprocedural optimization.
- llvm-bolt warns if it finds no direct call and no direct branch to the
  function in the code of the program. A call through a pointer still works.
- BOLT rejects a function if it finds a load that can read its first
  instruction, because it replaces that instruction. Every load that BOLT
  attributes to these four bytes counts ({ref}`Rule 1 <macho-rule-1>`), also one
  that the program never performs. Code that has the address of the function in
  a register before a branch, and uses the register for something else after the
  branch, looks like such a load.
- Do not request a dump in a signal handler: the writer is not
  async-signal-safe.
- Do not request a dump in a `vfork` child before `exec`. The child can share
  the state of the writer with its parent, and the runtime does not detect that.

More than one run or process:

- A process that writes a profile replaces the file. To train with more than one
  run, pass `--instrumentation-file-append-pid` and merge the files with
  `merge-fdata`.
- With `--macho-instrument-posix-exit` or a dump function, a `fork` child can
  write the counters that it inherited. Pass `--instrumentation-file-append-pid`
  to keep the profile of the child apart from that of the parent; without it,
  both processes replace the same file. The option alone does not make a child
  write a profile.
- Do not merge the file of a `fork` child with the file of its parent: both have
  the counts from before the `fork`.

(macho-profile-gaps)=
### What the Profile Does Not Count

A function has counters only in its copy. So the profile does not count original
code that still runs:

- **Skipped functions.** A call to a skipped function can be counted where a
  copy makes the call. What the function does is not counted: the profile has
  such a function in the lines of its callers only. The lines about skipped
  functions say which code that is, not how often it runs.
- **Calls that arrive at original code which is not redirected.** They run the
  original code. A direct call from a copy to the same function reaches the
  copy; counters in that copy do not show that the call itself was counted.
- **Original code of a moved function that other code enters after its first
  instruction.** That can be a branch or a call from skipped code, an address
  inside the function that code keeps and continues at later, an initializer
  that the program lists by an offset into the function, or a landing pad of the
  exception table of another function. A copy can form such an address as well;
  a branch through it enters the original code.

Assembly code can enter a function in such a way, and has other code that does
not enter a function at its start. BOLT does not check them for the completeness
of a profile: these executions are missing from the profile, and the
instrumented program runs the original code there, as the output of an
optimizing run does.

The profile also lacks the targets of indirect calls that the program makes
before it reaches its entry point, as in the initializers of static objects. It
lacks counts for code that runs after the profile is written, like the
destructors of static objects.

Counts are less exact around a call that does not return, if BOLT does not know
the called function by name. BOLT knows a fixed list of functions by name:
functions of the C++ runtime such as `__cxa_throw` and `_Unwind_Resume` in any
library, and functions such as `abort`, `exit` and `longjmp` in the system
libraries. It does not know a function of the system libraries by name in a
program with a flat namespace, in a program linked with `-interposable`, or if a
library of the program defines the function. For a function of the program
itself, BOLT decides from its instructions whether a call to it returns
({ref}`Rule 12 <macho-rule-12>`).

If the storage for the targets of calls through pointers is full, the profile
lacks edges. The program then prints
`BOLT: indirect-counter storage exhausted; profile is incomplete`.

(macho-the-output)=
## The Output

- **The signature.** BOLT signs the output ad hoc, the way a linker does, and
  does not keep the signature of the input. If a program needs a signing
  identity, entitlements or the hardened runtime, sign the output again after
  BOLT.
- **Debug information.** BOLT does not update debug information or dSYM bundles.
  The output has a symbol for each copy if the copies have a section, so a tool
  that reads the symbol table can name the function of an address in a copy; it
  has no source line for that address.
- **The UUID.** The output gets a new UUID if the input has one;
  `--macho-keep-uuid` keeps the UUID of the input.
- **Dynamic libraries for the dyld shared cache.** A dynamic library with
  `LC_SEGMENT_SPLIT_INFO` was linked for the dyld shared cache. BOLT's output is
  not for a shared cache: BOLT keeps the command, which then describes the
  original code only, or removes it if it needs the room for its load commands.
- **Naming an address of a crash report.** Keep the unstripped output of BOLT
  for every build that you ship. If `atos` does not name a frame, compute the
  address in the file: the address at run time, minus the address at which the
  program was loaded, plus the address of `__TEXT` in the file (the `vmaddr`
  that `otool -l` prints for the segment). Then look in `nm -n` of the
  unstripped output for the last symbol at or before that address. The address
  belongs to that symbol only if it lies in the same section and before the next
  symbol; `otool -l` prints the address and the size of each section. This names
  a copy, a cold part of a copy (`<name>.cold.0`) or original code, without a
  source line. It finds no name for a copy in an output whose copies have no
  section. The dSYM bundle of the input describes the original code only. With
  `--macho-keep-uuid`, the input and the output have the same UUID, and a tool
  that finds a file by its UUID can read the wrong one. The commands, for the
  crash report of {doc}`OptimizingMacOS` with the load address `0x1043c8000` and
  a frame at `0x1043d8080`:

```sh
otool -l trap2.bolt | grep -A1 'segname __TEXT' | head -2
printf '%016x\n' $((0x1043d8080 - 0x1043c8000 + 0x100000000))
nm -n trap2.bolt | awk '$1 <= "0000000100010080"' | tail -1
```

The first command prints the `vmaddr` of `__TEXT`, here `0x100000000`. The
second prints the address in the file, `0000000100010080`, and the third prints
the last symbol at or before it, here `_work.cold.0`.

- **Unwind information of functions that the input describes with DWARF.** The
  copy of such a function gets a compact entry in the unwind table. The entry is
  correct at the calls of the function. A sampler or a crash report that stops
  at an instruction where the frame of the function is not set up can show a
  wrong caller. An exception that is thrown through a call of the function
  unwinds correctly.
- **Branch target identification (BTI) is not supported where it is enforced.**
  BOLT replaces the first instruction of a redirected function with a branch. In
  a program that is compiled with `-mbranch-protection=bti` or
  `-mbranch-protection=standard`, that instruction can be the `bti c`
  instruction that calls through a pointer have to arrive at (or a `paciasp`
  that serves as one), and such calls still arrive at the original address. On a
  system that enforces BTI, a call through a pointer to such a redirected
  function faults. A function that BOLT does not redirect keeps the instruction.
  On the tested systems (macOS 27.0 on virtual Macs, macOS 27.2.1 on an Apple M3
  laptop), an arm64 process did not enforce BTI, and the Mach-O files that were
  examined had no request for it, so these programs ran in the tests.
- **Tools that add load commands.** A tool like `install_name_tool -add_rpath`
  needs free room after the load commands. BOLT may have used that room for the
  unwind table. The tool then fails with
  `larger updated load commands do not fit` and leaves the file unchanged. Run
  such a tool on the input, or link with a larger `-headerpad`.
- **Tools that rebuild a file from its sections.** `llvm-strip` and
  `llvm-objcopy` silently drop copies that have no section
  (`--macho-allow-sectionless`). In a test, the file that they wrote still
  passed `codesign --verify`, and the program failed when it ran.

(macho-options)=
## Options

The command-line reference, {doc}`CommandLineArgumentReference`, has the help
text of each option.

- `--macho-no-unwind-functions=none|called|all`: which functions without unwind
  information BOLT moves. See [Functions That BOLT Skips](#macho-skipped).
- `--macho-allow-sectionless`: accept a program that has room for the load
  command of the new segment and no room for a section header. See [Header
  Padding](#macho-padding) and [The Output](#macho-the-output).
- `--macho-keep-uuid`: see [The Output](#macho-the-output).
- `--macho-reuse-unwind-entries`: on by default. See [Header
  Padding](#macho-padding) and {ref}`Rule 13 <macho-rule-13>`.
- `--macho-instrument-partial`, `--macho-instrument-posix-exit`,
  `--instrumentation-dump-function=<symbol>`: see
  [Instrumentation](#macho-instrumentation), [When the Profile Is
  Written](#macho-profile-written) and [The Dump
  Function](#macho-dump-function).
- `--macho-exact-jump-tables`, `--macho-strict-jump-tables`: for programs with
  assembly code that uses jump tables in ways that compiled code does not. See
  Rules {ref}`6 <macho-rule-6>` and {ref}`7 <macho-rule-7>`. For
  {ref}`Rule 6 <macho-rule-6>`, BOLT assumes that a call which it cannot follow
  reads `x0` to `x8` and the registers that a function has to preserve; Clang's
  `preserve_none` calling convention also passes arguments in `x9` to `x15`,
  which BOLT does not model. In the compiled code that was checked, a caller
  sets such an argument after the branch of the `switch`.
- `--macho-indirect-targets-read-x16=none|branches|all`: for large programs with
  assembly code that passes a value in x16 to code that it reaches through a
  register. `all` is the value for such an input. See
  {ref}`Rule 14 <macho-rule-14>`.
