"""Check the raw code against addresses, fixups and unwind decoded by objdump."""

import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path


class Image:
    def __init__(self, objdump, path):
        assert Path(path).stat().st_size < 2 * 1024**2, f"{path}: VM gap on disk"
        self.data = Path(path).read_bytes()
        dump = subprocess.check_output(
            [
                objdump,
                "--macho",
                "--all-headers",
                "--dyld-info",
                "--unwind-info",
                "--function-starts",
                path,
            ],
            text=True,
        )
        assert self.data[:4] == b"\xcf\xfa\xed\xfe", f"{path}: not a thin 64-bit Mach-O"
        header = re.search(
            r"^MH_MAGIC_64\s+ARM64\s+ALL\s+\S+\s+EXECUTE\s+\d+\s+(\d+)", dump, re.M
        )
        assert header and "cmd LC_CODE_SIGNATURE" in dump, path
        self.cmd_end = 32 + int(header[1])
        self.rpaths = re.findall(
            r"cmd LC_RPATH\s+cmdsize \d+\s+path (.+?) \(offset \d+\)", dump
        )
        self.table_align = 1 << int(
            re.search(
                r"sectname __unwind_info\s+segname __TEXT\s+addr \S+\s+size \S+\s+offset \d+\s+align 2\^(\d+)",
                dump,
            )[1]
        )
        self.seg = {}
        for name, va, vm, off, size, maximum, initial in re.findall(
            r"segname (\S+)\s+vmaddr (\S+)\s+vmsize (\S+)\s+fileoff (\d+)\s+"
            r"filesize (\d+)\s+maxprot (\S+)\s+initprot (\S+)",
            dump,
        ):
            self.seg[name] = (int(va, 16), int(vm, 16), int(off), int(size))
            for prot in (initial, maximum):
                assert not ("w" in prot and "x" in prot), f"{name}: W+X"
            if name in ("__TEXT", "__BOLT", "__BOLT_DATA"):
                assert (
                    maximum == initial == ("rw-" if name == "__BOLT_DATA" else "r-x")
                ), name
        self.base = self.seg["__TEXT"][0]
        self.sec, self.info = {}, {}
        for block in re.findall(
            r"(?m)^Section\n((?:[^\n]+\n)*?attributes [^\n]+)", dump
        ):
            fields = dict(re.findall(r"(?m)^\s*(\w+) +([^\n]+)$", block))
            key = fields["segname"], fields["sectname"]
            assert key not in self.sec, key
            self.sec[key] = tuple(
                int(fields[k].split()[0], 16) for k in ("addr", "size")
            )
            self.info[key] = (
                int(fields["offset"].split()[0]),
                fields["type"],
                fields["attributes"],
            )
        for seg in self.seg:
            # The section headers and their file/VM extents must be in order.
            end = self.seg[seg][0]
            for key, (addr, size) in self.sec.items():
                if key[0] != seg or not size:
                    continue
                assert end <= addr <= self.seg[seg][0] + self.seg[seg][1] - size, key
                end = addr + size
                if self.info[key][1] == "S_ZEROFILL":
                    assert self.info[key][0] == 0, key
                else:
                    assert self.info[key][0] == self.offset(seg, addr, size), key
        assert any(
            int(n, 16) >= 200 << 20
            for n in re.findall(
                r"\b__(?:bss|common)\s+([0-9a-f]+)\s+\w+\s+BSS\b", dump, re.I
            )
        ), "missing zerofill gap"
        self.text, self.size = self.sec["__TEXT", "__text"]
        assert self.seg["__LINKEDIT"][0] - (self.text + self.size) > 1 << 27
        self.sym, self.sym_section = {}, {}
        for va, seg, section, name in re.findall(
            r"^([0-9a-f]+)\s+[gl]\s+[FO]\s+(\w+),(\w+)\s+(\S+)$", dump, re.M
        ):
            key = seg, name
            self.sym[key], self.sym_section[key] = int(va, 16), section
            if name != "__mh_execute_header":  # Its n_value is the image base.
                start, size = self.sec[seg, section]
                assert (
                    start <= self.sym[key] <= start + size
                ), f"{name}: wrong section ordinal"
        self.starts = {int(a, 16) for a in re.findall(r"^[\da-f]{16}$", dump, re.M)}
        self.fixups = {
            int(a, 16): int(b, 16)
            for a, b in re.findall(
                r"__DATA\s+__data\s+(0x\w+)\s+0x\w+\s+rebase\s+(0x\w+)", dump
            )
        }
        self.entry = self.base + int(re.search(r"entryoff (\d+)", dump)[1])
        self.lsdas = {
            self.base + int(a, 16): self.base + int(b, 16)
            for a, b in re.findall(
                r"function offset=(0x\w+), LSDA offset=(0x\w+)", dump
            )
        }
        self.unwind = [
            (self.base + int(a, 16), int(b, 16))
            for a, b in re.findall(
                r"function offset=(0x\w+), encoding(?:\[\d+\])?=(0x\w+)", dump
            )
        ]
        # The last bank may end at the top-level sentinel instead of another row.
        end = re.search(r"function offset=(0x\w+), 2nd level page offset=0x0+,", dump)
        self.unwind.append((self.base + int(end[1], 16), None))

    def offset(self, seg, va, n):
        base, _, off, size = self.seg[seg]
        assert 0 <= va - base <= size - n, f"{va:#x}+{n} outside file-backed {seg}"
        return off + va - base

    def words(self, seg, va, n):
        return struct.unpack_from(f"<{n}I", self.data, self.offset(seg, va, 4 * n))


