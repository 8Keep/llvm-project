# Mach-O Rewriting: Assumptions

BOLT rewrites arm64 Mach-O executables, dynamic libraries and bundles for macOS.
It assumes 14 things about the program that it rewrites. This page states these
rules for the person who has to keep them: what each rule means, how to check
your code, and what to do. {doc}`OptimizingMacOS` is the guide.
{doc}`MachOLimits` lists what BOLT skips and rejects, and {doc}`MachODesign`
explains how the rewriter and its checks work.

The support is experimental. BOLT assumes the rules and cannot check them for a
whole program, so keeping them is up to you. Test a rewritten program like a new
build; a test that passes does not prove that the program keeps the rules. BOLT
was tested with programs that Apple's ld of Xcode 27.1 or LLD 24 linked, on
macOS 27.0 on virtual Macs and on macOS 27.2.1 on an Apple M3 laptop that
enforces code signatures.

## Terms

- **Program**: the Mach-O file that BOLT rewrites: one executable, dynamic
  library or bundle. Whatever else the process loads is *another library*.
- **Original code**: the code of a function where the linker put it. It keeps
  its address.
- **Copy**: the new code that BOLT emits for a function, in a new segment
  `__BOLT`. A function that has a copy is *moved*. BOLT's summary counts the
  moved functions as "optimized", also in an instrumenting run.
- **Redirected**: where it can, BOLT replaces the first instruction of the
  original code of a moved function with a branch that leads to the copy. BOLT
  cannot redirect every function. A direct call from one copy to another
  normally goes straight to the copy; a call from original code, from another
  library or through a pointer arrives at the original code. There it runs the
  original code if the function is not redirected. If the function is
  redirected, the call takes one more branch than in the input, or three if the
  redirect goes through a branch island. Without a better layout from a profile,
  these branches can make the program slower, so use BOLT with a profile.
- **Skipped**: a function without a copy. A call to it runs its original code if
  it is an ordinary function, that is, not a dump function. BOLT's summary
  counts the skipped functions by reason.
- **Keep out**: make BOLT skip a function with `--skip-funcs` or
  `--skip-funcs-file`.
- **Instrumenting run**, **optimizing run**: a run of `llvm-bolt` with and
  without `--instrument`.
- **Dump function**: a function that you name with
  `--instrumentation-dump-function` in an instrumenting run. BOLT replaces its
  first instruction, so that a call to it writes the profile.
- **Import stub**: the code that the linker generates for a call to a function
  of another library, such as `exit`.
- **Header padding**: the free bytes between the load commands of the program
  and its first section. The linker option `-headerpad` sets their minimum
  number.
- **Far**: out of the reach of a branch instruction, which is 128 MiB backward
  and 4 bytes less forward.
- **Branch island**: a few instructions in the header padding through which BOLT
  redirects a function whose copy is far.
- **Long-jump stub**: the instructions that BOLT inserts where a branch from a
  copy to another function is far. A long-jump stub changes x16.
- **Unwind table**: the section `__TEXT,__unwind_info`, which the system reads
  to find the caller of a function, for exceptions and backtraces.

(macho-rules)=
## The Rules

