"""Check newly emitted LSDAs by mapping their VM addresses through RX sections."""
import re
import sys

mode = sys.argv[1]
assert mode in ("split", "mixed")
dump = sys.stdin.read()
base = int(re.search(r"segname __TEXT\n\s*vmaddr (0x\w+)", dump)[1], 16)
rx = int(re.search(r"segname __BOLT\n\s*vmaddr (0x\w+)", dump)[1], 16)
sections = {}
for name, address, size, offset, typ, attributes in re.findall(
    r"sectname (\S+)\n\s*segname __BOLT\n\s*addr (0x\w+)\n\s*size (0x\w+)"
    r"\n\s*offset (\d+)\n\s*align [^\n]+\n\s*reloff \d+\n\s*nreloc \d+"
    r"\n\s*type (\S+)\nattributes ([^\n]+)",
    dump,
):
    assert typ == "S_REGULAR" and name not in sections
    sections[name] = (int(address, 16), int(size, 16), int(offset), attributes)
text, code_size, text_off, flags = sections["__text"]
assert text == rx and "SOME_INSTRUCTIONS" in flags
if mode == "split":
    assert set(sections) == {"__text", "__gcc_except_tab"}
    start, size, offset, attrs = sections["__gcc_except_tab"]
    assert "PURE_INSTRUCTIONS" in flags and "INSTRUCTIONS" not in attrs
    assert start == text + code_size and offset == text_off + code_size
else:
    assert set(sections) == {"__text"} and "PURE_INSTRUCTIONS" not in flags
    start, size, offset = text, code_size, text_off

with open(sys.argv[2], "rb") as f:
    data = f.read()
if len(sys.argv) == 4:
    # Apple unwinddump indexes the file with the image-relative LSDA offset.
    # Make that work for a one-page BSS, but do not materialize a large BSS.
    assert rx - base - text_off == int(sys.argv[3], 0)
count = 0
for function, lsda in re.findall(r"function offset=(0x\w+), LSDA offset=(0x\w+)", dump):
    fn = base + int(function, 16)
    if fn < rx:
        continue
    addr = base + int(lsda, 16)
    assert text <= fn < text + code_size and start <= addr < start + size
    assert data[offset + addr - start] == 0xFF, f"bad LPStart at {addr:#x}"
    count += 1
assert count > 0, "no relocated LSDA checked"
print(f"{count} relocated LSDA descriptors in {mode} RX sections")
