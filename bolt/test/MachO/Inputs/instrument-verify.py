"""Verify the output as written, without re-signing or repairing it."""

import subprocess
import sys
from pathlib import Path


def verify(path):
    subprocess.run(["codesign", "--verify", "--strict", path], check=True)
    r = subprocess.run(
        ["xcrun", "dyld_info", "-validate_only", path],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    # dyld_info can print a validation error and return zero. On success it
    # prints nothing, or just the file name and architecture as a banner.
    banners = {f"{p} [arm64]:" for p in (path, Path(path).name)}
    if r.returncode or any(
        s.strip() not in banners for s in r.stdout.splitlines() if s.strip()
    ):
        sys.exit(f"dyld_info -validate_only {path} (exit {r.returncode}):\n{r.stdout}")


if __name__ == "__main__":
    for image in sys.argv[1:]:
        verify(image)
