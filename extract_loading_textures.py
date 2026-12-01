"""Extract original textures or front-end animations from a retail BAG."""
import argparse
from pathlib import Path, PureWindowsPath
from struct import unpack_from


def extract(archive, data_dirs):
    data = archive.read_bytes()
    reserved, count = unpack_from("<2I", data)
    names = 8 + count * 8
    if reserved or not count or names + count * 64 > len(data):
        raise ValueError("Unexpected loading archive header")
    lengths = unpack_from(f"<{count}I", data, 8)
    sizes = unpack_from(f"<{count}I", data, 8 + count * 4)
    header_end = names + count * 68
    offsets = unpack_from(f"<{count}I", data, names + count * 64)
    suffix = Path(archive).name.lower()
    relative_offsets = suffix == "sharedtextures.bag"
    base = (header_end + 511) & ~511
    offset = (header_end + 2047) & ~2047
    pending = {}
    for index, (length, size) in enumerate(zip(lengths, sizes)):
        start = names + index * 64
        name = PureWindowsPath(data[start:start + length].decode("ascii"))
        if (not 0 < length < 64 or data[start + length] or name.is_absolute()
                or name.anchor or ".." in name.parts or not name.parts
                or name.suffix.lower() not in {".dds", ".bin"} or name in pending):
            raise ValueError(f"Invalid texture path at record {index}")
        signature = b"DDS |\0\0\0" if name.suffix.lower() == ".dds" else b"\1\0\0\0"
        if relative_offsets:
            offset = base + offsets[index]
        if (size < len(signature)
                or offset + size > len(data) or data[offset:offset + len(signature)] != signature):
            raise ValueError(f"Invalid payload for {name}")
        pending[name] = (offset, size)
        offset = (offset + size + 2047) & ~2047
    if not relative_offsets and offset != len(data):
        raise ValueError("Archive payload size did not match its index")
    for root in data_dirs:
        for name, (start, size) in pending.items():
            destination = root.joinpath(*name.parts)
            destination.parent.mkdir(parents=True, exist_ok=True)
            destination.write_bytes(data[start:start + size])
    return len(pending)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("data_dirs", nargs="+", type=Path)
    args = parser.parse_args()
    print(f"Extracted {extract(args.archive, args.data_dirs)} game assets")
