"""Every simultaneous exit run must leave a fresh, complete indirect profile."""

import re
import subprocess
import sys
from pathlib import Path

image, path = sys.argv[1], Path(sys.argv[2])
for attempt in range(12):
    if path.exists():
        path.unlink()
    result = subprocess.run([image], capture_output=True, timeout=15)
    assert (result.returncode, result.stdout, result.stderr) == (3, b"", b""), result
    counts = {}
    for line in path.read_bytes().splitlines():
        row = re.fullmatch(
            rb"([01]) (\S+) ([0-9a-f]+) ([01]) (\S+) ([0-9a-f]+) (\d+) (\d+)",
            line,
        )
        assert row, (attempt, line)
        if (
            row[1] == row[4] == b"1"
            and row[2] == b"_runner"
            and row[5] == b"_tick"
            and int(row[6], 16) == 0
        ):
            assert row[3] not in counts, (attempt, line)
            counts[row[3]] = int(row[8])
    # Three distinct indirect call sites, reached once per worker thread.
    assert sorted(counts.values()) == [2, 2, 2], (attempt, counts)
