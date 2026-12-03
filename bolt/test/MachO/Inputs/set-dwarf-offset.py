"""Set the offset of the FDE in the DWARF encoding of an unwind table.

usage: set-dwarf-offset.py INPUT OUTPUT OFFSET

The encoding of a function with DWARF unwind information has the offset of
an FDE in __eh_frame, where the unwinder starts to look for the FDE of the
function. The unwind table of INPUT has one such encoding.
"""

import os
import struct
import sys

MODE_MASK = 0x0F000000
MODE_DWARF = 0x03000000
OFFSET_MASK = 0x00FFFFFF


def unwind_info(data):
    """Return the file offset of __TEXT,__unwind_info."""
    offset = 32
    for _ in range(struct.unpack_from("<I", data, 16)[0]):
        cmd, size = struct.unpack_from("<II", data, offset)
        if cmd == 0x19:  # LC_SEGMENT_64
            for i in range(struct.unpack_from("<I", data, offset + 64)[0]):
                sect = offset + 72 + 80 * i
                names = struct.unpack_from("<16s16s", data, sect)
                if (
                    names[0].rstrip(b"\0") == b"__unwind_info"
                    and names[1].rstrip(b"\0") == b"__TEXT"
                ):
                    return struct.unpack_from("<I", data, sect + 48)[0]
        offset += size
    raise AssertionError("no unwind table")


def encodings(data, table):
    """Return the file offsets of the encodings of the unwind table."""
    common, ncommon, _, _, index, nindex = struct.unpack_from("<6I", data, table + 4)
    result = [table + common + 4 * i for i in range(ncommon)]
    for i in range(nindex):
        page = struct.unpack_from("<I", data, table + index + 12 * i + 4)[0]
        if not page:
            continue
        page += table
        kind = struct.unpack_from("<I", data, page)[0]
        if kind == 2:  # A regular page: addresses with their encodings.
            entries, nentries = struct.unpack_from("<HH", data, page + 4)
            result += [page + entries + 8 * j + 4 for j in range(nentries)]
        elif kind == 3:  # A compressed page with encodings of its own.
            local, nlocal = struct.unpack_from("<HH", data, page + 8)
            result += [page + local + 4 * j for j in range(nlocal)]
    return result


def main():
    data = bytearray(open(sys.argv[1], "rb").read())
    new_offset = int(sys.argv[3], 0)
    assert new_offset == new_offset & OFFSET_MASK
    changed = 0
    for position in encodings(data, unwind_info(data)):
        encoding = struct.unpack_from("<I", data, position)[0]
        if encoding & MODE_MASK == MODE_DWARF:
            encoding = (encoding & ~OFFSET_MASK) | new_offset
            struct.pack_into("<I", data, position, encoding)
            changed += 1
    assert changed == 1, "expected one DWARF encoding"
    open(sys.argv[2], "wb").write(data)
    os.chmod(sys.argv[2], os.stat(sys.argv[1]).st_mode)


main()