def signed(n, bits):
    return (n ^ (1 << (bits - 1))) - (1 << (bits - 1))


def branch(pc, word):
    assert word >> 26 == 0b000101, f"{pc:#x}: expected B, got {word:#010x}"
    return pc + 4 * signed(word & 0x3FFFFFF, 26)


def follow(image, old):
    island = branch(old, image.words("__TEXT", old, 1)[0])
    assert image.base + image.cmd_end <= island <= image.text - 16, "not header padding"
    start, size = image.sec["__TEXT", "__bolt_islands"]
    assert start <= island <= start + size - 16, f"{island:#x}: outside __bolt_islands"
    stp, adrp, add, br = image.words("__TEXT", island, 4)
    assert (stp, br) == (
        0xA9B747F0,
        0xD61F0200,
    ), f"{island:#x}: expected STP -144!, BR x16"
    assert adrp & 0x9F00001F == 0x90000010 and add & 0xFFC003FF == 0x91000210
    pages = ((adrp >> 5 & 0x7FFFF) << 2) | (adrp >> 29 & 3)
    landing = ((island + 4) & ~4095) + (signed(pages, 21) << 12) + (add >> 10 & 4095)
    ldp, b = image.words("__BOLT", landing, 2)
    assert ldp == 0xA8C947F0, f"{landing:#x}: expected LDP x16, x17, [sp], #144"
    return island, landing, branch(landing + 4, b)


