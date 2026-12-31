"""Prepare a single isolated Lost Bastille invasion experiment (CUSA01589 1.02)."""
import argparse
import hashlib
from pathlib import Path
import shutil
import struct
import zlib


MAP = "m10_16_00_00"
EVENT = f"ezstate/event_{MAP}.esd"
NAMES = "menu/text/english/npcmenu.fmg"
REG = "regulation.bnd.dcx"
HASHES = {
    EVENT: "2330d9f031689e45a6570c6c24e79b23c41a4fab1f727dae4ce1d54284093c5f",
    NAMES: "959a4dfb15814dfcfc33ee652023eb825a3c6dd277ab7313f2255e203c4727f5",
    REG: "1eff41e8b0ea4da10f65b9433bbd61ba04af271664077268a7760c4af1ee67a9",
}


def rows(data, base=0):
    count, = struct.unpack_from("<H", data, base + 10)
    return {key: base + offset for key, offset, _ in struct.iter_unpack(
        "<QQQ", data[base + 64:base + 64 + count * 24])}


def outfit(reg):
    data = bytearray(zlib.decompress(reg[76:]))
    count, = struct.unpack_from("<I", data, 12)
    for i in range(count):
        offset, name = struct.unpack_from("<II", data, 64 + i * 24 + 16)
        if data.startswith(b"NpcPlayerStatusParam.param\0", name):
            table = rows(data, offset)
            for key in (6940, 6950):
                # Right and left weapons, then the four armor slots.
                struct.pack_into("<I", data, table[key] + 108, 5200000)
                struct.pack_into("<I", data, table[key] + 120, 11040000)
                struct.pack_into("<4I", data, table[key] + 132, *range(11480100, 11480104))
            compressed = zlib.compress(data, 9)
            struct.pack_into(">II", reg, 28, len(data), len(compressed))
            return reg[:76] + compressed
    raise ValueError("NPC equipment table missing")


def rename(data, name):
    count, _, offsets = struct.unpack_from("<3I", data, 12)
    end = len(data)
    for i in range(count):
        index, first, last = struct.unpack_from("<3I", data, 28 + i * 12)
        for key in (6940, 6950):
            if first <= key <= last:
                struct.pack_into("<I", data, offsets + 4 * (index + key - first), end)
    data.extend((name + "\0").encode("utf-16-le"))
    struct.pack_into("<I", data, 4, len(data))


def prepare(game, source, run):
    files = {}
    for path, digest in HASHES.items():
        data = (game / path).read_bytes()
        if hashlib.sha256(data).hexdigest() != digest:
            raise ValueError(f"Unexpected {path}, expected stock CUSA01589 1.02")
        files[path] = bytearray(data)

    files[REG] = outfit(files[REG])
    rename(files[NAMES], "Onion Knight")
    # Map ESD group 2147483510, state 0 -> 2 (execute successful roll).
    # In 4017000 state 3, limit the lottery to the first of three zones.
    # The stock trigger, spawn selection, AI and defeat handler remain in charge.
    event = files[EVENT]
    struct.pack_into("<q", event, 241964, 147040)
    event[375032] = 0x41  # compact EzState integer 1

    if not (source / "savedata").is_dir():
        raise ValueError("Expected a user directory containing savedata")
    if run.is_relative_to(source) or run.is_relative_to(game):
        raise ValueError("Choose a fresh run directory outside both inputs")
    saves = list((source / "savedata").glob("*/*/GAME0000/userdata0001"))
    if len(saves) != 1:
        raise ValueError("Expected one slot-one save in the source profile")
    slot = bytearray(saves[0].read_bytes())
    # Only stage a character already in m10_16. Reject other layouts/maps.
    if len(slot) != 111292 or any(struct.unpack_from("<I", slot, off)[0] != 0x0A100000
                                  for off in (956, 6204, 6269)):
        raise ValueError("Expected a CUSA01589 1.02 Lost Bastille slot-one character")
    for pos in (924, 6208, 6273):
        struct.pack_into("<3f", slot, pos, -120.68, 9.3, 626.23)
    run.mkdir(parents=True, exist_ok=False)
    user = run / "user"
    for folder in ("savedata", "cache", "shader"):
        if (source / folder).is_dir():
            shutil.copytree(source / folder, user / folder)
    (user / saves[0].relative_to(source)).write_bytes(slot)
    for path, data in files.items():
        target = user / "vonline_override" / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)
    print(f'Enable Virtual Online, set DCP_BASTILLE_SPIKE=1 and launch with --no-launcher --user "{user}"')


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("game", type=Path)
    parser.add_argument("source", type=Path, help="User directory with a Lost Bastille save in slot one")
    parser.add_argument("run", help="New directory name under build/")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1] / "build"
    dest = (root / args.run).resolve()
    if dest.parent != root.resolve():
        parser.error("run must be one directory name under build/")
    try:
        prepare(args.game.resolve(), args.source.resolve(), dest)
    except (OSError, ValueError) as error:
        parser.error(str(error))
