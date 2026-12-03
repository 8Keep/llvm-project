"""Give an arm64 image of ld64.lld the stubs of Apple's classic linker (ld64).

usage: classic-stubs.py INPUT OUTPUT [w16]

Apple's classic linker (ld64-530 of nixpkgs, Xcode 14 and older) shortens the
code of the stubs and of the header of the stub helper when what they address
is within 1 MiB:

  __stubs        adrp x16, p@PAGE; ldr x16, [x16, p@PAGEOFF]; br x16
              -> nop; ldr x16, p; br x16
  __stub_helper  adrp x17, c@PAGE; add x17, x17, c@PAGEOFF; stp x16, x17, [sp, #-16]!
                 adrp x16, b@PAGE; ldr x16, [x16, b@PAGEOFF]; br x16
              -> adr x17, c; nop; stp x16, x17, [sp, #-16]!
                 nop; ldr x16, b; br x16

ld64.lld never does. INPUT is linked with -no_fixup_chains, which gives it the
lazy pointers and the stub helper of an image that Apple's classic linker
links. With w16 the stubs load 32 bits of the pointer instead: code that no
linker emits.
"""

import struct
import subprocess
import sys

NOP = 0xD503201F


def sections(data):
    """(segment, section) -> (address, size, file offset)."""
    ncmds = struct.unpack_from("<I", data, 16)[0]
    result, offset = {}, 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", data, offset)
        if cmd == 0x19:  # LC_SEGMENT_64
            for i in range(struct.unpack_from("<I", data, offset + 64)[0]):
                sect = offset + 72 + 80 * i
                names = struct.unpack_from("<16s16s", data, sect)
                addr, length, fileoff = struct.unpack_from("<QQI", data, sect + 32)
                key = tuple(n.rstrip(b"\0").decode() for n in reversed(names))
                result[key] = (addr, length, fileoff)
        offset += size
    return result


def page_target(address, adrp, low):
    pages = (adrp >> 5 & 0x7FFFF) << 2 | adrp >> 29 & 3
    return (address & ~0xFFF) + ((pages - (1 << 21 if pages >> 20 else 0)) << 12) + low


def literal(delta):
    assert delta % 4 == 0 and -(1 << 20) <= delta < 1 << 20, hex(delta)
    return (delta >> 2 & 0x7FFFF) << 5


def relax_load(data, offset, address, ldr):
    """adrp x16; ldr x16, [x16, off] -> nop; ldr x16, literal."""
    adrp, load = struct.unpack_from("<II", data, offset)
    assert adrp & 0x9F00001F == 0x90000010 and load & 0xFFC003FF == 0xF9400210
    target = page_target(address, adrp, (load >> 10 & 0xFFF) * 8)
    struct.pack_into("<II", data, offset, NOP, ldr | literal(target - (address + 4)))


def main(source, output, mode=""):
    with open(source, "rb") as f:
        data = bytearray(f.read())
    assert struct.unpack_from("<II", data) == (0xFEEDFACF, 0x0100000C), "not arm64"
    found = sections(data)
    address, size, offset = found["__TEXT", "__stubs"]
    for i in range(0, size, 12):
        assert struct.unpack_from("<I", data, offset + i + 8)[0] == 0xD61F0200
        relax_load(
            data, offset + i, address + i, 0x18000010 if mode == "w16" else 0x58000010
        )

    address, size, offset = found["__TEXT", "__stub_helper"]
    adrp, add, stp = struct.unpack_from("<III", data, offset)
    assert adrp & 0x9F00001F == 0x90000011 and add & 0xFFC003FF == 0x91000231
    assert stp == 0xA9BF47F0
    delta = page_target(address, adrp, add >> 10 & 0xFFF) - address
    assert -(1 << 20) <= delta < 1 << 20
    adr = 0x10000011 | (delta & 3) << 29 | (delta >> 2 & 0x7FFFF) << 5
    struct.pack_into("<II", data, offset, adr, NOP)
    relax_load(data, offset + 12, address + 12, 0x58000010)

    with open(output, "wb") as f:
        f.write(data)
    subprocess.check_call(["chmod", "+x", output])
    # The signature of the linker has the hashes of the old code.
    if sys.platform == "darwin":
        subprocess.check_call(["codesign", "-f", "-s", "-", output])


if __name__ == "__main__":
    main(*sys.argv[1:])
