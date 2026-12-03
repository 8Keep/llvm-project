"""Compare the named dump function in the input and in the rewritten image.

Only the first instruction of the function may differ: it is an unconditional
branch to the wrapper, either straight into the segment BOLT added or through
a branch island in the header padding. The rest of the function, and every
byte of a caller that BOLT skips at the user's request, is what the linker
wrote. No tool is run: this reads the two files.

  instrument-manual-dump-check.py <input> <output> <symbol> direct|island|untouched
      [--skipped <symbol>] [--wrapper <symbol>]
"""

import argparse
import struct
import sys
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


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("input")
    parser.add_argument("output")
    parser.add_argument("symbol")
    parser.add_argument("route", choices=["direct", "island", "untouched"])
    parser.add_argument("--skipped")
    parser.add_argument("--wrapper")
    args = parser.parse_args()
    old, new = Image(args.input), Image(args.output)

    start, end = old.address(args.symbol), old.end(args.symbol)
    copies = [address for address in new.addresses(args.symbol) if address != start]
    assert len(copies) + 1 == len(new.addresses(args.symbol)), "the function moved"
    assert end - start >= 4 and start % 4 == 0, (start, end)
    was, now = old.read(start, end), new.read(start, end)
    assert branch(old, start) is None, "the input function already starts with a branch"
    assert not any(
        seg.startswith("__BOLT") for seg, *_ in old.segments
    ), "input was rewritten before"

    if args.route == "untouched":
        assert args.wrapper is None or not [
            1 for name, *_ in new.symbols if name == args.wrapper
        ], f"{args.wrapper} exists without the option"
        print(
            f"{args.symbol} at {start:#x}: {end - start} bytes, no wrapper, {len(copies)} emitted copy"
        )
    else:
        # A second body would let rewritten callers bypass the entry.
        assert (
            not copies
        ), f"{args.symbol} was also emitted at {[hex(c) for c in copies]}"
        assert (
            was[4:] == now[4:]
        ), f"{args.symbol}: bytes after the first instruction changed"
        target = branch(new, start)
        assert (
            target is not None
        ), f"{args.symbol}: first instruction {now[:4].hex()} is not a branch"
        segment, section = new.section_for_address(target)
        if args.route == "direct":
            assert (
                segment == "__BOLT"
            ), f"entry branches to {segment},{section}, not to new code"
        else:
            # A branch island lies in what was padding before the first input
            # section, far from the new segment, and passes control on.
            first = min(addr for seg, _, addr, _ in old.sections if seg == "__TEXT")
            assert (
                segment == "__TEXT" and target < first
            ), f"entry branches to {segment},{section} at {target:#x}"
            assert (
                abs(target - min(v for s, v, *_ in new.segments if s == "__BOLT"))
                > 1 << 27
            ), "new code is in reach of a direct branch: nothing to prove about islands"
        if args.wrapper:
            wrapper = new.address(args.wrapper)
            assert (
                new.section_for_address(wrapper)[0] == "__BOLT"
            ), f"{args.wrapper} is outside of the new code"
            if args.route == "direct":
                assert (
                    target == wrapper
                ), f"entry branches to {target:#x}, {args.wrapper} is {wrapper:#x}"
        print(
            f"{args.symbol} at {start:#x}: {end - start} bytes, entry branches {args.route} "
            f"to {target:#x} in {segment},{section}"
        )

    if args.skipped:
        first, last = old.address(args.skipped), old.end(args.skipped)
        assert new.addresses(args.skipped) == [first], f"{args.skipped} was emitted"
        assert old.read(first, last) == new.read(
            first, last
        ), f"{args.skipped} was rewritten"
        print(f"{args.skipped} at {first:#x}: {last - first} bytes unchanged")


if __name__ == "__main__":
    try:
        main()
    except AssertionError as error:
        sys.exit(f"{sys.argv[0]}: {error}")
