"""Print the room that a run of llvm-bolt says to link the input with.

usage: headerpad-value.py [--none] LOG...

LOG is what llvm-bolt printed, on either stream. A run names one value of
the linker option -Wl,-headerpad in all of its messages: print it, without
a line end. Fail if the logs name no value or more than one. With --none,
fail if the logs name the option at all.
"""
import re
import sys
from pathlib import Path

args = sys.argv[1:]
expect_none = args[:1] == ["--none"]
values = set()
mentions = 0
for log in args[expect_none:]:
    text = Path(log).read_text(errors="replace")
    mentions += text.count("-Wl,-headerpad")
    found = re.findall(r"-Wl,-headerpad,(0x[0-9a-f]+)", text)
    if len(found) != text.count("-Wl,-headerpad"):
        sys.exit(f"{log} names the option without a value")
    values.update(found)
if expect_none:
    if mentions:
        sys.exit(f"the run names a value: {sorted(values)}")
elif len(values) != 1:
    sys.exit(f"the run names {len(values)} values: {sorted(values)}")
else:
    sys.stdout.write(values.pop())
