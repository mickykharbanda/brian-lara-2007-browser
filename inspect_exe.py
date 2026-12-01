#!/usr/bin/env python3
"""Inspect a candidate Windows executable without running it."""
import argparse
import hashlib
from pathlib import Path

import pefile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    args = parser.parse_args()

    try:
        image = args.executable.read_bytes()
        pe = pefile.PE(data=image)
    except (OSError, pefile.PEFormatError) as error:
        parser.exit(2, f"{error}\n")

    sections = [(section, section.Name.rstrip(b"\0")) for section in pe.sections]
    imports = sorted(
        entry.dll.decode("ascii", errors="replace").upper()
        for entry in getattr(pe, "DIRECTORY_ENTRY_IMPORT", ())
    )
    entry_rva = pe.OPTIONAL_HEADER.AddressOfEntryPoint
    entry_section = pe.get_section_by_rva(entry_rva)
    print(args.executable.name)
    print(f"SHA-256  {hashlib.sha256(image).hexdigest()}")
    print(f"Entry RVA  0x{entry_rva:x}")
    print("Sections")
    for section, name in sections:
        print(f"  {name.decode(errors='replace') or '(unnamed)':12} "
              f"RVA 0x{section.VirtualAddress:08x}  "
              f"file bytes {section.SizeOfRawData:>9}  "
              f"entropy {section.get_entropy():.2f}")
    print(f"Imported DLLs  {', '.join(imports) or '(none)'}")

    if pe.FILE_HEADER.Machine != 0x14C:
        print("Blocked: Cricket 07's translator targets 32-bit x86.")
    elif any(name.lower().startswith(b".sforce") for _, name in sections):
        print("Blocked: StarForce wrapper section present.")
    elif entry_section is None or entry_rva - entry_section.VirtualAddress >= entry_section.SizeOfRawData:
        print("Blocked: the entry point is outside file-backed section data.")
    elif any(not name and section.get_entropy() > 7.5 for section, name in sections):
        print("Blocked: unnamed high-entropy section indicates a packed image.")
    else:
        print("Initial checks passed. Confirm the game code is visible in Ghidra before translating.")
        return 0
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
