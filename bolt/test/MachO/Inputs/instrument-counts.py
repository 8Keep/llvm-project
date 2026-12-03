"""Check the *input* blr's offset, its unique named target, and loop flow."""

import re
import sys
from pathlib import Path


dis = Path(sys.argv[1]).read_text()
loop = re.search(r"^([0-9a-f]+) <_run_loop>:\n(.*?)(?=\n\n|\Z)", dis, re.M | re.S)
(base, body) = loop.groups()
(site,) = re.findall(r"^\s*([0-9a-f]+):\s+blr\s", body, re.M)
offset = int(site, 16) - int(base, 16)

# Offsets are hexadecimal; mispredictions and execution counts are decimal.
# Check every row, not just a substring of one (e.g. 17 must not match 170).
edges = []
for line in Path(sys.argv[2]).read_text().splitlines():
    m = re.fullmatch(
        r"([01]) (\S+) ([0-9a-f]+) ([01]) (\S+) ([0-9a-f]+) (\d+) (\d+)", line
    )
    if not m:
        sys.exit(f"not a canonical branch record: {line!r}")
    sf, src, so, df, dst, do, misses, count = m.groups()
    edges.append(
        ((sf, src, int(so, 16)), (df, dst, int(do, 16)), int(misses), int(count))
    )

call = ("1", "_run_loop", offset)
leaf = ("1", "_red_leaf", 0)
# Check both sides: no extra [unknown] caller balancing the same 17 entries,
# no duplicate edge, no second target (known or unknown) at the callsite.
actual = [e for e in edges if e[0] == call or e[1] == leaf]
if actual != [(call, leaf, 0, 17)]:
    sys.exit(f"expected one {call} -> {leaf} edge of weight 17, got {actual}")
backedges = [n for a, b, _, n in edges if a[:2] == b[:2] == call[:2] and b[2] < a[2]]
if backedges != [16]:
    sys.exit(f"expected the loop's single backedge to have weight 16, got {backedges}")
