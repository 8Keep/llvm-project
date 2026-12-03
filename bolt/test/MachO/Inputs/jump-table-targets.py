"""Print the instructions that the entries of the jump tables of a function
that BOLT emitted lead to.

usage: jump-table-targets.py <Mach-O file> <llvm-objdump -d output> <function>
           <number of entries of table 0> [<number of entries of table 1> ...]
"""

import re
import struct
import sys
from pathlib import Path

LC_SEGMENT_64 = 0x19


def segments(data):
    (magic, _, _, _, ncmds) = struct.unpack_from("<IIIII", data, 0)
    if magic != 0xFEEDFACF:
        sys.exit("not a 64-bit Mach-O file")
    offset = 32
    for _ in range(ncmds):
        (cmd, size) = struct.unpack_from("<II", data, offset)
        if cmd == LC_SEGMENT_64:
            yield struct.unpack_from("<QQQQ", data, offset + 24)
        offset += size


def read_entry(data, address):
    for vmaddr, vmsize, fileoff, filesize in segments(data):
        if vmaddr <= address and address + 4 <= vmaddr + filesize:
            return struct.unpack_from("<i", data, fileoff + address - vmaddr)[0]
    sys.exit(f"0x{address:x} is not in the file")


data = Path(sys.argv[1]).read_bytes()
function = sys.argv[3]
counts = [int(count) for count in sys.argv[4:]]

# The instructions of the new code by their addresses.
dis = Path(sys.argv[2]).read_text()
dis = dis[dis.index("Disassembly of section __BOLT,__text:") :]
instructions = {}
body = []
name = None
for line in dis.splitlines():
    header = re.fullmatch(r"[0-9a-f]+ <(.*)>:", line)
    if header:
        name = header.group(1)
        continue
    m = re.fullmatch(r"\s*([0-9a-f]+):\s+(.*?)\s*(;.*)?", line)
    if not m:
        continue
    instructions[int(m.group(1), 16)] = " ".join(m.group(2).split())
    if name == function:
        body.append(" ".join(m.group(2).split()))

# The branches through the tables:
#   adrp xD, table ; add xD, xD, #offset ; ldrsw xS, [xD, xE, lsl #2] ;
#   add xD, xD, xS
tables = []
for index in range(len(body) - 3):
    adrp = re.fullmatch(r"adrp (x\d+), 0x([0-9a-f]+)( <.*>)?", body[index])
    add = re.fullmatch(r"add (x\d+), (x\d+), #0x([0-9a-f]+)", body[index + 1])
    ldrsw = re.fullmatch(r"ldrsw (x\d+), \[(x\d+), x\d+, lsl #2\]", body[index + 2])
    if not adrp or not add or not ldrsw:
        continue
    reg = adrp.group(1)
    if add.group(1) != reg or add.group(2) != reg or ldrsw.group(2) != reg:
        continue
    if body[index + 3] != f"add {reg}, {reg}, {ldrsw.group(1)}":
        continue
    tables.append((int(adrp.group(2), 16) + int(add.group(3), 16), reg))


# An entry refers to instructions that set the register of the branch to the
# address that the destination has in the input:
#   adrp xD, page ; add xD, xD, #offset
# The destination follows them, or a branch to it does.
def destination(target, reg):
    adrp = re.fullmatch(
        rf"adrp {reg}, 0x[0-9a-f]+( <.*>)?", instructions.get(target, "")
    )
    add = re.fullmatch(
        rf"add {reg}, {reg}, #0x[0-9a-f]+", instructions.get(target + 4, "")
    )
    if not adrp or not add:
        sys.exit(f"the code at 0x{target:x} does not set {reg} to an address")
    branch = re.fullmatch(
        r"b 0x([0-9a-f]+)( <.*>)?", instructions.get(target + 8, "")
    )
    return int(branch.group(1), 16) if branch else target + 8


if len(tables) != len(counts):
    sys.exit(f"{len(tables)} jump tables in {function}, {len(counts)} expected")
for number, ((table, reg), count) in enumerate(zip(tables, counts)):
    for entry in range(count):
        target = destination(table + read_entry(data, table + 4 * entry), reg)
        print(f"table {number} entry {entry}: {instructions.get(target, 'no code')}")
