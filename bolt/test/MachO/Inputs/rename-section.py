"""Rename a section of a Mach-O file.

usage: rename-section.py INPUT OUTPUT SEGMENT SECTION NEW-NAME

An image without __TEXT,__unwind_info has no unwind table, as Apple's ld
writes it with -no_compact_unwind: the unwinder then looks for DWARF unwind
information for all of its code.
"""

import os
import struct
import sys


def main():
    data = bytearray(open(sys.argv[1], "rb").read())
    segment, section, new_name = (name.encode() for name in sys.argv[3:6])
    assert len(new_name) <= 16
    ncmds = struct.unpack_from("<I", data, 16)[0]
    offset, renamed = 32, 0
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", data, offset)
        if cmd == 0x19:  # LC_SEGMENT_64
            for i in range(struct.unpack_from("<I", data, offset + 64)[0]):
                sect = offset + 72 + 80 * i
                names = struct.unpack_from("<16s16s", data, sect)
                if (
                    names[0].rstrip(b"\0") == section
                    and names[1].rstrip(b"\0") == segment
                ):
                    struct.pack_into("<16s", data, sect, new_name)
                    renamed += 1
        offset += size
    assert renamed == 1, "no such section"
    open(sys.argv[2], "wb").write(data)
    os.chmod(sys.argv[2], os.stat(sys.argv[1]).st_mode)


main()
