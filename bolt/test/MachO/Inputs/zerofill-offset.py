"""Give the sections without bytes in the file a file offset.

usage: zerofill-offset.py INPUT OUTPUT

dyld ignores the file offset of such a section (zero-fill, thread
local zero-fill), and linkers can write one: a __thread_bss with the offset
of the end of its segment.
"""

import os
import struct
import sys

ZEROFILL_TYPES = (0x1, 0xC, 0x12)  # S_ZEROFILL, S_GB_ZEROFILL, S_THREAD_LOCAL_ZEROFILL


def main():
    data = bytearray(open(sys.argv[1], "rb").read())
    ncmds = struct.unpack_from("<I", data, 16)[0]
    offset, changed = 32, 0
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", data, offset)
        if cmd == 0x19:  # LC_SEGMENT_64
            fileoff, filesize = struct.unpack_from("<QQ", data, offset + 40)
            for i in range(struct.unpack_from("<I", data, offset + 64)[0]):
                sect = offset + 72 + 80 * i
                flags = struct.unpack_from("<I", data, sect + 64)[0]
                if flags & 0xFF in ZEROFILL_TYPES:
                    struct.pack_into("<I", data, sect + 48, fileoff + filesize)
                    changed += 1
        offset += size
    assert changed, "no section without bytes in the file"
    open(sys.argv[2], "wb").write(data)
    os.chmod(sys.argv[2], os.stat(sys.argv[1]).st_mode)


main()
