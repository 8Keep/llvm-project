"""Checks for instrument-exit-stub.*.

  layout OBJDUMP INPUT OUTPUT [STUB...]
      The stubs named (as in the symbol table, e.g. _exit) are the only
      entries of __TEXT,__stubs that differ between INPUT and OUTPUT. The stub
      of POSIX _exit (__exit) is never one of them. OUTPUT imports exactly
      what INPUT imports: same undefined symbols, same indirect symbols, same
      bind records.

  profile FDATA [CALLER:CALLEE=COUNT...] [--never FUNCTION...]
      Every row is a canonical branch record and no row repeats. The calls
      between the functions that the arguments name are exactly the ones
      listed, with these counts summed over call sites. A --never function
      is in no row at all.
"""

import re
import subprocess
import sys
from pathlib import Path


def dump(objdump, path, *flags):
    text = subprocess.check_output([objdump, "--macho", *flags, path], text=True)
    return text.split("\n", 1)[1]  # Drop the line with the file name.


def section(headers, segname, sectname):
    m = re.search(
        rf"sectname {sectname}\n\s+segname {segname}\n\s+addr (0x[0-9a-f]+)\n"
        rf"\s+size (0x[0-9a-f]+)\n\s+offset (\d+)\n",
        headers,
    )
    return (int(m[1], 16), int(m[2], 16), int(m[3])) if m else None


def stubs(objdump, path):
    """Name -> (address, bytes) for every entry of __TEXT,__stubs."""
    addr, size, offset = section(
        dump(objdump, path, "--private-headers"), "__TEXT", "__stubs"
    )
    table = re.search(
        r"Indirect symbols for \(__TEXT,__stubs\) (\d+) entries\naddress +index name\n"
        r"((?:0x[0-9a-f]+ +\d+ \S+\n)+)",
        dump(objdump, path, "--indirect-symbols"),
    )
    entries = re.findall(r"(0x[0-9a-f]+) +\d+ (\S+)\n", table[2])
    assert len(entries) == int(table[1]) and size == 12 * len(entries), path
    data = Path(path).read_bytes()
    result = {}
    for address, name in entries:
        begin = offset + int(address, 16) - addr
        assert name not in result, f"{path}: two stubs for {name}"
        result[name] = (int(address, 16), data[begin : begin + 12])
    return result


def layout(objdump, source, output, expected):
    old, new = stubs(objdump, source), stubs(objdump, output)
    if {n: a for n, (a, _) in old.items()} != {n: a for n, (a, _) in new.items()}:
        sys.exit("the stubs or their indirect symbols changed")
    changed = sorted(n for n in old if old[n][1] != new[n][1])
    if changed != sorted(expected):
        sys.exit(f"stubs rewritten: {changed}, expected: {sorted(expected)}")
    if "__exit" in changed:
        sys.exit("the stub of POSIX _exit was rewritten")

    for flags in (
        ("--syms",),
        ("--indirect-symbols",),
        ("--bind", "--lazy-bind", "--weak-bind"),
        ("--dyld-info",),
    ):
        before, after = dump(objdump, source, *flags), dump(objdump, output, *flags)
        if flags == ("--syms",):
            before, after = (
                sorted(re.findall(r"\*UND\* (\S+)", t)) for t in (before, after)
            )
        elif flags == ("--indirect-symbols",):
            # New local symbols move the undefined ones: compare the names.
            before, after = (
                re.sub(r"(?m)^(0x[0-9a-f]+) +\d+ ", r"\1 ", t) for t in (before, after)
            )
        if before != after:
            sys.exit(f"llvm-objdump {' '.join(flags)} differs: the imports changed")


def profile(path, arguments):
    never = []
    if "--never" in arguments:
        split = arguments.index("--never")
        arguments, never = arguments[:split], arguments[split + 1 :]
    expected = {}
    for argument in arguments:
        m = re.fullmatch(r"(\S+):(\S+)=(\d+)", argument)
        expected[m[1], m[2]] = int(m[3])
    named = {n for pair in expected for n in pair}

    calls, seen = {}, set()
    for line in Path(path).read_text().splitlines():
        m = re.fullmatch(
            r"([01]) (\S+) ([0-9a-f]+) ([01]) (\S+) ([0-9a-f]+) (\d+) (\d+)", line
        )
        if not m:
            sys.exit(f"not a canonical branch record: {line!r}")
        if m.groups()[:6] in seen:
            sys.exit(f"duplicate row: {line!r}")
        seen.add(m.groups()[:6])
        # Local symbols get a numeric suffix: _name/1.
        source, target = (re.sub(r"/\d+$", "", m[i]) for i in (2, 5))
        for function in never:
            if function in (source, target):
                sys.exit(f"{function} must not be in the profile: {line!r}")
        if (
            source in named
            and target in named
            and source != target
            and int(m[6], 16) == 0
        ):
            calls[source, target] = calls.get((source, target), 0) + int(m[8])
    if calls != expected:
        show = lambda d: ", ".join(f"{a}:{b}={n}" for (a, b), n in sorted(d.items()))
        sys.exit(f"calls in {path}:\n  {show(calls)}\nexpected:\n  {show(expected)}")


if __name__ == "__main__":
    if sys.argv[1] == "layout":
        layout(sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5:])
    elif sys.argv[1] == "profile":
        profile(sys.argv[2], sys.argv[3:])
    else:
        sys.exit(__doc__)
