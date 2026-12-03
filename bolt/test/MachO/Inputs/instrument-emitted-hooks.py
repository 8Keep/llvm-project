"""Name the linked targets of the emitted hooks in llvm-objdump's disassembly.

The Mach-O symbol table doesn't contain the private runtime. The test runtime's
PC-relative reference table supplies an independent oracle, including for the
counter array which has no symbol in the final image either.
"""

import importlib
import re
import struct
import subprocess
import sys

macho = importlib.import_module("instrument-manual-dump-check")
imports = importlib.import_module("instrument-exit-stub-check")


def require(condition, message):
    if not condition:
        sys.exit(message)


def entry(objdump, path, base):
    headers = imports.dump(objdump, path, "--private-headers")
    return base + int(re.search(r"\bentryoff (\d+)", headers)[1])


def oracle(image):
    magic = b"BOLT hook oracle"
    _, va, _, off, size = next(s for s in image.segments if s[0] == "__BOLT")
    data = image.data[off : off + size]
    require(data.count(magic) == 1, "missing or ambiguous runtime address table")
    pos = data.index(magic) + len(magic)
    result = {}
    for name in (
        "setup fork_setup registration_failed fini dump num_counters counters "
        "handler_ptr slide_word"
    ).split():
        result[name] = va + pos + struct.unpack_from("<i", data, pos)[0]
        pos += 4
    return result


def check_counters(image, rt, headers, file_backed):
    seg = "__BOLT_DATA"
    name, kind = ("__data", "S_REGULAR") if file_backed else ("__bss", "S_ZEROFILL")
    require(
        re.search(
            r"segname __BOLT_DATA\n\s*vmaddr[^\n]+\n\s*vmsize[^\n]+\n"
            r"\s*fileoff[^\n]+\n\s*filesize[^\n]+\n\s*maxprot rw-\n\s*initprot rw-",
            headers,
        ),
        "counters need a read-write, non-executable segment",
    )
    section = next(
        (
            b
            for b in headers.split("Section\n")
            if re.match(rf"\s*sectname {name}\s+segname {seg}\b", b)
        ),
        "",
    )
    require(re.search(rf"\btype {kind}\b", section), f"expected {seg},{name} ({kind})")
    addr, size, off = imports.section(headers, seg, name)
    num = rt["num_counters"]
    require(image.section_for_address(num) == (seg, "__data"), "counter count isn't initialized data")
    (count,) = struct.unpack("<I", image.read(num, num + 4))
    begin, end = rt["counters"], rt["counters"] + 8 * count
    require(
        count > 0 and begin % 8 == 0 and addr <= begin < end <= addr + size,
        f"counter range [{begin:#x}, {end:#x}) not in {seg},{name}",
    )
    _, va, vm_size, fileoff, file_size = next(s for s in image.segments if s[0] == seg)
    require(va <= begin < end <= va + vm_size, "counters not mapped")
    if file_backed:
        require(
            off == fileoff + addr - va
            and end <= va + file_size
            and not any(image.read(begin, end)),
            "counters not backed by zero bytes",
        )
    else:
        require(
            off == 0 and va + file_size <= begin,
            "zero-fill counters take up file space",
        )
    return range(begin, end, 8)


def disassemble(objdump, path):
    text = subprocess.check_output(
        [objdump, "-d", "--no-show-raw-insn", "--print-imm-hex=false", path], text=True
    )
    return {
        int(pc, 16): " ".join(asm.split())
        for pc, asm in re.findall(r"^\s*([\da-f]+):\s*([^\n;<>]+)", text, re.M)
    }


def instructions(code, start, names, counters):
    """Print a straight-line range, resolving branch and ADRP+ADD/LDR targets."""
    pc = start
    while pc in code:
        here, asm = pc, code[pc]
        pc += 4
        if asm.startswith("brk"):
            break
        page = re.fullmatch(r"adrp (x\d+), (0x[\da-f]+)", asm)
        if page:
            reg, addr = page[1], int(page[2], 16)
            add = re.fullmatch(rf"add {reg}, {reg}, #(\d+)", code.get(pc, ""))
            load = re.fullmatch(rf"ldr {reg}, \[{reg}(?:, #(\d+))?\]", code.get(pc, ""))
            if add or load:
                addr += int((add or load)[1] or 0)
                pc += 4
            target = names.get(addr, hex(addr))
            if addr in counters:
                target = "counter"
            asm = f"{'load' if load else 'address'} {reg}, {target}"
        else:
            asm = re.sub(r"0x[\da-f]+$", lambda m: names.get(int(m[0], 16), m[0]), asm)
        yield here, asm


def next_symbol(image, address):
    return min(va for _, va, _ in image.symbols if va > address)


def unwind_entries(objdump, path, base, begin, end):
    """Print the entries of the unwind table for [begin, end)."""
    text = imports.dump(objdump, path, "--unwind-info")
    starts = {
        base + int(offset, 16): kind
        for offset, kind in re.findall(
            r"\]: function offset=0x([\da-f]+), (encoding|2nd level)", text
        )
    }
    encodings = {
        base + int(offset, 16): int(encoding, 16)
        for offset, encoding in re.findall(
            r"function offset=0x([\da-f]+), encoding\[\d+\]=0x([\da-f]+)", text
        )
    }
    require(begin in encodings, "no unwind entry starts at the startup code")
    require(end in starts, "no unwind entry ends at the end of the startup code")
    for address in sorted(a for a in encodings if begin <= a < end):
        encoding = encodings[address]
        mode = {2: "no frame record, stack of", 4: "frame record"}.get(
            encoding >> 24, "?"
        )
        size = f" {16 * (encoding >> 12 & 0xfff)} bytes" if encoding >> 24 == 2 else ""
        print(f"  +{address - begin}: {mode}{size}")