The rules are conditions on the linked program, with its static libraries and
its runtime code. Rules [1](#macho-rule-1) to [4](#macho-rule-4) concern what a
program does with its code and with code addresses. Rules [5](#macho-rule-5) to
[14](#macho-rule-14) are about machine code, and in practice about hand-written
assembly: "Compiler output" under a rule says what is known about the code that
compilers generate. For most rules BOLT looks for evidence that a program breaks
them, and then skips the functions concerned or rejects the file. No rule is
checked completely. BOLT has no check at all for Rules 3, 5, 10, 11 and 12, and
for [Rule 8](#macho-rule-8) it does not look at the code that is called. If a
program breaks a rule and BOLT does not detect it, BOLT prints no warning about
it, and the rewritten program can crash or compute wrong results.

Rules 6, 7, 9 and 10 are explained together under [A Branch Through a
Table](#macho-table-branch); [Rule 8](#macho-rule-8), which needs a different
remedy, follows them.

| Rule | Applies when | If you break it |
| ---- | ------------ | --------------- |
| [1. No Undetected Read of the Program's Own Code](#macho-rule-1) | always | the program reads a branch where an instruction was |
| [2. The Program Does Not Change Its Own Code](#macho-rule-2) | always | the copy runs without the change |
| [3. No Comparison of a Return Address or a Computed Code Address with the Original Code](#macho-rule-3) | always | the comparison can have another result |
| [4. The Program Does Not Expect Its Functions Between the Bounds of Its Text Section](#macho-rule-4) | always | a test of a return address against the bounds can fail |
| [5. A Function Entered Through a Branch Island Has 144 Writable Bytes Below Its Stack Pointer](#macho-rule-5) | BOLT prints a positive number before `via branch islands`, or `via a branch island` for a dump function | a store below the stack pointer faults or overwrites memory |
| [6. No Code Relies on the Registers of a Table Branch Beyond the Calling Convention](#macho-rule-6) | BOLT rewrites a branch through a jump table | code reads another value from a register |
| [7. A Jump Table Without a Recognized Bound Is Used Only Inside the Bounds That BOLT Infers](#macho-rule-7) | BOLT rewrites such a branch and recognizes no bound of its index | the copy branches to a wrong address |
| [8. The Address of a Jump Table That a Function Keeps in a Register Survives Its Calls](#macho-rule-8) | BOLT rewrites such a branch in a function that keeps the address of the table in a register across a call | the copy branches to a wrong address |
| [9. No Unrecognized Branch Shares a Rewritten Jump Table](#macho-rule-9) | BOLT rewrites such a branch | the copy branches to a wrong address |
| [10. A 32-Bit Check of the Index Also Bounds the Index of the Load](#macho-rule-10) | BOLT rewrites such a branch, and the check of its index compares 32 bits | the copy branches to a wrong address |
| [11. No Code Changes a Return Address to Return Somewhere Else](#macho-rule-11) | always | a caller continues at a wrong address |
| [12. A Function Does Not Return by a Call](#macho-rule-12) | always | an instrumented caller can lose the code after the call |
| [13. Where Unwind Entries Are Reused, No Hidden Entry into Original Code Unwinds](#macho-rule-13) | BOLT prints `the plan of the unwind table reuses the table entries` | an exception or a backtrace fails |
| [14. No Value in x16 Has to Survive a Far Branch, Also Across a Call](#macho-rule-14) | the copies can end more than 128 MiB after the first code section of the program | code reads another value from x16 |

(macho-keep-out)=
## Keeping a Function Out

Many rules name functions to keep out. BOLT does not copy or redirect an
ordinary function that is kept out, and it changes none of its instructions; a
dump function is not an ordinary function in this sense. Keeping a function out
has three limits:

- BOLT still reads the function. Its jump table can decide where the table of
  another function ends, and from its instructions BOLT decides whether a call
  to it returns.
- A dump function is replaced even if you keep it out, and so is an import stub
  that an instrumenting run redirects.
- The function to keep out is often not the one that breaks the rule: sometimes
  you must keep out its callers. Each rule says which.

How to name a function:

- A name for `--skip-funcs` is a regular expression that has to match the whole
  name of a function.
- The name of a global function is its symbol as `nm` prints it: `_work` for a C
  function `work`.
- The name of a local function, which `nm` prints with a lowercase `t`, is the
  symbol with a slash and a number: `_work/1`. `--skip-funcs='_work(/[0-9]+)?'`
  matches the global and the local functions of that name.
- BOLT prints no warning for a name that matches no function. With `-v=1`, BOLT
  prints `skipping processing <function> per user request` for each function
  that its selection leaves out, also for one that it leaves out because the
  profile has no data for it.
- Pass the same options to the instrumenting run and to the optimizing run.

(macho-assembly)=
## Hand-Written Assembly at a Glance

| If a routine | Rule | Does it break the rule? | What to do |
| ------------ | ---- | ----------------------- | ---------- |
| changes one of x19 to x28 and does not restore it | [Rule 8](#macho-rule-8) | only if a caller keeps the address of a jump table in that register across the call | restore the register, or see [Rule 8](#macho-rule-8) |
| returns through a helper that it calls (`bl _leave`) | [Rule 12](#macho-rule-12) | yes; see [Rule 12](#macho-rule-12) for when BOLT misjudges it | `b _leave` instead of `bl _leave`, if the helper works when it is branched to |
| changes its return address to continue somewhere else | [Rule 11](#macho-rule-11) | yes, where a caller is moved | pass the data by a pointer, or keep the callers out |
| branches through a table (`br`) | [Rules 6, 7, 9 and 10](#macho-table-branch) | only where BOLT rewrites the branch, or where the branch uses the table of another branch that BOLT rewrites | see [A Branch Through a Table](#macho-table-branch) |
| runs functions on a stack that it allocated | [Rule 5](#macho-rule-5) | only if BOLT uses a branch island, and then if the stack has less than 144 bytes left or the stack pointer is not aligned to 16 bytes; see [Rule 5](#macho-rule-5) | more room on those stacks, and aligned stack pointers; an instrumenting run needs room as well |
| keeps a value in x16 across a branch to another routine or across a call | [Rule 14](#macho-rule-14) | only if a long-jump stub runs in between and BOLT does not see the read; see [Rule 14](#macho-rule-14) | a register that the called code preserves, or save the value |
| loads a constant that lies among its instructions (`ldr x9, Lconst`) | [Rule 1](#macho-rule-1) | no: BOLT detects a PC-relative load in the code that it reads | nothing; BOLT can skip the routine (see {ref}`Functions That BOLT Skips <macho-skipped>`) |
| reads instructions as data, for a checksum or a copy | [Rule 1](#macho-rule-1) | yes, unless BOLT detects the load | see [Rule 1](#macho-rule-1) |
| does none of this | none | this routine shows no issue; the rules for the whole program still apply | nothing for this routine |

A leaf routine like this one shows none of these patterns: it follows the
procedure call standard, uses no stack and no table, has no data among its
instructions, and returns with `ret`.

```asm
_scale_f32:
        dup     v1.4s, v0.s[0]
Lloop:  ldr     q2, [x0]
        fmul    v2.4s, v2.4s, v1.4s
        str     q2, [x0], #16
        subs    x1, x1, #4
        b.hi    Lloop
        ret
```

(macho-library)=
## A Library That You Cannot Judge

If your program links hand-written assembly that you cannot read routine by
routine, take these steps.

**Step 1.** Keep every function of the library out, in both runs, and pass the
three options that make BOLT most careful: `--macho-strict-jump-tables`,
`--macho-reuse-unwind-entries=0` and `--macho-indirect-targets-read-x16=all`.
{doc}`OptimizingMacOS` shows how to build a list of names for
`--skip-funcs-file` from `nm libfoo.a`. That list is an approximation: the
linker can leave out, fold or rename routines of the archive. So compare it with
the symbols of the linked program (`nm prog`), which are the names that BOLT
sees. The list can have names of data, which `nm` also marks with `S` or `s`;
such a name matches no function and does no harm. Then run BOLT with `-v=1` and
check which functions it kept out.

The step covers Rules [6](#macho-rule-6) to [11](#macho-rule-11), 13 and 14
wherever both sides of the problem are in the library: a routine and a caller
that share a private use of registers, a changed return address, or a table.
Code that is kept out keeps its instructions and its distances, so it works with
other code that is kept out as in the input. A compiled function that calls the
library by the procedure call standard takes no part in such a convention. A
function outside the library that does take part, like hand-written code of your
own, has to be kept out as well.

**Step 2.** No search finds the routines that break [Rule 12](#macho-rule-12).
BOLT decides from the instructions of a routine whether a call to it returns,
also for a routine that is kept out, and it prints no list of these decisions.
Where BOLT is wrong, an instrumenting run can leave out the code after the call
in a function that calls the routine, and other checks of BOLT rest on the same
decision in an optimizing run. You can do three things:

- Read the routines of the library that end in a call or a trap, as
  [Rule 12](#macho-rule-12) describes, and change those that return by a call:
  branch to the helper (`b`) instead of calling it.
- Run the instrumented program through tests that call every entry point of the
  library that your program uses: the damage shows when such a call returns.
  This is a check and not a proof: tests that pass do not show that no function
  that calls such a routine is affected.
- If the library can contain such routines, and you can neither change them nor
  keep out every function that calls them ([Rule 12](#macho-rule-12)), do not
  rewrite the program with BOLT, even if these tests pass.

**Step 3.** Look at the lines about branch islands in the output of both runs
([Rule 5](#macho-rule-5) lists them). If one of them has a positive number
before `via branch islands`, or says `via a branch island`, a function that BOLT
redirects that way needs 144 writable bytes below its stack pointer when it is
entered. An instrumenting run needs stack as well, with or without branch
islands: in the tests, 144 bytes at each counter by default, 160 with
`--no-lse-atomics`, and 352 bytes where the target of a call through a pointer
is recorded (see {ref}`What an Instrumenting Run Needs <macho-instr-needs>`). If
the library runs functions on stacks that it allocates, give those stacks that
room. If you cannot change the stacks, keep the functions that run on them out,
in both runs: they then have no branch island and no counters. That does not
remove the branch island of a dump function or of an import stub that BOLT
redirects ([Rule 5](#macho-rule-5)). If you cannot say which functions run on
them, do not instrument the program, and do not rewrite it where BOLT uses
branch islands.

**What the steps do not cover.**

- What the library does as a whole: reading or checking code, changing code, and
  testing return addresses (Rules [1](#macho-rule-1) to [4](#macho-rule-4)).
  Look for that in its documentation and its sources.
- A routine that keeps a value in x16 across a call through a pointer
  ([Rule 14](#macho-rule-14)).

If the library does one of these things and you cannot say where, do not rewrite
the program with BOLT.

(macho-rules-detail)=
## The Rules One by One

(macho-rule-1)=
### Rule 1: No Undetected Read of the Program's Own Code

**Rule.** A program does not read its own code as data in a way that BOLT does
not detect, such as a checksum over the code.

**Applies when.** Always.

**If it is broken.** A redirected function has a branch where its first
instruction was. A program that reads that instruction reads a different value
from the one in the input. The other instructions of the original code keep
their bytes. A dump function, and an import stub that an instrumenting run
redirects, have such a branch as well.

**Example.** A program computes a checksum over its text section at run time and
compares it with a value from the build.

**How to check.** Look for code that reads through the address of a function or
of a code section: self-checks, and code that copies functions. A PC-relative
load of a constant that lies among the instructions (`ldr x9, Lconst`) is not
such a read: BOLT detects it.

**What to do.**

1. Change the code: compute the expected checksum from the file that runs. That
   is the file that BOLT wrote; the instrumented and the optimized program
   differ.
2. Otherwise keep out every function whose bytes the program reads, not the
   function that reads them: BOLT changes no byte of a function that is kept
   out. Do not name a function that is read as the dump function.
3. If the program needs every byte of its code as in the input, do not rewrite
   it with BOLT.

**What BOLT prints.** If BOLT detects a load of the first instruction of a
function, it skips the function with the reason
`a load of its first instruction`. It skips a function without unwind
information for a load of any of its bytes
(`no unwind information and a load of its bytes`).

**What BOLT checks by itself.** BOLT finds a PC-relative load, and a load
through a register if one of the few instructions before it puts the address
into that register. It can miss any other load. For example, it does not see a
load where one function leaves the address in a register and returns, and the
function that is called next loads through that register. So do not count on it.
{ref}`Loads from Code <macho-design-loads>` in {doc}`MachODesign` has the
details.

(macho-rule-2)=
### Rule 2: The Program Does Not Change Its Own Code

**Rule.** A program does not change its own code at run time.

**Applies when.** Always.

**If it is broken.** BOLT assumes that the code in the file is the code that
runs. A change of the original code does not reach the copy, which is the code
that runs. A change of the first instruction can overwrite the branch that
redirects the function.

**Example.** A hooking library replaces the first instructions of a function
while the program runs.

**How to check.** Look for code that makes code writable (`mprotect`,
`vm_protect`), and for libraries that patch functions in place.

**What to do.**

1. Avoid the patch: make the change in the source.
2. Otherwise keep the functions that are changed out, and do not name one of
   them as the dump function. BOLT changes no instruction of such a function, so
   the patch finds the bytes that it expects. BOLT has still drawn conclusions
   about other functions from the bytes that the function has in the file: for
   example that a call to it returns, or where its jump table ends.
3. If the change alters what such a conclusion rests on, or you cannot say which
   functions are changed, do not rewrite the program with BOLT.

**What BOLT prints.** BOLT rejects a file that declares code as writable, with
an error that contains `is in a segment that the program can write`. That is a
code section with bytes in the file, in a segment whose initial or maximal
protection includes `w`. Keeping functions out does not avoid this error.

**What BOLT checks by itself.** Only that declaration: BOLT does not see a
change that the file does not declare.

(macho-rule-3)=
### Rule 3: No Comparison of a Return Address or a Computed Code Address with the Original Code

**Rule.** A program does not compare a return address, or a code address that
its code computed, with an address of the original code. This is the Mach-O form
of BOLT's general requirement "not to rely on code layout properties, such as
function pointer deltas" ({doc}`GettingStarted`).

**Applies when.** Always.

**If it is broken.** The comparison can have a different result from the one in
the input. A call from a copy returns into the copy, so its return address is an
address in `__BOLT`. A pointer to a function keeps the address of the original
code, and comparing two such pointers is not affected.

**Example.** A function checks whether its return address lies between the
addresses of two functions, and BOLT has moved its caller.

**How to check.** Look for code that tests where it was called from: uses of
`__builtin_return_address`, and stack walks whose addresses are compared with
function addresses.

**What to do.**

1. Change the test so that it keeps its meaning. If it asks whether an address
   belongs to the program, accept the addresses of `__BOLT` as well. If it asks
   which function something is, compare pointers to functions.
2. Otherwise keep out the functions that produce the addresses: for a return
   address, the functions that make the call. A call from a function that is
   kept out returns into original code. Keeping out the function that makes the
   comparison does nothing.
3. If you cannot list those functions, do not rewrite the program with BOLT.

(macho-rule-4)=
### Rule 4: The Program Does Not Expect Its Functions Between the Bounds of Its Text Section

**Rule.** A program does not take the bounds of its text section from the linker
(`section$start$__TEXT$__text`, `section$end$__TEXT$__text`, or those of the
`__TEXT` segment) and expect the code of its functions between them.

**Applies when.** Always.

**If it is broken.** The copy of a function is in the `__BOLT` segment, outside
these bounds. A test of a return address against them fails for a call from a
copy.

**Example.** A program finds the frames of its own functions in a backtrace by
testing whether a return address lies between `section$start$__TEXT$__text` and
`section$end$__TEXT$__text`.

**How to check.** Search the sources for `section$start$`, `section$end$`,
`segment$start$`, `segment$end$` and `getsectiondata`, and for code that finds
the same bounds in another way.

**What to do.**

1. Make the test accept the segment `__BOLT` as well. That answers whether an
   address belongs to the program; `__BOLT` also has bytes that are not
   instructions.
2. Otherwise keep out the functions that make the calls whose return addresses
   are tested, as for [Rule 3](#macho-rule-3).
3. If you can do neither, do not rewrite the program with BOLT.

**What BOLT prints.** Nothing for `__TEXT,__text` and for the segment. For
another code section, BOLT can skip the functions of the section with the reason
`code or data with the address of the end of its section`, if it finds that
address in one of the forms that it knows.

**What BOLT checks by itself.** Only that address, and it can find it where the
program means something else.
{ref}`Addresses of Section Ends <macho-design-section-ends>` in
{doc}`MachODesign` has the details.

(macho-rule-5)=
### Rule 5: A Function Entered Through a Branch Island Has 144 Writable Bytes Below Its Stack Pointer

**Rule.** A function that BOLT redirects through a branch island is entered with
the stack pointer aligned to 16 bytes and with at least 144 writable bytes below
it.

**Applies when.** BOLT prints a positive number before `via branch islands` in
one of the first three lines, or the fourth line says `via a branch island` and
not `directly`:

```text
BOLT-INFO: entry redirects: N direct, M via branch islands, P not redirected
BOLT-INFO: Mach-O exit stub redirects: N direct, M via branch islands
BOLT-INFO: Mach-O POSIX _exit stub redirects: N direct, M via branch islands
BOLT-INFO: Mach-O manual dump function <name> at 0x... redirects <how> to a repeatable cumulative profile snapshot
```

The last three lines belong to an instrumenting run.

**If it is broken.** A branch island moves the stack pointer down by 144 bytes
and saves x16 and x17 there. On a stack with less room, the store faults or
overwrites other memory. The store goes through the stack pointer, and AArch64
can fault on a stack pointer that is not aligned.
{ref}`Branch Islands <macho-design-islands>` in {doc}`MachODesign` explains the
144 bytes.

**Example.** A coroutine library calls a function on a private stack of 128
bytes:

```asm
_co_enter:                       ; x0: a function, x1: the top of the stack
        mov     x9, sp
        mov     sp, x1
        stp     x9, x30, [sp, #-16]!
        blr     x0               ; 112 bytes are left: too few for a function
        ldp     x9, x30, [sp], #16   ; that is entered through a branch island
        mov     sp, x9
        ret
```

**How to check.** Look for code that sets the stack pointer itself: coroutine
and fiber libraries, and threads or signal handlers with stacks that the program
allocates. What counts is the room that is left below the stack pointer when a
function is entered, not the size of the stack. Can a function be entered with
less than 144 bytes left, or with a stack pointer that is not a multiple of 16?

**What to do.**

1. Give such stacks enough room, and keep their stack pointers aligned.
2. Otherwise keep out every function that is entered on such a stack: a function
   that is kept out has no branch island. That does not help for a dump function
   or for an import stub that BOLT redirects through a branch island: do not
   call these on such a stack.

An instrumenting run needs room on such stacks even without branch islands: in
the tests, 144 bytes at each counter by default, 160 with `--no-lse-atomics`,
and 352 bytes where the target of a call through a pointer is recorded.
{ref}`What an Instrumenting Run Needs <macho-instr-needs>` has the details.

**Compiler output.** A compiled call enters a function with an aligned stack
pointer. The compiler cannot promise 144 writable bytes: that depends on the
stack.

(macho-table-branch)=
### A Branch Through a Table

Rules 6, 7, 9 and 10 apply only where BOLT rewrites a branch through a jump
table. BOLT treats a branch as a branch through a jump table only if it has the
instructions that a compiler generates for a `switch`:

```asm
adrp  x8, table@PAGE          ; x8: the table register
add   x8, x8, table@PAGEOFF
adr   x9, base                ; x9: the destination register
ldrb  w10, [x8, x0]           ; x0: the index, w10: the scratch register
add   x9, x9, x10, lsl #2
br    x9
```

The `adr`, the load and the `add` must be three consecutive instructions, in
this order, and the table, index, scratch and destination registers must be four
different registers. The load is `ldrb` or `ldrh` for a table of 1-byte or
2-byte elements, which count instructions from `base`. For 4-byte elements,
which are byte offsets from `base`, the load is `ldrsw` and the `add` has no
shift. Up to 64 instructions can lie between the `add` and the `br`. The table
has to lie in a section that the program cannot write, by the maximum protection
of its segment as well, and not among the instructions of a function.

BOLT does not treat any other branch through a register as a branch through a
jump table, and rewrites no table for it. If the function of such a branch
reaches BOLT's check of its control flow, BOLT skips it with the reason
`unsupported control flow`, unless it treats the `br` as a tail call through a
pointer: in a function that is one block, or in a block that restores the link
register from the stack. An earlier check can skip the function with a different
reason. BOLT reads a table that lies among the instructions of a function as
instructions; in the tests it skipped such a function (`cannot be disassembled`,
or `no unwind information and a load of its bytes`). A table of code addresses,
as a computed `goto` in C uses, is not a jump table in this sense.

In a moved function, the copy gets a new table. The original code keeps the
original table. If BOLT cannot work out a table of a function, it skips the
function with the reason `jump table that could not be analyzed`.

**Applies when.** BOLT prints this line if it analyzed such a branch; a complete
run without the line rewrote none:

```text
BOLT-INFO: N jump tables in M functions were analyzed, the limit of the index gives the number of entries of P of them
```

If P is smaller than N, BOLT inferred where some tables end
([Rule 7](#macho-rule-7)). The line counts the tables before BOLT finally
decides which functions get a copy.

**How to check.** List the branches through a register in your assembly (`br`).
For each one, ask:

- Does it have the instructions above? If not, BOLT does not rewrite it; it can
  still be the second user of a table that another branch uses
  ([Rule 9](#macho-rule-9)).
- Is the index bounded before the load in a way that BOLT recognizes? That is a
  comparison with a constant and a conditional branch with an unsigned
  condition, like `cmp x0, #7` and `b.hi`, or a mask, like `and x0, x0, #7`.
  BOLT looks for the bound in the instructions before the load and stops at a
  call. Without a bound that BOLT recognizes, [Rule 7](#macho-rule-7) applies.
- Does any other code use the same table, or form the address of one of its
  elements? That is the question of Rules [7](#macho-rule-7) and
  [9](#macho-rule-9).
- Does any code read the destination register or the scratch register after the
  branch: a caller, or code that is reached through a pointer? That is the
  question of [Rule 6](#macho-rule-6).
- Does the check compare a W register while the load uses the X register? That
  is the question of [Rule 10](#macho-rule-10).

**What to do.**

1. Change the code: bound the index in a form that BOLT recognizes, on the
   register that the load uses, and give every branch a table of its own. That
   settles Rules 7, 9 and 10, not [Rule 6](#macho-rule-6).
2. Otherwise keep out every function that uses the table, and pass
   `--macho-strict-jump-tables`. With this option BOLT rewrites a table only if
   it recognizes a bound of its index, and skips the other functions that have
   tables. Keeping the functions out is not enough without the option: BOLT
   reads the table of a function that is kept out to find where the table of
   another function ends.
3. Where only [Rule 6](#macho-rule-6) is in doubt, pass
   `--macho-exact-jump-tables` instead of keeping the function out: at every
   branch that BOLT rewrites, the copy then leaves the destination register and
   the scratch register with the values of the input.
4. If you cannot find every user of a table, do not rewrite the program with
   BOLT.

The two options do not change what BOLT assumes for Rules 8, 9 and 10.

**What BOLT checks by itself.** BOLT skips a function whose table it cannot
bound, or whose table has a second user that it recognizes. It catches the plain
cases; do not count on it. {ref}`Jump Tables <macho-design-jump-tables>` in
{doc}`MachODesign` says how.

**Compiler output.** In test programs that Clang 21 and Clang 24 compiled at
`-O2`, BOLT recognized the branch of a `switch` and the bound of its index.
Compilers lower a `switch` that way: they bound the index before the branch, or
have shown that it is in range, and form no address inside the table. BOLT moved
no function with a computed `goto` that was tried: it skipped each one with the
reason `pointer in data to an address inside the function`, and every rewritten
program ran like its input. A branch through label offsets without such a
pointer was not observed; it could have the instructions above.

(macho-rule-6)=
#### Rule 6: No Code Relies on the Registers of a Table Branch Beyond the Calling Convention

**Rule.** After a branch through a jump table that BOLT rewrites, no code reads
the destination register or the scratch register of the branch in a place where
the calling convention makes their values undefined. These places are: a caller
after the function has returned, a function that is reached through a pointer,
and a function of another library. A value that the calling convention defines
there, like an argument or a result, is not meant.

**If it is broken.** The branch of the copy computes its destination from a new
table, so it can leave other values in the two registers, and code that reads
them gets these values.

**Example.** A hand-written function returns from a case of its table branch,
and its caller then reads the scratch register:

```asm
        bl      _classify        ; branches through a table with x9 and w10
        add     x0, x0, x10      ; reads the element that _classify loaded
```

**What BOLT prints.** With `-v=1`, one line for each branch at which the copy
keeps a value of the input:

```text
BOLT-INFO: the jump table branch at 0x... in <function> leaves the value of the input in <register>
```

BOLT keeps the value where it finds a reader in the function, or in code of the
program that the function calls or branches to directly. Where BOLT cannot show
that no code reads a register, the copy gives the register the value that the
input gives it. The line shows where BOLT kept a value; it does not show that no
other code reads the registers.

**Compiler output.** Compiled code that follows the procedure call standard does
not read these registers in those places; a private convention between assembly
functions can.

(macho-rule-7)=
#### Rule 7: A Jump Table Without a Recognized Bound Is Used Only Inside the Bounds That BOLT Infers

**Rule.** Where BOLT recognizes no bound of the index of a jump table, no code
forms an address inside the table, not even code that never runs, and the
program uses only the elements inside the bounds that BOLT infers for the table.
BOLT infers that such a table ends before the start of the next table, before
the end of its section, or before the first value that does not lead to an
instruction of the function. An element with an index below 0 is outside these
bounds, and so is the element at the inferred end. The inferred end relies on
the start of the next table: BOLT reads a table of 16 elements that four other
words follow as a table of 20. The elements that the program uses still lead to
their cases; with `--macho-strict-jump-tables`, BOLT skips such a function.

**If it is broken.** The table of the copy has the elements inside the inferred
bounds and no others, so with an index outside them the copy branches to a wrong
address. An address inside a table can cut the table short: if another branch
with the instructions above has that address as its table, even a branch that
never runs, the first table can end there for BOLT. That happens if BOLT
confirms the start of the other table; if it cannot, it can skip the function of
the first table instead.

**Example.** `_first` has no bound of its index, and `_other` has a table branch
that never runs:

```text
_first: adrp    x8, Ltable@PAGE          ; a table of four elements
        add     x8, x8, Ltable@PAGEOFF
        adr     x9, Lcase0
        ldrsw   x10, [x8, x0, lsl #2]    ; no bound of x0 before the load
        add     x9, x9, x10
        br      x9
        ...
_other: cbz     x1, Lcommon              ; always taken when the program runs
        adrp    x8, Ltable@PAGE
        add     x8, x8, Ltable@PAGEOFF+8 ; the third element of Ltable
        adr     x9, Lbase
        ldrsw   x10, [x8, x0, lsl #2]
        add     x9, x9, x10
        br      x9
```

In a test, BOLT gave the copy of `_first` a table of two elements.

**What BOLT prints.** With `--macho-strict-jump-tables`, or where BOLT can infer
no end either, BOLT skips the function. `-v=1` prints a line for the branch,
which starts with `cannot use the jump table` or
`cannot analyze the jump table`:

```text
BOLT-INFO: cannot use the jump table of the branch at 0x... in <function>: the size of the table is not known
```

(macho-rule-9)=
#### Rule 9: No Unrecognized Branch Shares a Rewritten Jump Table

**Rule.** No second branch uses the jump table of a branch that BOLT rewrites,
unless BOLT recognizes that second branch.

**If it is broken.** A second branch that uses the original table from original
code still works: the table and the code stay where they are. The danger is a
branch in a copy that runs with a different address in its table register from
the one that BOLT inferred. That branch uses a table that BOLT wrote for another
address, and goes to a wrong address.

**Example.** A function branches through a jump table with the instructions
above. A second sequence in hand-written code loads the address of the same
table from memory and branches through it:

```asm
        ldr     x8, [x19, #16]       ; the address of a table, from memory
        adr     x9, Lbase
        ldrb    w10, [x8, x0]
        add     x9, x9, x10, lsl #2
        br      x9
```

**What BOLT checks by itself.** BOLT does not replace a table for a branch if it
finds a second branch that can use the table. This is a precaution, not a proof
that a table has one user.

(macho-rule-10)=
#### Rule 10: A 32-Bit Check of the Index Also Bounds the Index of the Load

**Rule.** Where the code checks only the low 32 bits of the index of a jump
table, the load from the table uses only these 32 bits, or bits 63 to 32 of the
register are zero.

**If it is broken.** The index passes the check and is still outside the table.
The copy then loads from outside its new table and branches to a wrong address.

**Example.** The check compares 32 bits, and the load uses 64:

```asm
        cmp     w0, #7
        b.hi    Ldefault
        ...
        ldrb    w10, [x8, x0]        ; x0 can be 0x100000003
```

**What to do.** Load with the register that the check compared
(`[x8, w0, uxtw]`), or clear the upper bits before the load (`mov w0, w0`).
`--macho-strict-jump-tables` does not help: BOLT accepts a check of 32 bits as a
bound of the index.

**Compiler output.** An instruction that writes a W register clears bits 63 to
32 of the X register, and an index that is extended with `uxtw` ignores them. So
compiled code that checks `wN` normally loads with an index whose upper bits are
zero or unused. A comparison of `wN` alone does not clear them.

(macho-rule-8)=
### Rule 8: The Address of a Jump Table That a Function Keeps in a Register Survives Its Calls

**Rule.** Where a function keeps the address of a jump table in a register
across a call, the call returns with that register unchanged. BOLT relies on
this for the registers x19 to x28, which a called function has to restore, and
does not look at the called code.

**Applies when.** BOLT rewrites a branch through a jump table (see [A Branch
Through a Table](#macho-table-branch)) in a function that sets the table
register before a call and branches after it. BOLT prints nothing that tells you
whether a function does this.

**If it is broken.** In the input, the branch after the call uses the address
that the called routine left in the register. In the copy, it uses the table
that BOLT wrote for the address that the register had before the call, and
branches to a wrong address.

**Example.** The called routine chooses the table:

```asm
_prior: adrp    x21, Ltable_a@PAGE
        add     x21, x21, Ltable_a@PAGEOFF
        bl      _choose              ; sets x21 to the address of Ltable_b
        adr     x9, Lbase
        ldrb    w10, [x21, x0]       ; the input reads Ltable_b here
        add     x9, x9, x10, lsl #2
        br      x9
```

**Is the input already wrong?** A routine that changes one of x19 to x28 without
restoring it breaks the procedure call standard. A caller that follows the
standard and has a value in that register across the call misbehaves before
BOLT: fix the routine. The rule matters for a caller that knows of the change:
hand-written code as in the example, or compiled code with a convention of its
own, like the x21 of a Swift function that can throw.

**How to check.** Find the routines that write one of x19 to x28 and return
without restoring it. Then look at every function that calls them, directly or
through a wrapper: does it branch through a jump table whose address is in that
register after the call?

**What to do.**

1. Change the code: form the address of the table after the call, or let the
   routine return it in a result register.
2. Otherwise keep out every function that branches through a table after such a
   call, also where a wrapper lies between the function and the routine. Keeping
   the routine out does nothing.
3. If you cannot find these functions, do not rewrite the program with BOLT.

**Compiler output.** Two kinds of compiled code change such a register: a Swift
function that can throw returns its error in x21, and outlined code can write a
register that its callers do not need. A compiler does not keep the address of a
table in the register across such a call.

(macho-rule-11)=
### Rule 11: No Code Changes a Return Address to Return Somewhere Else

**Rule.** A function that returns to its caller returns to the instruction after
the call: no code changes the return address, in the link register or where the
function saved it, in order to return somewhere else.

**Applies when.** Always.

**If it is broken.** BOLT treats what follows a call as the next instruction of
the caller. In the copy of the caller, what follows the call can differ from the
input, so the changed return address leads to a wrong address. Data after a call
is treated as instructions.

**Example.** A routine reads a word of data that follows the call, and returns
after it:

```asm
        bl      _print_inline
        .long   0x12345678           ; data that follows the call
        ...
_print_inline:
        ldr     w0, [x30], #4        ; reads the data, moves the return address
        ...
        ret
```

**How to check.** Look for a routine that reads or changes its return address:
one that uses x30 for anything but the return, or that changes the place where
it saved x30. Saving and restoring x30 does not break the rule, nor does signing
and checking it. Neither does an exception, a `longjmp` or a coroutine switch:
the code that implements them restores a saved program counter by a convention
of its own.

**What to do.**

1. Change the interface: pass the data by a pointer.
2. Otherwise keep out the routine and every function that calls it, also one
   that reaches it through a wrapper or a pointer. Keeping only the routine out
   does nothing for a caller that is moved.
3. If you cannot list the callers, do not rewrite the program with BOLT.

**Compiler output.** A compiled call returns to the instruction after it.

(macho-rule-12)=
### Rule 12: A Function Does Not Return by a Call

**Rule.** A function does not return by a call: neither by a call to a helper
that removes the function's frame and returns to the function's caller, at the
address that the function saved, nor by a call to its own return address.

**Applies when.** Always.

**If it is broken.** BOLT decides from the instructions of a function whether a
call to it returns, and it can mistake such a function for one that does not
return. It then assumes that the code after a direct call to the function is
never reached from that call. An instrumenting run can leave that code out of
the copy of the caller, so that the instrumented program runs into other code
when the function returns. BOLT's checks for jump tables, for the reuse of
unwind entries and for x16 rest on the same decision, so an optimizing run is
not safe from it either.

**Example.** `_op_sub` returns through `_leave`:

```asm
_op_sub:
        stp     x29, x30, [sp, #-16]!
        sub     x0, x0, x1
        bl      _leave               ; returns to the caller of _op_sub
        brk     #1                   ; never reached
_leave: ldp     x29, x30, [sp], #16
        ret
```

**How to check.** Read the routine the way BOLT does. BOLT can treat a routine
as one that does not return only if all of this holds:

- It has no `ret` and no `br`, in any of their forms, and no `blr x30`.
- Each of its conditional branches (`b.eq` and the like, `cbz`, `cbnz`, `tbz`,
  `tbnz`) goes to an instruction of the routine and is not its last instruction.
- Its last instruction is a trap (`udf`, or a `brk` other than `brk #0xf000`), a
  `bl` or a `b`.
- The code that it ends in does not return either: the target of a `bl` that is
  its last instruction, and of every `b` that leaves it. BOLT applies the same
  test to that code; for a function of another library, it goes by a list of
  names such as `abort`.

This list is a screening test, not BOLT's complete test: other instructions also
make BOLT assume that a call to the routine can return, for example an
authenticated call through x30 (`blraaz x30`).

Three things mislead a reader of a disassembly:

- A conditional branch inside the routine does not make it a routine that
  returns.
- `nop`s and zero words after the routine are padding, not its last instruction.
- If a call goes to a veneer of the linker (`adrp`, `add`, `br`), BOLT judges
  the code that the veneer branches to.

BOLT treats `_op_sub` above as a function that does not return; without the
`brk` it does not, because `_leave` has a `ret`. BOLT prints no list of these
decisions. {ref}`Calls That Do Not Return <macho-design-noreturn>` in
{doc}`MachODesign` has the complete test.

**What to do.**

1. Change the code: branch to the helper (`b _leave`) instead of calling it, if
   the helper works when it is branched to. A function that branches to code
   which returns for it keeps the rule.
2. Otherwise keep out every function that calls such a function directly, also
   through a veneer or through a function that ends in it. A call through a
   pointer is not affected. Keeping the function itself out does nothing: BOLT
   reads its instructions all the same.
3. Run the instrumented program through tests in which each of these calls
   returns: the damage shows when the call returns. This is a check and not a
   proof: tests that pass do not show that you found every such call.
4. If you cannot find these functions or their callers, do not rewrite the
   program with BOLT, even if such tests pass.

**Compiler output.** A compiled function that returns does so with a return
instruction, of its own or of code that it branches to. That holds for tail
calls, and for the shared epilogue helpers of size-optimized code.

(macho-rule-13)=
### Rule 13: Where Unwind Entries Are Reused, No Hidden Entry into Original Code Unwinds

**Rule.** Where BOLT reuses entries of the unwind table, a program does not
enter the original code of a moved function after its first instruction in a way
that the file does not show, and then unwind from that code.

**Applies when.** BOLT prints this line:

```text
BOLT-INFO: the plan of the unwind table reuses the table entries of N moved functions: BOLT expects their original code not to run
```

BOLT tries the reuse only if the unwind table has no room for an entry for every
copy; {ref}`Header Padding <macho-padding>` says when that is.

**If it is broken.** Original code that is entered this way still has its
instructions. Its unwind information is that of the code before it, or none. An
exception that is thrown through it can terminate the program, and a backtrace
can show a wrong caller or stop there.

**Example.** BOLT moves a function and reuses its entry of the unwind table. A
runtime library then resumes the function through a 32-bit relative pointer in
its data, which leads into the middle of the original code, and that code throws
an exception.

**How to check.** Look for code that continues inside a function at an address
that it computes: assembly that branches to an address from a table of offsets,
and runtime libraries that resume code through relative pointers.

**What to do.** Pass `--macho-reuse-unwind-entries=0`: BOLT then reuses no
entry. Linking with more header padding can make the reuse unnecessary, because
a table that has room for every entry keeps the entries of the original code;
only the line above tells whether a run reused entries.

**What BOLT checks by itself.** BOLT reuses the entry of a function only if it
finds no other way into the original code of the function: no symbol, pointer,
branch or address that leads into it after its start. It does not find an
address that the program computes from an offset in its data.
{ref}`Reusing Entries <macho-design-reuse>` in {doc}`MachODesign` has the
complete conditions.

**Compiler output.** Compiled code has addresses inside functions that BOLT
finds, like landing pads and the destinations of jump tables, and some that it
does not find, like relative pointers in Swift metadata. Such an address breaks
the rule only if the program enters the original code through it and unwinds
from there.

(macho-rule-14)=
### Rule 14: No Value in x16 Has to Survive a Far Branch, Also Across a Call

**Rule.** In a program whose copies can be far from the code that they branch
to, no code relies on a value in x16 across a branch from one function to
another, or across a call, in a way that BOLT does not follow.

**Applies when.** The copies can end more than 128 MiB after the first code
section of the program. That distance is not the size of the file. With `-v=2`,
BOLT can print an upper estimate of the address at which the copies end:

```text
BOLT-INFO: bounds of the room for all functions: N entries, M of them of functions that are skipped because a branch could need a stub; new code of P bytes that ends at 0x...
```

Subtract the address of the first code section of the program, which `otool -l`
prints, from that address. If BOLT does not print the line, assume that the rule
applies. The line `Inserted N stubs` does not answer the question: it also
counts stubs that do not change x16.

**If it is broken.** Where a branch from a copy to another function is far, BOLT
inserts a long-jump stub, and the stub changes x16, as the ABI allows a linker
to do. Code that reads x16 after such a branch gets the address that the stub
loaded. A far call from a copy to code of the program changes neither x16 nor
x17; a far call to an import stub goes through a long-jump stub.

**Example.** `_f` keeps a value in x16 across a call, and the copy of `_g` runs
a long-jump stub:

```asm
_f:     mov     x16, #7
        blr     x8                   ; calls _g through a pointer
        add     x0, x0, x16          ; wrong if a long-jump stub ran in between
        ...
_g:     ...
        b       _h                   ; far in the copy of _g: a long-jump stub
```

**How to check.** Look for assembly that reads x16 without setting it first.
Does the value come from a function that branches to this code, or from before a
call that this code made, also a call to a function of another library?

**What to do.**

1. Change the code: keep the value in a register that the called code preserves,
   or save it around the call.
2. Otherwise keep out every function on the way from the code that sets x16 to
   the code that reads it: a function that is kept out gets no long-jump stub.
   For a value that is read after a call, these are the caller, the called
   function and everything that it calls or branches to.
3. Pass `--macho-indirect-targets-read-x16=all`: BOLT then assumes that code
   which is reached through `br` or `blr` reads x16. The option does not find a
   caller that keeps a value in x16 across a call through a pointer.
4. If you cannot list these functions, do not rewrite the program with BOLT.

**What BOLT prints.** BOLT skips a function for which it finds a reader of x16,
with one of these reasons:

- `branch to code that can read x16, which a long-jump stub changes`
- `a caller can read x16 after the call, and a long-jump stub changes x16`

**What BOLT checks by itself.** BOLT follows direct branches and direct calls,
and stops at a branch or a call through a register.
{ref}`Values in x16 <macho-design-x16>` in {doc}`MachODesign` has the details.

**Compiler output.** Code that follows the procedure call standard does not pass
a value in x16 to a function that it branches to. Assembly code can.
