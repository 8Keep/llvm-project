import struct
from pathlib import Path

LC_SEGMENT_64, LC_SYMTAB = 0x19, 0x2


class Image:
    def __init__(self, path):
        self.path = path
        data = self.data = Path(path).read_bytes()
        magic, cpu, _, filetype, ncmds = struct.unpack_from("<5I", data)
        assert (magic, cpu, filetype) == (
            0xFEEDFACF,
            0x0100000C,
            2,
        ), f"{path}: not an arm64 executable"
        self.segments, self.sections, self.symbols = [], [], []
        offset = 32
        for _ in range(ncmds):
            cmd, size = struct.unpack_from("<2I", data, offset)
            if cmd == LC_SEGMENT_64:
                name = data[offset + 8 : offset + 24].rstrip(b"\0").decode()
                vmaddr, vmsize, fileoff, filesize = struct.unpack_from(
                    "<4Q", data, offset + 24
                )
                (nsects,) = struct.unpack_from("<I", data, offset + 64)
                self.segments.append((name, vmaddr, vmsize, fileoff, filesize))
                for index in range(nsects):
                    at = offset + 72 + 80 * index
                    section = data[at : at + 16].rstrip(b"\0").decode()
                    addr, length = struct.unpack_from("<2Q", data, at + 32)
                    self.sections.append((name, section, addr, length))
            elif cmd == LC_SYMTAB:
                symoff, nsyms, stroff, _ = struct.unpack_from("<4I", data, offset + 8)
                for index in range(nsyms):
                    strx, kind, sect, _, value = struct.unpack_from(
                        "<IBBHQ", data, symoff + 16 * index
                    )
                    # Defined in a section, and not a debugging entry.
                    if kind & 0xE0 or kind & 0x0E != 0x0E:
                        continue
                    end = data.index(b"\0", stroff + strx)
                    self.symbols.append(
                        (data[stroff + strx : end].decode(), value, sect)
                    )
            offset += size

    def addresses(self, symbol):
        return sorted(value for name, value, _ in self.symbols if name == symbol)

    def address(self, symbol):
        found = self.addresses(symbol)
        assert len(found) == 1, f"{self.path}: {len(found)} definitions of {symbol}"
        return found[0]

    def end(self, symbol):
        """The next symbol in the same section, or the end of the section."""
        start = self.address(symbol)
        (number,) = [sect for name, value, sect in self.symbols if name == symbol]
        _, _, addr, length = self.sections[number - 1]
        later = [
            value for _, value, sect in self.symbols if sect == number and value > start
        ]
        return min(later + [addr + length])

    def read(self, start, end):
        for _, vmaddr, _, fileoff, filesize in self.segments:
            if vmaddr <= start and end <= vmaddr + filesize:
                return self.data[fileoff + start - vmaddr : fileoff + end - vmaddr]
        raise AssertionError(f"{self.path}: [{start:#x}, {end:#x}) is not in the file")

    def section_for_address(self, address):
        for segment, section, addr, length in self.sections:
            if addr <= address < addr + length:
                return segment, section
        for segment, vmaddr, vmsize, _, _ in self.segments:
            if vmaddr <= address < vmaddr + vmsize:
                return segment, ""
        raise AssertionError(f"{self.path}: {address:#x} is not mapped")


def branch(image, address):
    """Target of the unconditional branch at this address, or None."""
    (word,) = struct.unpack("<I", image.read(address, address + 4))
    if word >> 26 != 0b000101:
        return None
    offset = word & 0x03FFFFFF
    return address + 4 * (offset - (1 << 26) if offset >> 25 else offset)
