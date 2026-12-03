"""Check the rewrite against the unwind sections the linker actually produced."""

import re
import subprocess
import sys
from pathlib import Path


source, image, destination, bolt = sys.argv[1:5]
# Definitions for FileCheck: the instructions of the signing key of the image.
definitions = sys.argv[5:]
sections = subprocess.check_output(
    ["llvm-objdump", "--macho", "--private-headers", image], text=True
)
text_sections = set(re.findall(r"(?m)^[ \t]*sectname (\S+)\n[ \t]*segname __TEXT[ \t]*$", sections))
if "__text" not in text_sections:
    sys.exit("no __TEXT,__text section:\n" + sections)
prefix = "DWARF" if "__eh_frame" in text_sections else "COMPACT"
if prefix == "COMPACT" and "__unwind_info" not in text_sections:
    sys.exit("no __TEXT,__unwind_info for the compact case:\n" + sections)
out = Path(destination)
if out.exists():
    sys.exit("unexpected pre-existing output: " + destination)
run = subprocess.run([bolt, image, "-o", destination, "-v=2"],
                     stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
status = f"exit {run.returncode}, {'wrote output' if out.is_file() else 'no output'}\n"
observed = status.encode() + run.stdout
if out.is_file():
    observed += subprocess.check_output(["llvm-objdump", "-d", "--mattr=+pauth", destination])
subprocess.run(["FileCheck", source, "--check-prefix=" + prefix] + definitions,
               input=observed, check=True)
