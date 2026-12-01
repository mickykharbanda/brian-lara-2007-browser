"""Inventory Windows DLL calls absent from the reference runtime."""
from pathlib import Path
from collections import defaultdict
import re
import sys
import pefile

image = pefile.PE(sys.argv[1])
host = Path(sys.argv[2])
supported = set()
for file in host.glob("*.c"):
    code = file.read_text()
    supported.update(re.findall(r'"([A-Za-z0-9_]+\.DLL![A-Za-z0-9_#]+)"', code))
    for macro, dll in re.findall(r'#define (\w+)\(name\)\s+IMPORT\("([^"]+)", name\)', code):
        supported.update(f"{dll}!{name}" for name in re.findall(rf"\b{macro}\((\w+)\)", code))
missing = defaultdict(list)
for module in image.DIRECTORY_ENTRY_IMPORT:
    dll = module.dll.decode().upper()
    for entry in module.imports:
        symbol = entry.name.decode() if entry.name else f"#{entry.ordinal}"
        if f"{dll}!{symbol}" not in supported:
            missing[dll].append(symbol)
for dll, symbols in missing.items():
    print(f"{dll} ({len(symbols)}): {', '.join(symbols)}")
