"""Remove the linker's unused unwind page padding and leave no free tail."""
import struct
import sys
from pathlib import Path

src, dst = map(Path, sys.argv[1:3])
slack = int(sys.argv[3]) if len(sys.argv) == 4 else 0
data = bytearray(src.read_bytes())
# This ld64.lld fixture has one compressed page. Retain every entry and local
# encoding; the shortened section ends immediately before an opaque byte, not
# a region the writer can reclaim by growing __unwind_info in place.
pos = 32
for _ in range(struct.unpack_from("<I", data, 16)[0]):
    cmd, size = struct.unpack_from("<II", data, pos)
    if cmd == 0x19:  # LC_SEGMENT_64
        (nsects,) = struct.unpack_from("<I", data, pos + 64)
        for i in range(nsects):
            sec = pos + 72 + 80 * i
            if data[sec : sec + 16].rstrip(b"\0") != b"__unwind_info":
                continue
            old_size, off = struct.unpack_from("<QI", data, sec + 40)
            index, count = struct.unpack_from("<II", data, off + 20)
            assert count == 2  # One page and a sentinel.
            (page,) = struct.unpack_from("<I", data, off + index + 4)
            kind, entries, nentries, local, nlocal = struct.unpack_from(
                "<I4H", data, off + page
            )
            assert kind == 3
            used = page + max(entries + nentries * 4, local + nlocal * 4)
            assert 0 <= slack < old_size - used and not any(
                data[off + used : off + old_size]
            )
            struct.pack_into("<Q", data, sec + 40, used)
            data[off + used + slack] = 1
            dst.write_bytes(data)
            sys.exit(0)
    pos += size
raise AssertionError("missing unwind section")
