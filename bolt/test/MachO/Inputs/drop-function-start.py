"""Remove one address from the function starts of a Mach-O file.

usage: drop-function-start.py INPUT OUTPUT INDEX

Linkers leave some functions out of LC_FUNCTION_STARTS although they have a
symbol and an entry of the unwind table: Apple's ld does it for the
functions that initialize the static objects of a file. INDEX counts the
function starts from 0. The table keeps its size.
"""

import os
import struct
import sys


def uleb(data, offset):
    value, shift = 0, 0
    while True:
        byte = data[offset]
        offset += 1
        value |= (byte & 0x7F) << shift
        shift += 7
        if not byte & 0x80:
            return value, offset


def encode(value):
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        out.append(byte | (0x80 if value else 0))
        if not value:
            return bytes(out)


def main():
    data = bytearray(open(sys.argv[1], "rb").read())
    index = int(sys.argv[3])
    ncmds = struct.unpack_from("<I", data, 16)[0]
    offset = 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", data, offset)
        if cmd == 0x26:  # LC_FUNCTION_STARTS
            start, length = struct.unpack_from("<II", data, offset + 8)
            deltas, position = [], start
            while position < start + length:
                delta, position = uleb(data, position)
                if not delta:
                    break
                deltas.append(delta)
            assert 0 < index < len(deltas), "no such function start"
            # The next start also takes the distance of the removed one.
            if index + 1 < len(deltas):
                deltas[index + 1] += deltas[index]
            del deltas[index]
            encoded = b"".join(encode(d) for d in deltas)
            assert len(encoded) <= length
            data[start : start + length] = encoded + bytes(length - len(encoded))
            break
        offset += size
    else:
        sys.exit("no LC_FUNCTION_STARTS")
    open(sys.argv[2], "wb").write(data)
    os.chmod(sys.argv[2], os.stat(sys.argv[1]).st_mode)


main()
