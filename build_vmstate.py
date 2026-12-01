#!/usr/bin/env python3
"""Builds ICC2007-vmstate.bin: the copy-protection's memory as the native game has it at match start.

The analysis executable holds the protection's interpreter before its companion library (blc2k7.dll) has
initialised it, so protected functions cannot run from it. This file carries the initialised state captured
from the game running under Wine (work/native-state/): the protection's part of the image, the companion
library, the second arena it allocates, and the addresses of the Windows functions that state refers to.

Layout: "BLVM", u32 region count, then per region u32 address, u32 length, bytes; then u32 export count and
per export u32 address, u8 name length, name ("MODULE!Function").
"""
import struct, sys
from pathlib import Path
import pefile

here = Path(__file__).resolve().parent
state = here / "work/native-state"
exe = pefile.PE(str(here / "work/ICC2007-analysis.exe"), fast_load=True).get_memory_mapped_image()
native = (state / "image.bin").read_bytes()
BASE, LO, HI = 0x400000, 0x00CC0000, 0x03351000

regions = []
def add(addr, data):
    if regions and regions[-1][0] + len(regions[-1][1]) == addr: regions[-1][1] += data
    else: regions.append([addr, bytearray(data)])

for page in [0x00A05000] + list(range(LO, HI, 4096)):
    a = exe[page - BASE: page - BASE + 4096].ljust(4096, b"\0")
    b = native[page - BASE: page - BASE + 4096].ljust(4096, b"\0")
    if a != b: add(page, b)
add(0x04BD0000, (state / "04bd0000.bin").read_bytes())
add(0x04CF0000, (state / "04cf0000.bin").read_bytes())

keep = ("kernel32.dll", "kernelbase.dll", "ntdll.dll", "user32.dll", "advapi32.dll", "msvcrt.dll", "gdi32.dll",
        "winmm.dll", "ole32.dll", "version.dll", "shell32.dll")
exports = []
for line in (state / "exports.txt").read_text(errors="replace").splitlines():
    addr, _, name = line.partition(" ")
    module, _, function = name.partition("!")
    if module.lower() in keep and function: exports.append((int(addr, 16), (module.upper() + "!" + function).encode()[:255]))

out = bytearray(b"BLVM") + struct.pack("<I", len(regions))
for addr, data in regions: out += struct.pack("<II", addr, len(data)) + data
out += struct.pack("<I", len(exports))
for addr, name in exports: out += struct.pack("<IB", addr, len(name)) + name
target = Path(sys.argv[1]) if len(sys.argv) > 1 else here / "work/ICC2007-vmstate.bin"
target.write_bytes(out)
print(f"{target}: {len(regions)} regions, {sum(len(d) for _, d in regions) >> 20} MiB, {len(exports)} exports")
