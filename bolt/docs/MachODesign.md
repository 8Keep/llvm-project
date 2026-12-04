# Mach-O Rewriting: Design

BOLT rewrites arm64 Mach-O executables, dynamic libraries and bundles for macOS.
This document explains the design of the rewriter: why it leaves the original
code in place, how it builds the output, and where the code is. The intended
audience is BOLT developers. {doc}`OptimizingMacOS` is the guide for users.
{doc}`MachOAssumptions` states what BOLT assumes about a program, as 14 rules,
and {doc}`MachOLimits` lists what BOLT skips and rejects. This document uses the
terms of the first page: a *copy* is the new code of a function, and a function
that has one is *moved*. It says *image* for the Mach-O file that BOLT rewrites,
and *entry* for the first instruction of the original code of a function.

(macho-design-constraint)=
## The Constraint: No Complete Relocations

BOLT changes the layout of code. For an ELF file that a user links with
`--emit-relocs`, BOLT uses the relocations to update the references to the code
that it moves. A linked Mach-O image lacks complete relocations for moving its
code. The fixups that the loader applies describe the pointers in the data that
the loader has to adjust. They do not cover a reference in code, like an `adrp`
and `add` pair that forms the address of a function, or a 32-bit offset in the
data that is relative to its own position. So BOLT cannot find every place that
holds the address of a piece of code or data.

The design follows from this:

- BOLT leaves the original code and the data of the program at their addresses.
- BOLT emits a copy of each function that it moves, at a new address.
- Where BOLT redirects such a function, it changes one instruction of its
  original code: the first, which becomes a branch that leads to the copy.

For the rest of the image, a function keeps its address. Pointers to functions,
exported symbols and the metadata of Objective-C and Swift keep their values, so
a reference to a function still leads to its original entry. So does the entry
point of the program in an optimizing run; an instrumenting run makes its
startup routine the entry point. In the code this is
`llvm::bolt::CodeMovementMode::EntryRedirect`; the other modes are `InPlace` and
`Relocations`. Shared code that depends on how code is moved tests the mode, not
the file format.

Three alternatives would avoid the copies or the redirected entries, and BOLT
uses none of them:

- **Relocations from the linker.** With relocations, BOLT could treat a Mach-O
  image like an ELF file. Neither of today's linkers for macOS keeps relocations
  in a linked image: the object files have them, and the link drops them. The
  manual of Apple's ld lists an option `-keep_relocs` for it, but Apple's ld of
  Xcode 27.1 rejects the option as unknown. LLD 24 accepts the option, warns
  that it is not implemented, and writes an image without relocations. The
  rewriter is meant for programs as today's linkers write them, Apple's ld
  included, so it cannot depend on relocations. If a linker keeps relocations
  one day, a Mach-O rewriter could use them in the existing mode `Relocations`;
  that is not built.
- **Rewriting in place.** The x86-64 Mach-O rewriter writes the new code of a
  function over its original code, and leaves a function whose new code is
  larger as it is. In that mode every function keeps its place, so the order of
  the functions cannot change.
- **The fixups as relocations.** The fixups cover only pointers in the data, as
  said above. BOLT could make such a pointer point to the copy of a function,
  and it does not: in this design a function has one address. The same address
  reaches the program in ways that BOLT does not change: an `adrp` and `add`
  pair in original code forms it, and another library gets it from the exported
  symbol. A program can compare these addresses with the pointer in the data.
  BOLT reads the fixups as evidence instead: a pointer in the data to an address
  inside a function makes BOLT skip the function.

(macho-design-entry)=
## How a Function Is Entered

The first instruction of a function is the only instruction of its original code
that BOLT changes. BOLT cannot rule out a hidden branch to any other
instruction, so the rest of the original code stays as it is. One instruction is
enough: a `b` changes no register and reaches 128 MiB. BOLT redirects an entry
in one of two ways:

- **A direct branch.** A branch reaches 128 MiB backward and 4 bytes less
  forward. If the copy of a function is in that range of its original entry, the
  entry gets a branch to the copy.
