"""Check this fixture's tool-reported symbol, instruction and compact-unwind ranges, then associate actual macOS backtrace callbacks with the three call sites."""
import bisect
import json
import os
import re
import subprocess
import sys
from pathlib import Path

NAMES = ("_walk_inner", "_walk_middle", "_walk_outer")
HEX = r"(0x[0-9a-fA-F]+)"


def dump(tool, *args):
    return subprocess.check_output([tool, *map(str, args)], text=True)


def layout(mode, image, tools=None):
    def tool(name):
        return str(Path(tools) / name) if tools else name

    def objdump(*args):
        return dump(tool("llvm-objdump"), *args, image)

    symbols = dump(tool("llvm-nm"), "-n", "-m", image)
    symbols = [(int(a, 16), seg, sec, n) for a, seg, sec, n in re.findall(
        r"^([0-9a-fA-F]+) \(([^,]+),([^\)]+)\).* (\S+)$", symbols, re.M)]
    headers = objdump("--macho", "--private-headers")
    base, = re.findall(r"^\s*segname __TEXT\n\s*vmaddr " + HEX, headers, re.M)
    base = int(base, 16)
    sections = {(sg, sc): (int(va, 16), int(sz, 16)) for sc, sg, va, sz in re.findall(
        r"^\s*sectname (\S+)\n\s*segname (\S+)\n\s*addr " + HEX + r"\n\s*size " + HEX,
        headers, re.M)}
    assert ("__TEXT", "__eh_frame") not in sections, "requires compact unwind"
    segment = "__BOLT" if mode == "moved" else "__TEXT"
    text_va, size = sections[segment, "__text"]
    anchor, = [a for a, sg, sc, n in symbols if n == "_trace_anchor"]
    starts = sorted(int(s, 16) for s in objdump("--macho", "--function-starts").splitlines()
                    if re.fullmatch(r"[0-9a-fA-F]+", s))
    uw = objdump("--macho", "--unwind-info")
    offsets = re.findall(r"function offset=" + HEX + r", encoding(?:\[\d+\])?=" + HEX, uw)
    enc = {base + int(a, 16): int(e, 16) for a, e in offsets}
    last, = re.findall(r"function offset=" + HEX + r", 2nd level page offset=0x0+\b", uw)
    keys = sorted(enc)
    insns = {int(a, 16): (op, tail) for a, op, tail in re.findall(
        r"^[ \t]*([0-9a-fA-F]+):[ \t]+(\w+)[ \t]*([^\n]*)$", objdump("-d", "--no-show-raw-insn"), re.M)}
    frames = []
    for name in NAMES:
        old, = [a for a, sg, sc, n in symbols if (sg, sc, n) == ("__TEXT", "__text", name)]
        at, = [a for a, sg, sc, n in symbols if (sg, sc, n) == (segment, "__text", name)]
        end = min([text_va + size] + [s for s in starts if s > at]); assert at in starts and text_va <= at < end
        if mode == "moved":
            op, operands = insns[old]; assert op == "b" and int(operands.split()[0], 16) == at, name
        calls = [p for p, x in insns.items() if at <= p < end and x[0] == "bl"]
        call, = calls
        assert call + 4 in insns and any(at < p < end and call < p and x[0] == "ret" for p, x in insns.items()), name
        key = keys[bisect.bisect_right(keys, call) - 1]
        assert key <= call < base + int(last, 16) and enc[key] & 0x0f000000 in (0x02000000, 0x04000000), name
        if mode == "moved": assert text_va <= key <= call, (name, "not covered by a new compact entry")
        if frames:
            target = int(insns[call][1].split()[0], 16)
            assert target in (frames[-1]["start"], frames[-1]["input_start"]), (name, "unexpected callee")
        frames.append(dict(name=name, start=at, end=end, input_start=old, return_pc=call + 4,
                           compact_start=key, compact_encoding=enc[key]))
    if mode == "moved":
        assert len({f["compact_start"] for f in frames}) >= 2, "need distinct moved unwind entries"
    return dict(mode=mode, anchor=anchor, segment=segment, frames=frames)


def check_trace(layout, trace):
    lines = Path(trace).read_text().splitlines()
    anchor, = [int(s[7:], 16) for s in lines if re.fullmatch(r"anchor [0-9a-fA-F]+", s)]
    slide = anchor - layout["anchor"]
    seen = [(int(a, 16) - slide, int(b, 16) - slide) for a, b in re.findall(
        r"^frame ([0-9a-fA-F]+) ([0-9a-fA-F]+)$", "\n".join(lines), re.M)]
    observed = []
    for frame in layout["frames"]:
        # _Unwind_GetIP is the return PC (the instruction after bl). Region
        # starts may be shared by adjacent functions with the same encoding.
        matches = [(i, pc, region) for i, (pc, region) in enumerate(seen)
                   if pc == frame["return_pc"] and frame["start"] <= pc < frame["end"]
                   and region in {frame["start"], frame["compact_start"]}]
        assert len(matches) == 1, (frame["name"], "missing or ambiguous runtime frame", matches)
        i, pc, region = matches[0]
        observed.append(dict(name=frame["name"], index=i, unslid_pc=hex(pc),
                             unslid_region=hex(region), compact_start=hex(frame["compact_start"]),
                             segment=layout["segment"]))
    assert [x["index"] for x in observed] == list(range(observed[0]["index"], observed[0]["index"] + 3)), observed
    return {"frames": observed, "slide": hex(slide), "callback_count": len(seen)}


if __name__ == "__main__":
    cmd = sys.argv[1]
    if cmd == "layout":
        mode, path, out = sys.argv[2:]; assert mode in ("input", "moved")
        Path(out).write_text(json.dumps(layout(mode, path), indent=2))
    elif cmd == "trace":
        saved, trace = sys.argv[2:]; print(json.dumps(check_trace(json.loads(Path(saved).read_text()), trace)))
    else:
        raise SystemExit("expected layout or trace")
