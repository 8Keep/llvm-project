"""Check PID ownership and the inherited counts after a non-exec Darwin fork."""

import re
import struct
import subprocess
import sys
from pathlib import Path

image, prefix, mode = sys.argv[1:]
root = Path(prefix)
if root.exists():
    root.unlink()
for p in root.parent.glob(root.name + ".*.fdata"):
    p.unlink()
p = subprocess.Popen([image], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
out, err = p.communicate(timeout=15)
assert p.returncode == 3 and not err and len(out) == 4, (p.returncode, out, err)
(child,) = struct.unpack("=i", out)
assert child > 0 and child != p.pid
assert not root.exists(), root
paths = set(root.parent.glob(root.name + ".*.fdata"))
if mode == "default":
    assert not paths, paths
    sys.exit(0)

files = {pid: Path(f"{prefix}.{pid}.fdata") for pid in (p.pid, child)}
assert paths == set(files.values()), paths
for pid, path in files.items():
    rows = {}
    for l in path.read_text().splitlines():
        m = re.fullmatch(r"1 (_(?:parent|child)_mark) [0-9a-f]+ 1 _mark 0 0 (\d+)", l)
        if m:
            assert m[1] not in rows, l
            rows[m[1]] = int(m[2])
    expected = (
        {"_parent_mark": 2} if pid == p.pid else {"_parent_mark": 1, "_child_mark": 1}
    )
    assert rows == expected, (pid, rows, expected)
