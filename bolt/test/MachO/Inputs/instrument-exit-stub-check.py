import re
import subprocess


def dump(objdump, path, *flags):
    text = subprocess.check_output([objdump, "--macho", *flags, path], text=True)
    return text.split("\n", 1)[1]  # Drop the line with the file name.


def section(headers, segname, sectname):
    m = re.search(
        rf"sectname {sectname}\n\s+segname {segname}\n\s+addr (0x[0-9a-f]+)\n"
        rf"\s+size (0x[0-9a-f]+)\n\s+offset (\d+)\n",
        headers,
    )
    return (int(m[1], 16), int(m[2], 16), int(m[3])) if m else None
