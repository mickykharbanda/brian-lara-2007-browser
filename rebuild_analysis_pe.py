"""Build a local analysis PE from the unpacked image and recorded imports."""
from pathlib import Path
from struct import pack, pack_into
from ast import literal_eval
from collections import defaultdict

work = Path(__file__).resolve().parent / "work"
image = bytearray((work / "unpacked-mapped.bin").read_bytes())
imports = {}
for line in (work / "resolved-imports.txt").read_text().splitlines():
    addr, key = line.split(" ", 1)
    imports[int(addr, 16)] = literal_eval(key)
groups = defaultdict(list)
for offset in range(0x1d0000, 0x1d0408, 4):
    pointer = int.from_bytes(image[offset:offset+4], "little")
    if pointer in imports:
        dll, symbol = imports[pointer]
        groups[dll].append((offset, symbol))
assert sum(map(len, groups.values())) >= len(imports)

imp_rva = len(image)
table = bytearray(20 * (len(groups)+1))
for index, (dll, members) in enumerate(groups.items()):
    name_rva = imp_rva + len(table)
    table.extend(dll + b"\0")
    lookup = imp_rva + len(table)
    start = len(table)
    table.extend(bytes(4*(len(members)+1)))
    for member, (offset, symbol) in enumerate(members):
        if isinstance(symbol, int):
            hint = 0x80000000 | symbol
        else:
            if len(table) % 2:
                table.append(0)
            hint = imp_rva + len(table)
            table.extend(b"\0\0" + symbol + b"\0")
        pack_into("<I", table, start+4*member, hint)
        pack_into("<I", image, offset, hint)
    pack_into("<5I", table, index*20, lookup, 0, 0, name_rva, members[0][0])

def align(n, page):
    return (n + page - 1) // page * page

sections = [
    (b".text", 0x1000, 0x1cf000, 0x60000020),
    (b".data", 0x1d0000, 0x435000, 0xc0000040),
    (b".extra", 0x605000, imp_rva - 0x605000, 0xc0000040),
    (b".idata", imp_rva, len(table), 0xc0000040),
]
image.extend(table)
headers = bytearray(0x400)
headers[:2] = b"MZ"
pack_into("<I", headers, 0x3c, 0x80)
headers[0x80:0x84] = b"PE\0\0"
pack_into("<HHIIIHH", headers, 0x84, 0x14c, len(sections), 0, 0, 0, 0xe0, 0x010f)
opt = 0x98
pack_into("<H", headers, opt, 0x10b)
pack_into("<9I", headers, opt+4, 0x1cf000, 0x435000, 0, 0x1accaa,
          0x1000, 0x1d0000, 0x400000, 0x1000, 0x200)
pack_into("<6H", headers, opt+40, 4, 0, 0, 0, 4, 0)
pack_into("<II", headers, opt+56, align(len(image), 0x1000), len(headers))
pack_into("<H", headers, opt+68, 2)
pack_into("<6I", headers, opt+72, 0x100000, 0x1000, 0x100000, 0x1000, 0, 16)
pack_into("<II", headers, opt+104, imp_rva, len(table))
out = bytearray(headers)
for index, (name, rva, size, flags) in enumerate(sections):
    raw_size = align(size, 0x200)
    pack_into("<8s6I2HI", out, opt+0xe0+40*index, name, size, rva,
              raw_size, len(out), 0, 0, 0, 0, flags)
    out.extend(image[rva:rva+size])
    out.extend(bytes(raw_size-size))
(work / "ICC2007-analysis.exe").write_bytes(out)