def main(objdump, path, output, mode):
    old, new = macho.Image(path), macho.Image(output)
    base = old.address("__mh_execute_header")
    rt = oracle(new)
    word = rt["slide_word"]
    require(
        new.section_for_address(word) == ("__BOLT_DATA", "__data"), "slide word is not mapped data"
    )
    require(
        struct.unpack("<Q", new.read(word, word + 8))[0] == word, "wrong unslid address"
    )
    require(len(set(rt.values())) == len(rt), "runtime fixture symbols alias")
    startup = new.address("__bolt_instr_startup")
    require(
        entry(objdump, output, base) == startup,
        "LC_MAIN doesn't enter the startup hook",
    )
    original = entry(objdump, path, base)
    require(original == old.address("_entry"), "input LC_MAIN isn't the test entry")
    registered = mode == "cxa"
    if registered:
        require(
            new.addresses("_entry") == [original]
            and new.read(original, old.end("_entry"))
            == old.read(original, old.end("_entry")),
            "skipped entry was rewritten",
        )
        target = original
    else:
        target = macho.branch(new, original)
        require(
            target is not None
            and new.section_for_address(target) == ("__BOLT", "__text")
            and target in new.addresses("_entry"),
            "original entry doesn't route to its emitted copy",
        )
    names = {v: k for k, v in rt.items()}
    names.update({base: "header", target: "entry"})
    headers = imports.dump(objdump, output, "--private-headers")
    counters = check_counters(new, rt, headers, file_backed=registered)
    code = disassemble(objdump, output)
    # The rewriter doesn't publish symbols for the injected handler. Resolve
    # branches to its return instruction by what is there, not by its offset.
    names.update(
        (pc, "return_to_caller")
        for pc, asm in code.items()
        if asm == "ret" and pc not in names
    )
    stubs = imports.stubs(objdump, path)
    if registered:
        names[stubs["___cxa_atexit"][0]] = "cxa_atexit_stub"
    else:
        # A genuine dyld bind from the input, not the address the rewriter says
        # it used, nor just any symbol pointer in the right section.
        lazy = imports.dump(objdump, path, "--lazy-bind")
        (slot,) = re.findall(
            r"^__DATA\s+__la_symbol_ptr\s+(0x\w+)\s+libSystem\s+_exit$", lazy, re.M
        )
        names[int(slot, 16)] = "exit_slot"

    def show(label, at, stop=None):
        print(label + ":")
        for pc, asm in instructions(code, at, names, counters):
            if stop is not None and pc >= stop:
                break
            print(f"  {asm}")

    # Label the failure *destination*, not an arbitrary call later in the stub.
    if registered:
        for pc, asm in instructions(code, startup, names, counters):
            if asm == "bl registration_failed":
                names[pc] = "failed"
    show("startup", startup)
    starts = imports.dump(objdump, output, "--function-starts").split()
    require(f"{startup:016x}" in starts, "the startup code has no function start")
    last = max(pc for pc, _ in instructions(code, startup, names, counters))
    print("unwind entries of startup:")
    unwind_entries(objdump, output, base, startup, last + 4)
    if not registered:
        wrapper = new.address("__bolt_instr_exit_stub.0")
        require(
            macho.branch(new, stubs["_exit"][0]) == wrapper,
            "exit stub bypasses wrapper",
        )
        show("exit wrapper", wrapper)
        rows = [
            (base + int(off, 16), int(enc, 16))
            for off, enc in re.findall(
                r"function offset=(0x\w+), encoding(?:\[\d+\])?=(0x\w+)",
                imports.dump(objdump, output, "--unwind-info"),
            )
        ]
        (call,) = [
            pc
            for pc, asm in instructions(code, wrapper, names, counters)
            if asm == "bl fini"
        ]
        require(
            max(row for row in rows if row[0] <= call)[1] == 0x04000000,
            "exit wrapper has no frame unwind at the call to fini",
        )
        manual = new.address("__bolt_instr_dump_hook")
        require(
            macho.branch(new, old.address("_flush")) == manual,
            "dump entry bypasses wrapper",
        )
        names[old.address("_flush")] = "flush"
        show("manual wrapper", manual)
        # The input contains just one indirect call through x8. Find the added
        # call, then follow its actual target, not a handler elsewhere in text.
        end = next_symbol(new, target)
        body = [
            (pc, asm)
            for pc, asm in instructions(code, target, names, counters)
            if pc < end
        ]
        handlers = [
            int(asm.split()[-1], 16)
            for (_, asm), (_, after) in zip(body, body[1:])
            if re.fullmatch(r"address x8, 0x[0-9a-f]+", asm) and after == "blr x8"
        ]
        require(
            len(handlers) == 1 and new.section_for_address(handlers[0]) == ("__BOLT", "__text"),
            "missing indirect-call instrumentation in entry",
        )
        handler = handlers[0]
        names[handler] = "indirect_handler"
        show("entry", target, end)
        show("indirect handler", handler, handler + 32)
    (leaf,) = [va for va in new.addresses("_red_leaf") if new.section_for_address(va)[0] == "__BOLT"]
    show("red-zone leaf", leaf, next_symbol(new, leaf))


if __name__ == "__main__":
    main(*sys.argv[1:])
