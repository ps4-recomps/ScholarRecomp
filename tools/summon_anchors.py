"""List candidate bonfire and fog gate anchors in the owner's prepared 1.02 maps.

Run with python -I and the prepared game directory. Keep output under build/.
Coordinates are world space object origins, not validated NPC spawn points.
"""
import argparse
import csv
import struct
import sys
import zlib
from pathlib import Path


def u32(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


def param(data, base, expected):
    if data[base + 12:base + 44].split(b"\0")[0] != expected:
        raise ValueError(f"Expected {expected!r} in 1.02 data")
    count = struct.unpack_from("<H", data, base + 10)[0]
    return {u32(data, p): u32(data, base + u32(data, p + 8))
            for p in range(base + 64, base + 64 + count * 24, 24)}


def parts(data):
    if not data.startswith(b"MSB "):
        raise ValueError("Expected a Scholar MSB")
    section = 16
    while section:
        count = u32(data, section + 4)
        name = u32(data, section + 8)
        if data.startswith("PARTS_PARAM_ST\0".encode("utf-16le"), name):
            for i in range(count - 1):
                part = u32(data, section + 16 + i * 8)
                start = part + u32(data, part)
                model = data[start:start + 64].decode("utf-16le", errors="replace").split("\0")[0]
                if model.startswith(("o00_0100_", "o00_0500_", "o00_0501_")):
                    yield model, u32(data, part + 160), struct.unpack_from("<3f", data, part + 16)
            return
        following = u32(data, section + 8 + count * 8)
        if following and following <= section:
            raise ValueError("Invalid MSB section chain")
        section = following
    raise ValueError("Missing MSB parts")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("game", type=Path)
    root = parser.parse_args().game
    raw = zlib.decompress((root / "regulation.bnd.dcx").read_bytes()[76:])
    fires = param(raw, u32(raw, 80 + 24 * 136), b"MAP_OBJECT_BONFIRE_PARAM")
    gates = param(raw, u32(raw, 80 + 24 * 148), b"MAP_OBJECT_WHITE_DOOR_PARAM")
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(("map", "kind", "model", "instance", "param", "door_type", "x", "y", "z"))
    for folder in sorted((root / "map").glob("m??_??_00_00")):
        name = folder.name
        path = root / "param" / f"mapobjectinstanceparam_{name}.param"
        objects = param(path.read_bytes(), 0, b"MAP_OBJECT_INSTANCE_PARAM")
        for model, instance, xyz in parts((folder / f"{name}.msb").read_bytes()):
            key = objects.get(instance)
            fire = model.startswith("o00_0100_")
            if key in (fires if fire else gates):
                out.writerow((name, "bonfire" if fire else "fog", model, instance, key,
                              "" if fire else gates[key], *xyz))


if __name__ == "__main__":
    main()
