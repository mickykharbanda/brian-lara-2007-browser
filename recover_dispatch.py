"""Add validated x86 dispatch targets to the Ghidra export for this image."""
import argparse
import json
import re
import struct
from pathlib import Path

from capstone import Cs, CS_ARCH_X86, CS_MODE_32

BASE = 0x400000
DISPATCH_BASE = 0xCC6000
# The dispatcher masks an opcode to seven bits, reads an image-relative
# offset, adds the module base, and jumps to the selected code fragment.
DISPATCH = re.compile(
    rb"\xe8\x00\x00\x00\x00\x58\x89\xc1\x81\xc0(.{4})"
    rb"\x81\xc1(.{4})\x01\xd0\x8b\x00\x01\xc8\xff\xe0",
    re.DOTALL,
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("functions", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    image = args.image.read_bytes()
    functions = json.loads(args.functions.read_text())
    disassembler = Cs(CS_ARCH_X86, CS_MODE_32)
    entries = {function["entry"] for function in functions["functions"]}
    occupied = [
        (start, end)
        for function in functions["functions"]
        for start, end in function["ranges"]
    ]
    # Entry offset stored in the dispatch module header, and its first
    # direct transfer into the interpreter body.
    entry = DISPATCH_BASE + struct.unpack_from("<I", image, DISPATCH_BASE - BASE + 0x18)[0]
    if entry != 0x1122dd5:
        raise SystemExit("Unexpected dispatch module entry.")
    targets = {entry, 0x1449d78}
    for match in DISPATCH.finditer(image):
        pc = BASE + match.start() + 5
        table = (pc + int.from_bytes(match[1], "little")) & 0xffffffff
        origin = (pc + int.from_bytes(match[2], "little")) & 0xffffffff
        if origin != DISPATCH_BASE or not BASE <= table <= BASE + len(image) - 512:
            continue
        for offset in struct.unpack_from("<128I", image, table - BASE):
            target = (origin + offset) & 0xffffffff
            # The header at the module base is data and contains plausible
            # x86 byte sequences when mistaken for dispatch destinations.
            if not DISPATCH_BASE + 0x1000 <= target < BASE + len(image):
                continue
            raw = image[target - BASE:target - BASE + 24]
            if raw[:4] == bytes(4) or len(list(disassembler.disasm(raw, target, count=3))) < 3:
                continue
            targets.add(target)

    added = {
        target for target in targets - entries
        if not any(start <= target < end for start, end in occupied)
    }
    if 0x12df2e8 not in targets:
        raise SystemExit("The observed startup dispatch target was not found.")
    # The translator may reach this loop header from an independently
    # translated switch fragment. It requires its own callable entry.
    if 0x53da90 not in entries:
        added.add(0x53da90)
    for target in sorted(added):
        functions["functions"].append({
            "entry": target,
            "name": f"dispatch_{target:08x}",
            "ranges": [[target, target + 1]],
        })
    args.output.write_text(json.dumps(functions))
    print(f"Added {len(added)} dispatch targets")


if __name__ == "__main__":
    main()
