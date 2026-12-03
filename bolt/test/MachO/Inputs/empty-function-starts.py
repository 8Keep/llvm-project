"""Give a Mach-O file without function starts an empty table of them.

usage: empty-function-starts.py INPUT OUTPUT

A file that is linked with -no_function_starts has no LC_FUNCTION_STARTS
command. Its LC_DATA_IN_CODE command, which describes no bytes, becomes an
LC_FUNCTION_STARTS command that describes none either: a table without a
start, before the bytes of other tables. The file keeps its size.
"""

import os
import struct
import sys

LC_FUNCTION_STARTS = 0x26
LC_DATA_IN_CODE = 0x29

with open(sys.argv[1], "rb") as file:
    data = bytearray(file.read())
offset = 32
found = False
for _ in range(struct.unpack_from("<I", data, 16)[0]):
    command, size = struct.unpack_from("<II", data, offset)
    assert command != LC_FUNCTION_STARTS, "the file has function starts"
    if command == LC_DATA_IN_CODE:
        assert not struct.unpack_from("<I", data, offset + 12)[0]
        struct.pack_into("<I", data, offset, LC_FUNCTION_STARTS)
        found = True
    offset += size
assert found, "no LC_DATA_IN_CODE command"
with open(sys.argv[2], "wb") as file:
    file.write(data)
os.chmod(sys.argv[2], os.stat(sys.argv[1]).st_mode)