def check(old, new, sectionless=False):
    assert (("__BOLT", "__text") not in new.sec) == sectionless
    # Inserting/sorting section headers changes n_sect throughout the symbol
    # table. Compare names reached through those ordinals, not just the VAs.
    for key, va in old.sym.items():
        if key[1] != "__mh_execute_header":
            assert (
                new.sym[key] == va and new.sym_section[key] == old.sym_section[key]
            ), key
    # Compare the *entire* old code section, including the ineligible seed and
    # padding. Only the first word of a successfully redirected entry may differ.
    assert (old.text, old.size) == (new.text, new.size)
    off = old.offset("__TEXT", old.text, old.size)
    original = old.data[off : off + old.size]
    off = new.offset("__TEXT", new.text, new.size)
    restored = bytearray(new.data[off : off + old.size])
    starts = {
        name: addr
        for (seg, name), addr in old.sym.items()
        if seg == "__TEXT" and addr in old.starts
    }
    copies, islands, landings = {}, [], []
    for name, va in starts.items():
        assert new.sym["__TEXT", name] == va and va in new.starts, name
        p = va - old.text
        if restored[p : p + 4] == original[p : p + 4]:
            continue
        island, landing, copy = follow(new, va)
        assert copy - va >= 1 << 27 and copy in new.starts, name
        assert old.words("__TEXT", island, 4) == (
            0,
            0,
            0,
            0,
        ), "not original zero padding"
        assert not sectionless, f"{name}: sectionless code must not use an island"
        assert (
            new.sym["__BOLT", name] == copy
            and new.sym_section["__BOLT", name] == "__text"
        ), name
        copies[name] = copy
        islands.append(island)
        landings.append(landing)
        restored[p : p + 4] = original[p : p + 4]
    assert len(set(copies.values())) == len(copies), "two entries reached the same copy"
    assert restored == original, "bytes outside original entry words changed"
    if sectionless:
        assert "__BOLT_DATA" not in new.seg and not any(
            seg == "__BOLT" for seg, _ in new.sec
        )
        assert ("__TEXT", "__bolt_islands") not in new.sec and not islands
        assert len(starts) == 25 and len(new.starts - old.starts) == 25
        assert all(enc != 0x02009000 for _, enc in new.unwind), "unused island bank"
        return "BOLT-INFO: entry redirects: 0 direct, 0 via branch islands, 25 not redirected"

    if "_far_tiny" in starts:
        assert copies.keys() == {
            "_far_tiny",
            "_far_probe",
            "_far_recurse",
            "_main",
        }, copies
        assert starts["_far_probe"] - starts["_far_tiny"] == 4
        for ptr, fn in [
            ("_tiny_ptr", "_far_tiny"),
            ("_probe_ptr", "_far_probe"),
            ("_recur_ptr", "_far_recurse"),
        ]:
            slot = old.sym["__DATA", ptr]
            assert new.sym["__DATA", ptr] == slot
            assert old.fixups[slot] == new.fixups[slot] == starts[fn], ptr
        for fn in ("_main", "_far_recurse"):
            assert old.lsdas[starts[fn]] == new.lsdas[starts[fn]]
            new.offset("__BOLT", new.lsdas[copies[fn]], 1)
        if "__BOLT_DATA" in new.seg:
            assert new.entry == new.sym["__BOLT", "__bolt_instr_startup"]
            data = ("__BOLT_DATA", "__data")
            bss = ("__BOLT_DATA", "__bss")
            a, n = new.sec[data]
            b, m = new.sec[bss]
            base, vm, _, _ = new.seg["__BOLT_DATA"]
            assert a == base and n > 0 and new.info[data][1] == "S_REGULAR"
            assert a + n <= b < b + m <= base + vm and new.info[bss][1] == "S_ZEROFILL"
            off = new.offset("__BOLT_DATA", a, n)
            assert any(
                new.data[off : off + n]
            ), "empty initialized instrumentation data"
        else:
            assert new.entry == old.entry == starts["_main"]
    else:
        assert len(starts) == 25 and 0 < len(copies) < 25, (len(starts), copies)
        assert "_cold23" in copies, "profile-hot leaf lost its island"
        assert len(new.starts - old.starts) >= len(starts), "cold copies excluded"
        if not sectionless:
            assert all(
                ("__BOLT", name) in new.sym for name in starts
            ), "missing copy symbols"

    # External editors can grow load commands up to the first section. The
    # named bank itself is the barrier when the table fits at its old address;
    # a table relocated into the header must be packed just below the bank.
    bank_key = ("__TEXT", "__bolt_islands")
    assert new.sec[bank_key] == (
        min(islands),
        len(islands) * 16,
    ), "section is not the used bank"
    _, typ, attrs = new.info[bank_key]
    assert (
        typ == "S_REGULAR" and "INSTRUCTIONS" in attrs
    ), "missing executable island section"
    table, size = new.sec["__TEXT", "__unwind_info"]
    top = min(va for (seg, _), (va, n) in old.sec.items() if seg == "__TEXT" and n)
    assert max(islands) + 16 == (
        top & ~3
    ), "bank is not at the high end of the input pad"
    first = min(table, min(islands))
    assert first == min(
        va for (seg, _), (va, n) in new.sec.items() if seg == "__TEXT" and n
    )
    if table < top:
        assert (
            0 <= min(islands) - (table + size) < new.table_align
        ), "table not packed against bank"
    first_off = new.offset("__TEXT", first, 1)
    assert new.cmd_end <= first_off and not any(
        new.data[new.cmd_end : first_off]
    ), "no free prefix"
    if "_far_tiny" in starts:
        assert first_off - new.cmd_end >= 32, "no room for one short LC_RPATH"

    assert sorted(va for va, enc in new.unwind if enc == 0x02009000) == [
        min(islands),
        min(landings),
    ]
    for bank, stride in [(islands, 16), (landings, 8)]:
        begin = min(bank)
        end = begin + len(bank) * stride
        assert sorted(bank) == list(range(begin, end, stride)), "bank is not contiguous"
        i = new.unwind.index((begin, 0x02009000))
        assert new.unwind[i + 1][0] == end, f"no unwind boundary at {end:#x}"
    missed = len(starts.keys() - copies.keys() - {"_far_seed"})
    return f"BOLT-INFO: entry redirects: 0 direct, {len(copies)} via branch islands, {missed} not redirected"


