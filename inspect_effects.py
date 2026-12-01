"""Inventory compiled D3DX9 effect parameters, techniques, passes and states."""
import argparse
import json
import struct
from pathlib import Path


def inspect_effect(path):
    raw = path.read_bytes()
    if len(raw) < 24 or struct.unpack_from("<I", raw)[0] != 0xfeff0901:
        raise ValueError("expected a compiled D3DX9 effect")
    data = raw[8:]
    cursor = struct.unpack_from("<I", raw, 4)[0]

    def words(offset, count):
        if offset < 0 or offset + count * 4 > len(data):
            raise ValueError(f"truncated record at {offset:#x}")
        return struct.unpack_from(f"<{count}I", data, offset)

    def read(count):
        nonlocal cursor
        values = words(cursor, count)
        cursor += count * 4
        return values

    def skip(count, width):
        nonlocal cursor
        size = count * width
        if size > len(data) - cursor:
            raise ValueError(f"truncated records at {cursor:#x}")
        cursor += size

    def name(offset):
        size, = words(offset, 1)
        start = offset + 4
        if size > len(data) - start:
            raise ValueError(f"truncated name at {offset:#x}")
        return data[start:start + size].rstrip(b"\0").decode("ascii", "replace")

    parameter_count, technique_count, shader_count, object_count = read(4)
    parameters = []
    for _ in range(parameter_count):
        typedef, value, flags, annotations = read(4)
        param_type, param_class, param_name, semantic, elements = words(typedef, 5)
        parameters.append({
            "name": name(param_name), "semantic": name(semantic), "type": param_type,
            "class": param_class, "elements": elements, "value_offset": value, "flags": flags,
        })
        skip(annotations, 8)

    techniques = []
    for _ in range(technique_count):
        technique_name, annotations, pass_count = read(3)
        skip(annotations, 8)
        passes = []
        for _ in range(pass_count):
            pass_name, annotations, state_count = read(3)
            skip(annotations, 8)
            states = []
            for _ in range(state_count):
                operation, index, typedef, value = read(4)
                states.append({"operation": operation, "index": index,
                               "type_offset": typedef, "value_offset": value})
            passes.append({"name": name(pass_name), "states": states})
        techniques.append({"name": name(technique_name), "passes": passes})
    string_count, resource_count = read(2)
    return {"parameters": parameters, "techniques": techniques, "shader_slots": shader_count,
            "object_count": object_count, "strings": string_count, "resources": resource_count}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    effects = {}
    for path in sorted(args.directory.glob("*.fx")):
        try:
            effects[path.name] = inspect_effect(path)
        except (ValueError, struct.error) as error:
            parser.exit(1, f"{path.name}: {error}\n")
    if not effects:
        parser.exit(1, "No effect files found.\n")
    args.output.write_text(json.dumps(effects, indent=2) + "\n")
    print(f"Parsed {len(effects)} effects")


if __name__ == "__main__":
    main()
