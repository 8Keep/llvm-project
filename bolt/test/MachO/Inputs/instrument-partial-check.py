"""Check the profile of a program that llvm-bolt instrumented in part.

usage: instrument-partial-check.py LOG PROFILE SYMBOLS

LOG is what llvm-bolt printed with -v=2: it names the functions that are
skipped because the unwind table has no room for their new code. They have
no counters: no record of the profile starts in one of them. A call to one
of them from a function with counters is counted in the caller, and the
profile has such calls from _main. SYMBOLS is what llvm-nm -n prints for the
input: every record names two instructions of its functions.
"""
import re
import sys
from pathlib import Path

without_counters = set(
    re.findall(
        r"^BOLT-INFO: (\S+) is skipped: no room in the unwind table$",
        Path(sys.argv[1]).read_text(),
        re.M,
    )
)
if not without_counters:
    sys.exit("the log names no function without room in the unwind table")
if "_main" in without_counters:
    sys.exit("_main has no counters")

# The functions of the program are the symbols of its code, each as large
# as the distance to the next one.
symbols = [
    (int(address, 16), name)
    for address, kind, name in re.findall(
        r"^([0-9a-f]+) ([Tt]) (\S+)$", Path(sys.argv[3]).read_text(), re.M
    )
    if name != "__mh_execute_header"
]
sizes = {
    name: following - address
    for (address, name), (following, _) in zip(symbols, symbols[1:])
}
# The last function of the program is one instruction at least.
sizes[symbols[-1][1]] = 4


def check_instruction_offset(line, name, offset):
    if name not in sizes:
        sys.exit(f"not a function of the program: {name!r} in {line!r}")
    if int(offset, 16) % 4 or int(offset, 16) >= sizes[name]:
        sys.exit(f"not an instruction of {name}: {offset!r} in {line!r}")


sources = set()
called_by_main = set()
for line in Path(sys.argv[2]).read_text().splitlines():
    m = re.fullmatch(
        r"([01]) (\S+) ([0-9a-f]+) ([01]) (\S+) ([0-9a-f]+) (\d+) (\d+)", line
    )
    if not m:
        sys.exit(f"not a canonical branch record: {line!r}")
    if m.group(1) == "1":
        check_instruction_offset(line, m.group(2), m.group(3))
        sources.add(m.group(2))
    if m.group(4) == "1":
        check_instruction_offset(line, m.group(5), m.group(6))
    if (m.group(1), m.group(2), m.group(4)) == ("1", "_main", "1"):
        if m.group(6) == "0" and int(m.group(8)):
            called_by_main.add(m.group(5))
wrong = sorted(sources & without_counters)
if wrong:
    sys.exit(f"records start in functions without counters: {wrong}")
if not called_by_main & without_counters:
    sys.exit("no call from _main of a function without counters")
if not called_by_main - without_counters - {"_main"}:
    sys.exit("no call from _main of a function with counters")