- **A branch island.** Otherwise the entry gets a branch to a branch island, if
  the image has room for one in reach. [Branch Islands](#macho-design-islands)
  describes the island.

BOLT leaves an entry that it cannot redirect as it is, and a call through such
an entry runs the original code. A copy normally calls another copy directly. So
a redirected entry serves the calls that BOLT does not rewrite: a call through a
pointer, a call from another library, and a call from original code. Each of
these calls takes one more branch than in the input, or three through a branch
island. Without a better layout from a profile, these branches can make the
program slower, so BOLT is meant to be used on a Mach-O program with a profile.

Upstream BOLT has a pass that patches original entries, `PatchEntries`, for ELF
files with relocations (`--force-patch` makes it patch every function that BOLT
emits). It writes a long tail call over each entry point of a function, which
takes three instructions on AArch64 and changes x16, and if one entry of a
function has no room for that, it patches none of them and does not optimize the
function. The Mach-O rewriter does not run that pass. It writes the one branch
itself after the copies are linked, when it knows their addresses and which
entries a branch reaches.

The planner in the namespace `EntryRedirect` plans the routes from the entries
to the copies. It is independent of the target: it plans with addresses, and
`RawCodeHandler` gives it the sizes, the reach and the bytes of the
instructions.

(macho-design-segment)=
## Where the Copies Go

BOLT puts the copies into a new segment, `__BOLT`, after the code and the data
of the image. `__TEXT` cannot grow for the copies: the segments after it would
have to move, and they keep their addresses. `__BOLT` starts at the address that
`__LINKEDIT` has in the input. The link-edit data (`__LINKEDIT`) moves after the
new segments. `__LINKEDIT` can move because the load commands locate its
contents by file offsets; the writer rebuilds it at its new place. The writer
accepts only an image in which `__LINKEDIT` is the last segment, and keeps it
the last. That is the convention of the linkers: LLD orders the segments so that
`__LINKEDIT` is the last (`segmentOrder()` in `lld/MachO/OutputSegment.cpp`),
and it lays out the code signature, which is a part of `__LINKEDIT`, at the very
end of the file.

```none
input                                 output
__TEXT   header, load commands        __TEXT   header, more load commands
         header padding                        free bytes; the unwind table,
                                               if it moved here; the branch
                                               islands, if any
         __text (code)                         __text (a redirected function
                                               starts with a branch)
         __unwind_info, __eh_frame             __unwind_info, unless it moved;
                                               __eh_frame
__DATA_CONST, __DATA                  __DATA_CONST, __DATA (unchanged)
                                      __BOLT   copies and their tables;
                                               landings, if any
                                      __BOLT_DATA (instrumenting run)
__LINKEDIT                            __LINKEDIT (rebuilt)
```

The figure is a scheme: which of these parts an output has depends on the image
and on the run.

An optimizing run adds this one segment. An instrumenting run adds a second
segment, `__BOLT_DATA`, for the data of the runtime library. A run that emits no
function and does not instrument adds no segment.

The place of `__BOLT` decides distances. The rest of `__TEXT` and all data
segments lie between a function and its copy. In an image where that is more
than 128 MiB, a branch does not reach from an original entry to its copy, or
from a copy back to original code. [Branch Islands](#macho-design-islands) and
[Far Calls and Branches](#macho-design-far) say what BOLT does then.

(macho-design-emission)=
## How the Copies Are Emitted

BOLT emits the copies into a temporary ELF object in memory. JITLink resolves
the relocations of that object. BOLT then writes the output as a Mach-O file.

BOLT uses an ELF object for a Mach-O input because its AArch64 support handles
only ELF relocations and section conventions. The relocation handling classifies
and encodes ELF relocation types, and the emitter uses the ELF conventions for
sections, symbol sizes and read-only data. `MachORewriteInstance` creates the
`BinaryContext` with the triple of the input for reading, with the same triple
and the ELF object format for emitting, and with the procedure call standard of
Darwin. JITLink links the object at its final addresses, which the rewriter
assigns, and `MachOWriter` places the bytes in the file. The x86-64 Mach-O
rewriter emits a Mach-O object instead.

The jump tables and the exception tables of the copies are read-only data of the
ELF object, and they follow the code in `__BOLT`. The segment has one section,
`__text`, for all of it, or two if the load commands have room for a second
header: `__text` for the code and `__gcc_except_tab` for the read-only data.
With `--macho-allow-sectionless` it can have none. The writer adds no
data-in-code entries for the new tables.

(macho-design-functions)=
## Which Functions Get a Copy

A symbol in a code section of a Mach-O image can name data, and the symbol alone
does not say so. So BOLT moves a function only with evidence for three things:
that it is a function, that BOLT knows the ways into its code that matter, and
that the copy can get the unwind information that it needs.
{ref}`Functions That BOLT Skips <macho-skipped>` lists the conditions.
`MachORewriteSelection.cpp` applies them, and `SkippedFunctions` records the
reason for each function that BOLT skips for one. A function that a pass removes
later is counted apart.

Several of the analyses that the conditions rest on read code as instruction
words, through `RawCodeHandler`, and not as `MCInst`s. They scan words that BOLT
does not disassemble: the code of skipped functions, the bytes after the last
instruction of a function, and words that are no valid instructions. Which words
an analysis scans differs from one analysis to the next. They need little from a
word: whether it is a branch, a call or a return, its target, and whether it
forms an address or loads through one. The reason for a second reader of
instructions is cost: decoding every word into an `MCInst` would add overhead
that these scans do not need. That is the motivation of the design; no
measurement compares the two. `AArch64RawCodeHandler` implements the interface
with tests of bit masks; it classifies the words that the analyses ask about and
is not a second disassembler. Not every analysis works on words:
`JumpTableBoundsAnalysis` matches the instructions of a jump table as `MCInst`s
and checks them on control flow graphs. [The Analyses](#macho-design-analyses)
describes each analysis.

BOLT enables lite mode for a Mach-O file unless `--lite` is given. In lite mode
with a profile, BOLT skips a function that the profile has no data for, unless
an option of the user selects it. Such a function keeps its original code and
gets no redirected entry. The motivation for the default is that BOLT can have
no better layout for a function without profile data, while a redirected entry
costs a branch.

(macho-design-unwind)=
## Unwind Information

The macOS unwinder finds the unwind information of an image in two sections of
`__TEXT`: the unwind table (`__unwind_info`) and the DWARF unwind information
(`__eh_frame`). A compact entry of the unwind table either describes the frame
of its code, or it refers to a DWARF record: its low 24 bits are the offset of
the record in `__eh_frame`. BOLT leaves `__eh_frame` as it is and writes no
DWARF records for copies; a record in `__BOLT` would not be in that section. So
a copy that needs unwind information needs a compact entry that describes its
frame. This is why a function with unwind information is eligible only if that
information has the compact form, or BOLT can convert it to that form. The copy
of a function without unwind information needs no entry that describes a frame.

A compact entry says where a function saved its registers, relative to its
frame. That does not depend on the address of the code, so the entry of the
original code also describes the copy, and each fragment of a split copy. It
also means that a pass must not change the frame of a function. BOLT's inliner
copies the blocks of a called function into its caller, where they can move the
stack pointer, and it does not update the unwind information of the caller. The
Mach-O rewriter has no general update of unwind information after such a change,
so it rejects the options of the inliner, and `--frame-opt`.

For a function that the input describes with DWARF, BOLT derives a compact entry
from the DWARF record (`MachOUnwindRewriter::convertDwarfUnwindInfo()`). That
requires that BOLT supports the instructions of the record, that the function
has a call, that the frame is the same at all its calls, and that the compact
form can describe this frame. Otherwise BOLT skips the function.

A function that signs its return address (`-mbranch-protection=pac-ret` or
`standard`) is eligible if the compiler describes it in the compact form. Since
LLVM 23, Clang can describe such a function in the compact form if its frame is
otherwise one that this form can describe. Apple clang 21 and Clang before LLVM
23 used DWARF unwind information that has no compact form in the tests, so BOLT
skipped these functions. BOLT skips a function with an instruction that signs or
checks the return address with the address of an instruction:
`-mbranch-protection=pac-ret+pc`. BOLT does not adjust that address for a copy.

BOLT writes the exception table of a copy in the format of the C++ runtime. This
is why BOLT skips a function whose personality routine it does not know to read
that format. BOLT knows four routines by name. It assumes that another routine
reads the same format if every exception table that BOLT found with the routine
is in that format and at least one of them has a landing pad in its function.

(macho-design-table)=
### The New Unwind Table

If the image has an unwind table and a copy needs an entry, BOLT builds a new
table with entries for the copies (`MachOUnwindRewriter`, `MachOUnwindInfo`).
The new table replaces the old one in place and may extend into free bytes after
it. If it does not fit there, the writer moves it to another free range of
`__TEXT`: the free bytes after the last section, or the header padding. A table
cannot move if BOLT finds a reference to its address in the image. The offsets
inside the table are relative to the section or to the image, so the table does
not depend on its address. If the table has no room for anything but the entries
of the input, BOLT keeps the table of the input, and only functions without
unwind information get copies.

BOLT has to know which functions get a copy before it emits code, because the
room in the table decides it. A pass of the rewriter plans the table when the
order and the split of the functions are final
(`MachORewriteInstance::SelectOutputFunctions`).
`BinaryFunctionPassManager::runAllPasses()` runs it before branch relaxation;
the pass may remove functions from the output. If the table has no room for
every function, BOLT prefers the functions that need no room in the table, and
of the others those that execute most. Where BOLT reuses entries, it tries two
orders, which differ in whether a function whose copy can share an entry with
other copies counts as needing room. It takes the order that gives copies to
more of the profile, or to more code.

(macho-design-reuse)=
### Reusing Entries

BOLT tries the reuse only when the table with the entries of the input and an
entry for every copy does not fit. It then leaves out the entries of original
code that it expects not to run, and uses their room for the copies. A program
that is linked with the header padding that BOLT prints normally has room for
the whole table, and BOLT then reuses no entry. That is not guaranteed: the new
link is a different image, and a table that has to keep its address gets none of
the padding. Only the output of the new run shows whether it reused entries. The
reuse is on by default (`--macho-reuse-unwind-entries`) because programs are
usually linked without header padding, and without the reuse BOLT moves few
functions of such a program. Two programs that Apple's ld linked with 4 KiB of
header padding show it, in runs without a profile. With
`--macho-reuse-unwind-entries=0`, the table has no room for the copies of 382 of
the 1,206 candidate functions of zstd and of 1,923 of the 1,948 candidate
functions of sqlite3. With the default, it has room for all of them, and BOLT
reuses the entries of 1,099 and 1,914 moved functions.

The price is an expectation that BOLT cannot prove: nothing enters the original
code of a function whose entry is reused, except through its first instruction.
The reuse has one hazard at run time: code enters such original code after its
start and then unwinds. The unwinder then finds the entry of other code, or none
({ref}`Rule 13 <macho-rule-13>`).

BOLT reuses the entry of a function only if the function is moved, a direct
branch redirects its entry, and BOLT has no evidence of another way into its
original code. A moved function whose entry no direct branch redirects keeps its
entry of the table. Where several functions share an entry of the input, all of
them have to qualify. BOLT has no such evidence for a function if all of this
holds:

- No symbol, no exported symbol and no pointer in the data points into it after
  its start, and neither does the entry point of the program or an initializer
  that the image lists by an offset.
- No other code branches into it or calls into it.
- No code forms an address inside it. An `adrp` that is not followed by the
  `add` that completes the address counts for every function of its page.
- No exception table of another function has a landing pad in it.
- Every instruction of it is reached from its start, and only padding follows
  its instructions. An instruction after a call to a function that is known not
  to return does not count as reached through that call.

BOLT looks for these branches and addresses in the code of the sections that are
marked as having instructions. BOLT assumes that the code after a call belongs
to the function of the call, unless it knows that the called function does not
return or something else leads to that code.

These ways into original code are not visible in the image, and BOLT cannot see
them:

- an address that the program computes from a 32-bit offset in its data, like
  the relative pointers of Swift metadata, unless it is the start of a function
  that the image names with a symbol, a function start or an entry of its unwind
  table;
- an address that code computes in a way other than with `adr`, or with `adrp`
  and an `add` of a number after it;
- a branch whose target BOLT cannot determine and that leaves its function for
  an address other than the start of a function;
- code in a section that is not marked as having instructions. BOLT does read a
  section that an assembler marks with `S_ATTR_SOME_INSTRUCTIONS`.

Two effects of the reuse do not depend on such an entry:

- A debugger or a sampler that stops a thread at the branch that replaced the
  first instruction of a moved function can show a wrong caller for that one
  instruction, or stop the backtrace there. The table has the entry of the
  preceding code at that address, or none.
- An entry of the table can start at a different function from the one in the
  input. Tools that use the entries as the bounds of functions see other bounds.

BOLT plans the reuse before the copies are linked, with an upper bound for their
size that holds if calls and branches reach their targets. A call that does not
reach its target takes three instructions instead of one, so the copies can
become larger. If a direct branch then does not reach the copy of a function,
the original code of that function stays in use and keeps its entry of the
table. If the table has no room for the entries that are needed then, BOLT
rejects the image.

(macho-design-padding)=
## The Header Padding

The header padding is the free room of `__TEXT` that a user can enlarge with a
linker option (`-headerpad`). BOLT puts three things into it, in this order from
the load commands to the first section:

- the new load commands, which grow into the start of the padding;
- the unwind table, if it fits nowhere else;
- the branch islands, in a section `__TEXT,__bolt_islands` at the end of the
  room that the writer can use, normally right before the first section.

The free bytes that remain are between the load commands and the table, where a
tool can add a load command later. Where the room that the writer offers to the
islands has 2,048 bytes or more, the islands leave its first 256 bytes free for
that (`HeaderReserve`).

As room for its load commands BOLT counts the free bytes and the load commands
that it can remove: `LC_SOURCE_VERSION`, `LC_DYLIB_CODE_SIGN_DRS`, an empty
`LC_DATA_IN_CODE`, an `LC_SEGMENT_SPLIT_INFO` that the image does not need, and
the tool entries of `LC_BUILD_VERSION`. The writer removes them only as far as
it needs the room.

The code and the data that BOLT adds are in sections, so that a tool that
rebuilds a file from its sections keeps them. The exception is the output of
`--macho-allow-sectionless`, for an image without room for a section header.

The value that BOLT prints for `-headerpad` is an upper bound that BOLT computes
before it emits code. Its main parts are room for an unwind table with 8 bytes
for each entry and, if a branch from the lowest entry may not reach the end of
the copies, a branch island for every entry and the room that the islands keep
free (`HeaderReserve`). For the reach, BOLT takes the copies to be as large as
they can become: every branch and every call needs a stub, and each section can
shift by up to its alignment in the new link. `-v=2` prints these bounds when
BOLT computes them.

(macho-design-islands)=
## Branch Islands

A branch island carries a redirected entry to a copy that a branch does not
reach. The island is in the header padding, in reach of the original entry. It
continues at a landing, which is next to the copies and branches to the copy.

```asm
; branch island (16 bytes)
stp   x16, x17, [sp, #-144]!
adrp  x16, landing@PAGE
add   x16, x16, landing@PAGEOFF
br    x16
; landing (8 bytes)
ldp   x16, x17, [sp], #144
b     copy
```

An island reaches its landing with `adrp` and `add`, which reach about 4 GiB in
either direction, and it needs a register for the address. The copy has to be
entered with every register as at the original entry, so the island saves x16
and x17 and the landing restores them. The island first decrements the stack
pointer by 144 and saves the two registers at the new stack pointer. The landing
reloads the pair and restores the stack pointer before it branches to the copy.
144 is 128 plus 16: the island skips the 128 bytes below the stack pointer that
a function may use without moving the stack pointer under Apple's ABI, the red
zone, and changes none of them. Between the island and the landing, the pair
lies at the stack pointer, not below it. So a signal that arrives there builds
its frame below the pair and does not overwrite it. The stack pointer stays
aligned to 16 bytes. {ref}`Rule 5 <macho-rule-5>` states what an island requires
of the stack.

A long-jump stub does not restore x16: it stands at a branch from one function
to another, where the ABI lets a linker put a stub that changes x16. An island
stands at the entry of a function, where BOLT does not know what the callers
pass.

The islands and the landings are in banks: a bank is a range of slots of one
kind. The bank of islands is in the header padding, close to the original code.
A bank of landings can follow the copies, and BOLT can reserve one before the
copies, in reach of the copies at the start of `__BOLT`. It reserves that one
before it relaxes the branches, if an entry is far from `__BOLT` or the code
that it emits is large, with at most as many slots as the header padding has
room for islands. So an image can have two banks of landings, one, or none. The
unwind table describes each bank with one entry: no frame, a stack of the 144
bytes that an island subtracts, and the return address in x30. The entry is
right for the last three instructions of an island and for the first instruction
of a landing, so an unwinder that samples a thread there, or a debugger that
stops there, finds the caller. A sample at the first instruction of an island or
at the last instruction of a landing sees the other state: the stack pointer is
the caller's there. BOLT uses islands only in an image that has an unwind table,
where it can describe them, and only if the copies have a section. An entry gets
no island if the header padding has no room for one, if the entry is more than
128 MiB from the islands, or if no landing is free in reach of its copy and of
the islands.

(macho-design-far)=
## Far Calls and Branches

In a large image, a copy can be more than 128 MiB from code that it calls or
branches to: the original code of a skipped function, or an import stub.
`LongJmpPass` handles these cases:

- **A far call to code of the image** becomes `adrp x30`, `add x30` and
  `blr x30`. The call sets the link register anyway, so this sequence changes no
  register that a direct call does not change: by itself it does not disturb a
  value that original code keeps in x16 across the call.
- **A far call to an import stub** goes through a long-jump stub: a linker could
  have put a stub of its own there.
- **A far branch to another function**, like a tail call, goes through a
  long-jump stub. The stub loads the address of the target into x16, like the
  stubs that a linker inserts.

The link of the input kept the code of one assembly file together. BOLT can put
a long-jump stub between two functions of such a file, which may pass a value in
x16 across the branch. `FarStubSafety` looks for the functions for which a stub
may not be safe, and BOLT skips them ([Values in x16](#macho-design-x16)).

With relocations, the pass relaxes branches in clusters unless the user turns
that off (`--relax-with-clusters`). With redirected entries it always uses the
algorithm that inserts stubs, and BOLT rejects that option: clustered relaxation
would send every branch to code outside the new layout through a thunk, and the
original code is such code.

(macho-design-linkedit)=
## What the Writer Changes in `__LINKEDIT`

`MachOWriter` repacks `__LINKEDIT` after the new segments and updates the
offsets in the load commands. It rewrites these parts:

- **The chained fixups.** The writer adds a slot for each new segment to the
  table of segment starts, and moves the records after that table if it has to.
  It adds no fixups: the new segments need none.
- **The function starts.** If the image has `LC_FUNCTION_STARTS`, the writer
  adds the start of each fragment of a copy that is not empty, and the starts of
  the startup routine and the wrappers of an instrumenting run. The list has
  starts, not ranges, and has none for the branch islands or for the other
  routines of the runtime library. The writer does not create the list for an
  image that has none.
- **The symbol table.** If the copies have a section, the writer adds a local
  symbol for each fragment of a copy that is not empty, with the name of the
  function; a cold fragment has a name of its own, like `_work.cold.0`. It
  renumbers the sections that the symbols of the input refer to, and adjusts the
  indirect symbols and the counts of `LC_DYSYMTAB`.
- **The code signature.** The writer signs the file again, as the last step.

The writer copies the other parts. The exported symbols keep naming the original
entries, and the data-in-code entries keep describing original code. The rebase
and bind opcodes of an image without chained fixups stay as they are. The writer
rejects an image with bytes in `__LINKEDIT` that no load command accounts for,
other than zeros that align the next part.

BOLT does not keep the signature of the input. The writer signs the output ad
hoc, the way a linker does: a code directory with SHA-256 page hashes, marked as
signed by a linker. The identifier is that of the signature of the input; for an
input without a signature, the writer takes the file name of the output. The
output gets a new UUID if the input has one, because its code differs from the
input. The writer derives it from the bytes of the output: it is an MD5 hash of
the whole file, computed while the UUID and the signature are still zero, and
marked as a UUID of version 3. `--macho-keep-uuid` keeps the UUID of the input.

(macho-design-instrumentation)=
## Instrumentation

BOLT's instrumentation adds counters to the copies. The original code has none.
This is why an instrumenting run rejects an image in which a function with
counters gets no copy or no redirected entry, unless
`--macho-instrument-partial` is given. An instrumenting run sets
`--jump-tables=move`. BOLT instruments only an executable with the entry point
command `LC_MAIN`: the startup routine takes the place of the entry point.

**The runtime library.** The code that writes the profile is BOLT's
instrumentation runtime, built for Darwin: `bolt/runtime/darwin/instr.cpp`, with
the code that it shares with the Linux runtime in `instr_common.h`. The library
is an archive with one ELF object, built with
`--target=arm64-apple-macosx14.0-elf`. It is an ELF object because JITLink links
it together with the ELF object of the copies; the linker of the host never
reads it. The object keeps the calling convention of Darwin, in which x18 is
reserved. The code of the runtime goes into `__BOLT` and its data into
`__BOLT_DATA` (`linkMachOInstrumentation()`).

**The startup routine.** BOLT makes a routine of its own the entry point of the
image (`LC_MAIN`). The routine sets up the runtime, arranges for the profile to
be written when the program exits, and continues at the entry point of the
input: at its copy, if it has one. The routine is position independent, so that
the new segments need no fixups. One word of `__BOLT_DATA` holds its own address
in the file, from which the runtime computes how far the loader has moved the
image. The startup routine can be on the stack while the program runs, so the
unwind table gets entries for it; this is why BOLT instruments only an image
that has an unwind table.

**Writing the profile at exit.** The startup routine registers the exit routine
of the runtime with `atexit` or `__cxa_atexit`. It calls that function through
an import that the image already has: BOLT adds no imports to an image. BOLT
uses an import, through its stub or its pointer, only if the symbol table, the
indirect symbols, the fixups and, for a stub, the code of the stub all show that
it is `atexit` or `__cxa_atexit` of the system library (`planExitHook()`). If
the registration succeeds, the startup routine branches to the entry point and
is not on the stack while the program runs. Otherwise it calls the entry point
and runs the exit routine when that returns. Without a usable import, BOLT
redirects the import stubs through which the image calls `exit`, as far as it
can, to a wrapper that runs the exit routine first.
`--macho-instrument-posix-exit` adds such a wrapper for the import stubs of
`_exit`. `--instrumentation-dump-function` redirects the entry of a function of
the program to a routine that writes the profile and returns. BOLT redirects
these entries like the entries of functions, with a direct branch or through a
branch island, and counts them in lines of their own.

**What the runtime guarantees for a dump.**

- A successful dump replaces the profile file atomically, so a reader never sees
  a part of a file.
- A dump is a snapshot, not a transaction: counters can change while the runtime
  reads them.
- The runtime retries an interrupted read or write a limited number of times for
  each request, not for the dump as a whole.
- A dump does not make the file safe against a crash of the system, and it does
  not suppress `SIGXFSZ` if the process reaches its file-size limit.

(macho-design-run)=
## The Order of a Run

`MachORewriteInstance::runSteps()` has the steps of a run:

1. Read the image, plan the hooks of an instrumenting run and check the options.
2. Find the functions, start reading the profile, collect the evidence about the
   code and select the functions.
3. Disassemble the selected functions and build their control flow graphs; BOLT
   reads more of the profile after each of the two.
4. Run the passes.
5. Emit and link the copies.
6. Print the summary.
7. Install the hooks of the instrumentation, build the unwind table and redirect
   the entries.
8. Write the file.

BOLT prints the summary of moved and skipped functions before it redirects the
entries, so a run that step 7 rejects can have printed it.

The steps that the Mach-O rewriter runs like the ELF rewriter are in
`RewriteInstanceBase`. Three examples of shared code that differs for this mode:

- `BinaryFunction` leaves the jump tables to `JumpTableBoundsAnalysis`, which
  finds them before the control flow graphs are built and checks them
  afterwards.
- `BinaryFunction` asks `NoReturnAnalysis` which calls do not return, where it
  uses a short list of names for ELF.
- `BinaryFunctionPassManager` does not run the pass that patches entries: the
  rewriter redirects the entries itself, once it knows the addresses of the
  copies.

(macho-design-analyses)=
## The Analyses

BOLT looks for evidence that a program breaks one of the rules of
{doc}`MachOAssumptions`, and skips the functions concerned. This section says
for each analysis what it detects and what it cannot see. No analysis proves
that a program keeps a rule.

(macho-design-loads)=
### Loads from Code

{ref}`Rule 1 <macho-rule-1>` is about a program that reads its own code. BOLT
detects these loads of code (`LoadsFromCode`, `InstructionRuns`):

- a PC-relative load;
- a load through a register, if an instruction shortly before the load put the
  address of the code into that register, in the same function or before a
  direct branch to the code of the load.

"Shortly before" means:

- BOLT follows an address in a register for the four instructions after the one
  that set it. An addition of a number to the register starts the count again.
- BOLT also follows the address across one direct branch that is not a call. It
  reads up to seven instructions before the branch and continues at the target
  of the branch. The branch counts as one of the four instructions. Each of the
  two pieces of code has to lie within one code section.

BOLT skips a function if it detects a load of its first instruction. BOLT skips
a function without unwind information for a load of any of its bytes: what looks
like such a function can be data.

BOLT cannot see these loads:

- BOLT does not see a load through a register if the instruction that put the
  address into the register and the load are in different pieces of code, and no
  branch that BOLT follows leads from the first to the second: for example, the
  first piece calls the function that loads, or a function returns the address
  to code that loads.
- BOLT can miss a load that needs more than the instructions above: a second
  branch that is taken, a longer chain of instructions, a copy of the register,
  or a base register that an earlier load or store updated.
- BOLT does not follow an address in a register from one function into the
  function that starts right after it, neither where the first function
  continues into the second nor where its last instruction is a branch to the
  second.
- BOLT sees a load in code that belongs to no function only if the load is among
  the instructions that it reads at the target of a direct branch, and it reads
  those only if one of the three instructions before the branch is an `adr`, an
  `adrp` or an addition of a number to a register.
- BOLT does not see a load in a section that has no attribute of code
  ({ref}`Code in Sections That Are Not Declared as Code <macho-sections>`).

(macho-design-section-ends)=
### Addresses of Section Ends

BOLT has no check for the text section `__TEXT,__text` itself
({ref}`Rule 4 <macho-rule-4>`). That section normally has most of the code of an
image, and a check would skip all its functions. For every other code section,
BOLT skips the functions of the section if it finds the address of the end of
the section in the image (`MoveSafety`). BOLT finds that address in three forms:
a pointer in the data, an `adr`, or an `adrp` with an `add` among the four
instructions that follow it. The end of a section is also the address of what
starts there, so BOLT can find the address where the program means something
else; it skips the functions all the same.

BOLT does not see an address that the program computes in another way. The
address of the start of a section is no evidence: the first function of the
section normally has that address.

(macho-design-jump-tables)=
### Jump Tables

`JumpTableBoundsAnalysis` finds the jump tables before the control flow graphs
are built, and checks them afterwards.

**Recognizing a branch.** BOLT treats a branch as a branch through a jump table
if three consecutive instructions come in this order: an `adr` of the base, a
load of an element with the index, and an `add` of the element to the base
(`matchJumpTableDispatch()`). The load is `ldrb`, `ldrh` with the index shifted
by 1, or `ldrsw` with the index shifted by 2; the `add` shifts an element of 1
or 2 bytes by 2. The four registers have to differ. No branch leads to the
second or the third instruction. A `br` through the destination register has to
follow, with at most 64 instructions between the `add` and the `br`. In between
there is no branch target, no branch, call or return, no read or write of the
destination register and no read of the scratch register. The table has to lie
in a section that has bytes in the file and that the program cannot write, by
the maximum protection of its segment as well. A table in a code section has to
start where the linker recorded a start, not among the instructions of a
function.

**The bounds of a table.** BOLT takes the number of elements from a bound of the
index, if every path to the load has one: an instruction that sets the flags
from the index with a conditional branch on an unsigned condition, or a mask of
the index. The search follows moves of the index and stops at a call. Without
such a bound, BOLT infers the end of the table ({ref}`Rule 7 <macho-rule-7>`),
or skips the function with `--macho-strict-jump-tables`. The inferred end is the
start of the next table, the end of the section or the start of the next
function, or the first value that is not the address of an instruction of the
function. Some values do not end the table and make BOLT skip the function
instead: a value that leads to the end of the function, or to code that BOLT
cannot attribute to another function. Where the end is the start of the next
table, BOLT has to confirm that start:

- If a second table starts where the first seems to end, BOLT checks that the
  second table is real, on the control flow graph of the function that uses it.
  BOLT can build that graph for this purpose also for a function that is kept
  out or that the profile does not have. `-v=1` prints for how many such
  functions BOLT built a graph; that number does not say that their tables were
  confirmed.
- If BOLT cannot confirm the start of the other table, it skips the function
  that depends on it.

Three things can prevent the confirmation:

- a property of the image that makes BOLT skip the other function whatever the
  user selects, like a pointer in the data to an address inside it, or a load of
  its first instruction;
- code that enters the other function after its start, like a branch from
  another function, or from code that belongs to no function;
- a jump-table branch that none of the entry points and landing pads of the
  other function leads to.

A limit on where the copy of the other function can go does not prevent the
confirmation: for example the address of the end of its section
({ref}`Rule 4 <macho-rule-4>`), or missing room in the unwind table.

BOLT cannot see the values that an index has when the program runs. BOLT also
reads the tables of a function that the profile or `--skip-funcs` leaves out. So
a program whose code forms an address inside a table can get a wrong output even
if the function with that code is kept out: its table can still decide where the
table of a moved function ends.

**A second user of a table.** BOLT searches the functions that it moves, and the
skipped functions that the unwind table describes. It looks for a branch that
consists of the instructions that compilers generate for a `switch` and whose
elements are relative to an address in its function. It does not search a
function whose size is not a multiple of 4, and it does not accept a branch of a
function that has a system call (`svc`), an `hvc`, an `smc` or a `sysl`
instruction. BOLT takes the table of such a branch from the instructions on the
path to the branch. If several paths lead to the branch, BOLT takes the address
from the nearest instruction before the branch that it recognizes as setting the
table register to an address, not from any other write of the register.
Otherwise BOLT looks at every instruction of the function that puts an address
into the register, and uses the address only if they all give the same one.

BOLT can miss a second branch that gets the address of its table in another way,
or that is in other code.

**The registers after the branch.** BOLT checks whether the code of the
function, or code of the image that the function calls or branches to directly,
reads the destination register or the scratch register after the branch
(`EntryValueAnalysis`). Where BOLT cannot show that no code reads a register,
the copy gives the register the value that the input gives it.

For a caller after the return, for code that is reached through a pointer whose
target BOLT cannot determine, and for another library, BOLT assumes the calling
convention.

**The table register across a call.** A call does not end the search for the
address of a table in a register that a called function has to restore: BOLT
assumes that a call returns with x19 to x28 unchanged, as the procedure call
standard requires of a function. It does not check the called code.

So BOLT cannot see a called function that changes one of these registers by a
convention of its own.

(macho-design-noreturn)=
### Calls That Do Not Return

The code after a call that does not return is not reached through that call. For
an ELF file BOLT knows a few such functions by name. For a Mach-O file,
`NoReturnAnalysis` also reads the original code of the called function, also of
a function that BOLT skips. The analysis answers that a call may return unless
it can show the opposite. For a call to an import stub, it goes by the name:
functions of the C++ runtime such as `__cxa_throw` in any library, and a list of
functions of the system libraries. If the call goes to a veneer of the linker
(`adrp`, `add`, `br`), the analysis judges the target of the veneer. Otherwise
the target has to be a function that BOLT found, and the analysis reads every
word of it, without the `nop`s and zeros that follow its code. It treats the
function as one that does not return if all of this holds:

- No word is a return or a branch through a register, in any of their forms, or
  a call through the link register (`blr x30`). Another call through a register
  is passed over unless it is the last word.
- Every conditional branch (`b.cond`, `cbz`, `cbnz`, `tbz`, `tbnz`) has its
  target inside the function and is not the last word. A branch that compares
  two registers, or a register and a number, makes the function one that may
  return.
- The last word is a trap (`udf`, or a `brk` other than the debugger trap
  `brk #0xf000`), a `bl` or a `b`.
- The code that the function ends in does not return either: the target of a
  `bl` that is the last word, and of every `b` that leaves the function.

A `bl` that is not the last word is assumed to return. The analysis decides
about a function and the code that it ends in together: it starts with all of
them as code that does not return, and removes what ends in code that may return
until nothing changes. So functions that end in calls to each other can all
count as functions that do not return. If the answer depends on more than 256
pieces of code, the analysis assumes that the call returns. It records its
answers by address, and BOLT prints none of them.

Several parts of BOLT use the result. Where such a call ends a basic block, the
instrumentation pass removes the edge after it from the control flow graph, so
an instrumented copy has no code that is reached only through that edge.
`JumpTableBoundsAnalysis`, `EntryValueAnalysis` and `FarStubSafety` end a path
at such a call. Code after such a call counts as not reached where BOLT decides
whether to reuse an entry of the unwind table. BOLT cannot see a function that
returns by a call ({ref}`Rule 12 <macho-rule-12>`).

(macho-design-x16)=
### Values in x16

`FarStubSafety` looks for code that can read x16 after a long-jump stub has
changed it ({ref}`Rule 14 <macho-rule-14>`). It runs only if the distance from
the first code section of the image to the end of the copies can exceed the
reach of a branch, with the largest size that the copies can have. BOLT skips a
function that branches to code that can read x16 before writing it, and a
function whose caller can read x16 after the call.

- Such a function has no counters in an instrumented output, and BOLT does not
  reject the image for it; the summary counts it under one of these two reasons.
- BOLT follows the code up to a branch or a call through a register (`br`,
  `blr`). By default it assumes that the code that is reached this way follows
  the calling convention and does not read x16.

`--macho-indirect-targets-read-x16` changes that assumption:

- `none` is the default.
- `branches` makes BOLT assume that the code at the target of a `br`, or of
  another branch through a register such as `braa`, reads x16. Code that is
  called with `blr` can still get a changed value. A return through the link
  register is not such a branch, whether it checks the address (`retaa`,
  `retab`) or not (`ret`). A return that checks the address with the address of
  an instruction (`retaasppc`, `retabsppc`) is.
- `all` makes BOLT assume that the code at the target of every `br` and every
  `blr` reads x16.
- `branches` and `all` are more conservative than the default, and BOLT can skip
  more functions with them.

BOLT cannot see these cases:

- BOLT does not see a read of x16 in code that is reached through a register,
  unless the option above says so.
- BOLT does not see a caller that keeps a value in x16 across a call through a
  pointer, or across a call to a function that calls a third function which ends
  in a branch to another function.
- BOLT can miss code in a section that is not declared as code
  (`pure_instructions`), a call that is not made with `bl`, and a function that
  returns through another function that removes its frame.

(macho-design-limits)=
## Limits That Are Decisions of the Design

- **The size of an image.** BOLT rejects an image in which `__LINKEDIT` starts
  more than 1.75 GiB (`MaxImageSize`, 0x70000000) after the start of `__TEXT`.
  BOLT measures the input; the copies come on top. The limit is a chosen cap,
  not the size of a field. The exception tables and the unwind table refer to
  the code and the data of the image with fields of 32 bits, and the cap is 256
  MiB below 2 GiB.
- **The import format with 64-bit addends.** BOLT rejects an image whose chained
  fixups use `DYLD_CHAINED_IMPORT_ADDEND64`. LLVM's reader of chained fixups can
  return wrong names for imports in this format (llvm/llvm-project pull request
  235383); the limit can go when the reader is fixed. LLD 24 chooses the format
  in three cases: a bound symbol comes from a library with an ordinal above 240,
  an addend that is stored outside its pointer is outside the signed 23-bit
  range, or the names of the imports, with the zero byte that ends each, take 8
  MiB or more. The 23 bits are a choice of LLD, not the width of the addend
  field.
- **arm64e and branch protection.** BOLT rejects arm64e files. BOLT emits the
  instructions that sign a return address unchanged: signing with the stack
  pointer does not depend on the address of the code. BOLT does not support a
  system that enforces branch target identification for arm64 processes, because
  a redirected entry no longer has its landing instruction
  ({ref}`The Output <macho-the-output>`).
- **The x86-64 rewriter.** `MachOX86RewriteInstance` is the older rewriter for
  x86-64 Mach-O files. It emits a Mach-O object, rewrites functions in place,
  rejects `--instrument` and does not sign its output.

(macho-design-map)=
## A Map of the Code

| Files | Contents |
| ----- | -------- |
| `bolt/lib/Rewrite/MachORewriteInstance.cpp` | `MachORewriteInstance`: the steps of a run, the options, the summary |
| `bolt/lib/Rewrite/MachORewriteSelection.cpp` | which functions BOLT skips |
| `bolt/lib/Rewrite/MachORewriteUnwind.cpp` | the plan of the unwind table, the reuse of entries |
| `bolt/lib/Rewrite/MachORewriteBranches.cpp` | entry redirection and the check of far branches (`bolt/lib/Passes/LongJmp.cpp` inserts the stubs) |
| `bolt/lib/Rewrite/MachORewriteInstrumentation.cpp` | the instrumenting run |
| `bolt/lib/Rewrite/MachOSkippedFunctions.cpp` | `SkippedFunctions`: the reasons that BOLT records and prints |
| `bolt/lib/Rewrite/MachOWriter.cpp`, `MachOWriterDyld.cpp`, `MachOWriterSign.cpp` | `MachOWriter`: header padding, new segments, `__LINKEDIT`, signature; independent of BOLT's core |
| `bolt/lib/Rewrite/MachODyldInfo.cpp` | reader of the fixups, the exported symbols and the import stubs |
| `bolt/lib/Rewrite/MachOUnwindInfo.cpp` | reader and writer of `__unwind_info` |
| `bolt/lib/Rewrite/MachOUnwindRewriter.cpp` | unwind information of the input and of the copies |
| `bolt/lib/Rewrite/MachOInstrumentationHooks.cpp`, `MachOInstrumentationLinker.cpp` | `macho_hooks`: startup routine and exit wrappers; `linkMachOInstrumentation()` |
| `bolt/lib/Rewrite/MachOX86RewriteInstance.cpp` | the x86-64 rewriter |
| `bolt/lib/Rewrite/RewriteInstanceBase.cpp`, `FunctionSelection.cpp` | steps and function selection that the ELF rewriter shares |
| `bolt/include/bolt/Core/CodeEvidence.h` | what the file says about its code beside symbols and relocations |
| `bolt/include/bolt/Core/RawCodeHandler.h`, `bolt/lib/Target/AArch64/AArch64RawCodeHandler.cpp` | code as instruction words; the code of islands and landings |
| `bolt/include/bolt/Core/NoReturnAnalysis.h` | the calls that BOLT treats as calls that do not return |
| `bolt/include/bolt/Core/LSDATable.h` | reader of C++ exception tables, also used for ELF |
| `bolt/include/bolt/Passes/EntryRedirect.h` | the namespace `EntryRedirect`: the routes from entries to copies |
| `bolt/include/bolt/Passes/MoveSafety.h`, `LoadsFromCode.h`, `InstructionRuns.h` | section ends, loads from code, and the words that these scans read |
| `bolt/include/bolt/Passes/JumpTableBoundsAnalysis.h`, `EntryValueAnalysis.h` | jump tables and their bounds; what code does with a register at its entry |
| `bolt/include/bolt/Passes/FarStubSafety.h` | the functions for which a long-jump stub may not be safe |
| `bolt/runtime/darwin/instr.cpp`, `bolt/runtime/instr_common.h`, `bolt/runtime/sys_darwin_aarch64.h` | the instrumentation runtime |

The tests are in three groups. `bolt/test/MachO` has the lit tests. Most of
their inputs are compiled for `arm64-apple-macos` and linked with LLD against
stubs of the system libraries, so these tests also run on Linux. The directory
needs the AArch64 target and `ld64.lld`. A step that executes an input or an
output runs only on an arm64 Mac. `bolt/unittests/Rewrite` tests the writer on
images from both linkers, the unwind table, the reader of the fixups and the
hooks of the instrumentation. `bolt/unittests/Passes` and `bolt/unittests/Core`
test the analyses.

(macho-design-rules)=
## The Rules and the Design

Each rule of {doc}`MachOAssumptions` comes from one part of the design:

| Rule | The part of the design that it comes from |
| ---- | ----------------------------------------- |
| {ref}`Rule 1 <macho-rule-1>` | A redirected entry has a branch where the first instruction was, and BOLT does not see every read of it. |
| {ref}`Rule 2 <macho-rule-2>` | BOLT makes the copies, and its conclusions, from the code in the file. |
| {ref}`Rule 3 <macho-rule-3>` | A call from a copy returns to an address in `__BOLT`; the address of a function stays. |
| {ref}`Rule 4 <macho-rule-4>` | The copies are in `__BOLT`, outside the sections of the input. |
| {ref}`Rule 5 <macho-rule-5>` | A branch island lowers the stack pointer and saves two registers. |
| {ref}`Rule 6 <macho-rule-6>` | The new table of a copy can leave other values in the destination and the scratch register. |
| {ref}`Rule 7 <macho-rule-7>` | BOLT infers the bounds of a jump table for which it recognizes no bound of the index. |
| {ref}`Rule 8 <macho-rule-8>` | BOLT takes the address of a jump table from the instructions before a call. |
| {ref}`Rule 9 <macho-rule-9>` | BOLT finds the branches that use a jump table by their instructions. |
| {ref}`Rule 10 <macho-rule-10>` | BOLT takes the bound of an index from a check that can be 32 bits wide. |
| {ref}`Rule 11 <macho-rule-11>` | BOLT lays out the code after a call anew. |
| {ref}`Rule 12 <macho-rule-12>` | BOLT infers from the code of a function whether a call to it returns. |
| {ref}`Rule 13 <macho-rule-13>` | BOLT can reuse the entries of the unwind table of original code. |
| {ref}`Rule 14 <macho-rule-14>` | A long-jump stub changes x16. |