def check_rpath(objdump, path):
    # Start both edits on disposable copies of the verified raw output. Never
    # re-sign the raw image or let a failed tool masquerade as a test pass.
    original = Image(objdump, path)
    bank, _ = original.sec["__TEXT", "__bolt_islands"]
    first = min(
        va for (seg, _), (va, n) in original.sec.items() if seg == "__TEXT" and n
    )
    prefix = original.offset("__TEXT", first, 1) - original.cmd_end
    assert prefix >= 32 and first <= bank < original.text
    short = "/some/short/path"
    assert short not in original.rpaths
    for suffix in (".rpath", ".too-large"):
        copy = Path(path + suffix)
        if copy.exists():
            copy.unlink()  # A previous run may have executed this vnode.
        shutil.copy(path, copy)  # Keep the execute bits for the native rerun.
        if suffix == ".rpath":
            subprocess.run(
                ["xcrun", "install_name_tool", "-add_rpath", short, copy], check=True
            )
            subprocess.run(["codesign", "--force", "--sign", "-", copy], check=True)
            edited = Image(objdump, str(copy))
            assert sorted(edited.rpaths) == sorted(original.rpaths + [short])
            assert original.cmd_end < edited.cmd_end <= first - edited.base
            assert original.sec == edited.sec and original.info == edited.info
            assert (
                original.starts == edited.starts
                and original.sym_section == edited.sym_section
            )
            assert original.sym == edited.sym and original.entry == edited.entry
            assert original.fixups == edited.fixups and original.unwind == edited.unwind
            # Ignore the changed load commands and the regenerated signature;
            # compare every byte of the barrier, both banks and both sets of
            # functions, not just the instructions of the executed routes.
            for seg, start in [
                ("__TEXT", first),
                ("__BOLT", original.seg["__BOLT"][0]),
            ]:
                offset, length = original.seg[seg][2:]
                skip = start - original.seg[seg][0]
                assert edited.seg[seg] == original.seg[seg]
                assert (
                    edited.data[offset + skip : offset + length]
                    == original.data[offset + skip : offset + length]
                ), seg
        else:
            # The command would reach the first branch island but still fit
            # before the OLD first section. An error for exceeding __text is not
            # a test of the barrier. Grow the load commands in a single edit.
            used = ((bank - original.base - original.cmd_end) & ~7) + 8
            assert prefix < used <= original.text - original.base - original.cmd_end
            # Keep every individual path short and valid: only the combined
            # load-command size, not PATH_MAX, should make this edit fail.
            count = (used + 255) // 256
            words, extra = divmod(used // 8, count)
            args = []
            for i in range(count):
                length = (words + (i < extra)) * 8 - 13  # 12-byte LC_RPATH + NUL
                args += ["-add_rpath", f"/far/{i}/".ljust(length, "x")]
            r = subprocess.run(
                ["xcrun", "install_name_tool", *args, copy],
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
            )
            assert r.returncode > 0 and re.search(
                r"do not fit|not enough (?:room|space)|cannot fit", r.stdout, re.I
            ), r.stdout
            assert copy.read_bytes() == original.data, "rejected edit damaged the image"


if __name__ == "__main__":
    objdump, *args = sys.argv[1:]
    if args[0] == "--rpath":
        check_rpath(objdump, args[1])
    else:
        before, after, log, *flags = args
        assert flags in ([], ["--sectionless"])
        row = check(Image(objdump, before), Image(objdump, after), bool(flags))
        assert row in Path(log).read_text().splitlines(), f"{after}: expected {row}"
