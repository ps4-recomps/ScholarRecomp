#!/usr/bin/env python3
"""Build Xbox and Nintendo button-prompt font packs for ds2-sotfs from the owner's own
PS4 prepared dump and Steam PC DX11 installation.

How it works:
  - Dark Souls II: SotFS stores all controller button prompt icons on texture sheet 0
    (`FeFont_Big_0000_*.tpf` and `FeFont_Small_0000_*.tpf`, 512x512 BC3/DXT5) inside
    `font/<lang>/fefont_big.fontbnd.dcx` and `fefont_small.fontbnd.dcx`.
  - Both PS4 and PC share byte-for-byte identical `.ccm` glyph UV tables.
  - This tool copies the official PC Xbox button prompt atlas into the PS4 TPF slot:
      * Xbox pack: swaps Start (▷) <-> Back (◁) so Start matches PS4 OPTIONS and
        Back matches PS4 Touchpad, then PS4 Thin1DThin-swizzles the BC3 blocks.
      * Nintendo pack: additionally swaps Y <-> X and B <-> A (plus the second A <-> B
        confirm/cancel pair on row 2 of FeFont_Small) for Nintendo-printed ABXY shells.
  - Output goes to `<out>/xbox/font/<lang>/...` and `<out>/nintendo/font/<lang>/...`.
    Copy `<out>` to `<user_dir>/prompts/` (on Android: `/sdcard/Android/data/org.ps4recomps.scholarrecomp/files/user/prompts/`)
    and select Xbox or Nintendo in the R3+L2 / Insert menu (or `button_prompts = xbox|nintendo` in `ds2.ini`).
"""

import argparse
import os
import struct
import sys
import zlib
from typing import Dict, List, Tuple


def decompress_dcx(data: bytes) -> Tuple[bytes, bytes, int]:
    if data[:4] != b"DCX\x00":
        raise ValueError("Not a DCX file")
    dcs = data.find(b"DCS\x00")
    dca = data.find(b"DCA\x00")
    if dcs < 0 or dca < 0:
        raise ValueError("Unsupported DCX structure")
    uncomp_sz, comp_sz = struct.unpack(">II", data[dcs + 4 : dcs + 12])
    dca_sz = struct.unpack(">I", data[dca + 4 : dca + 8])[0]
    header = data[: dca + dca_sz]
    payload = zlib.decompress(data[dca + dca_sz : dca + dca_sz + comp_sz])
    if len(payload) != uncomp_sz:
        raise ValueError(f"DCX size mismatch: got {len(payload)}, expected {uncomp_sz}")
    return payload, header, dcs


def compress_dcx(payload: bytes, orig_header: bytes, dcs_off: int) -> bytes:
    comp = zlib.compress(payload, level=6)
    hdr = bytearray(orig_header)
    struct.pack_into(">II", hdr, dcs_off + 4, len(payload), len(comp))
    return bytes(hdr) + comp


def parse_bnd4_entries(data: bytes) -> List[Tuple[str, int, int]]:
    if data[:4] != b"BND4":
        raise ValueError("Not a BND4 archive")
    file_count = struct.unpack("<I", data[12:16])[0]
    entry_size = struct.unpack("<Q", data[32:40])[0]
    unicode_flag = (data[49] & 1) != 0
    entries = []
    off = 64
    for _ in range(file_count):
        e = data[off : off + entry_size]
        off += entry_size
        comp_sz = struct.unpack("<Q", e[8:16])[0]
        if entry_size == 36:
            data_off = struct.unpack("<I", e[24:28])[0]
            name_off = struct.unpack("<I", e[32:36])[0]
        elif entry_size == 32:
            data_off = struct.unpack("<I", e[16:20])[0]
            name_off = struct.unpack("<I", e[24:28])[0]
        else:
            raise ValueError(f"Unsupported BND4 entry size {entry_size}")
        if unicode_flag:
            end = name_off
            while end + 1 < len(data) and (data[end] != 0 or data[end + 1] != 0):
                end += 2
            name = data[name_off:end].decode("utf-16-le", errors="replace")
        else:
            end = data.find(b"\x00", name_off)
            name = data[name_off:end].decode("utf-8", errors="replace")
        entries.append((name, data_off, comp_sz))
    return entries


def extract_pc_bc3_sheet0(pc_bnd: bytes) -> Tuple[int, int, bytes]:
    for name, doff, dsz in parse_bnd4_entries(pc_bnd):
        if name.lower().endswith("_0000_win64.tpf") or name.lower().endswith("_0000.tpf"):
            tpf = pc_bnd[doff : doff + dsz]
            file_off, file_sz = struct.unpack("<II", tpf[16:24])
            dds = tpf[file_off : file_off + file_sz]
            if dds[:4] != b"DDS ":
                raise ValueError(f"Expected DDS inside {name}")
            h, w = struct.unpack("<II", dds[12:20])
            fourcc = dds[84:88]
            if fourcc != b"DXT5":
                raise ValueError(f"Expected DXT5/BC3 inside {name}, got {fourcc!r}")
            raw = dds[128 : 128 + (w // 4) * (h // 4) * 16]
            return w, h, raw
    raise FileNotFoundError("Sheet 0 TPF not found in PC fontbnd")


def decode_bc3_block(block: bytes) -> List[Tuple[int, int, int, int]]:
    a0, a1 = block[0], block[1]
    abits = int.from_bytes(block[2:8], "little")
    c0, c1 = struct.unpack("<HH", block[8:12])
    cbits = struct.unpack("<I", block[12:16])[0]
    alphas = [a0, a1]
    if a0 > a1:
        for k in range(1, 7):
            alphas.append(((7 - k) * a0 + k * a1) // 7)
    else:
        for k in range(1, 5):
            alphas.append(((5 - k) * a0 + k * a1) // 5)
        alphas.extend([0, 255])

    def rgb565(c: int) -> Tuple[int, int, int]:
        return (((c >> 11) & 31) * 255 // 31, ((c >> 5) & 63) * 255 // 63, (c & 31) * 255 // 31)

    r0, g0, b0 = rgb565(c0)
    r1, g1, b1 = rgb565(c1)
    cols = [
        (r0, g0, b0),
        (r1, g1, b1),
        ((2 * r0 + r1) // 3, (2 * g0 + g1) // 3, (2 * b0 + b1) // 3),
        ((r0 + 2 * r1) // 3, (g0 + 2 * g1) // 3, (b0 + 2 * b1) // 3),
    ]
    pixels = []
    for i in range(16):
        c = cols[(cbits >> (i * 2)) & 3]
        a = alphas[(abits >> (i * 3)) & 7]
        pixels.append((c[0], c[1], c[2], a))
    return pixels


def encode_bc3_block(pixels: List[Tuple[int, int, int, int]]) -> bytes:
    # Alpha endpoints
    al = [p[3] for p in pixels]
    a_min, a_max = min(al), max(al)
    if a_min == a_max:
        a0, a1 = a_max, a_min
        abits = 0
    else:
        a0, a1 = a_max, a_min
        pal = [a0, a1] + [((7 - k) * a0 + k * a1) // 7 for k in range(1, 7)]
        abits = 0
        for i, av in enumerate(al):
            best_j = min(range(8), key=lambda j: abs(pal[j] - av))
            abits |= best_j << (i * 3)

    # Color endpoints from opaque/visible pixels (avoid black transparent pixels polluting endpoints)
    vis = [(p[0], p[1], p[2]) for p in pixels if p[3] > 8]
    if not vis:
        vis = [(0, 0, 0)]
    min_r = min(c[0] for c in vis)
    min_g = min(c[1] for c in vis)
    min_b = min(c[2] for c in vis)
    max_r = max(c[0] for c in vis)
    max_g = max(c[1] for c in vis)
    max_b = max(c[2] for c in vis)

    def to565(r: int, g: int, b: int) -> int:
        return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)

    c0 = to565(max_r, max_g, max_b)
    c1 = to565(min_r, min_g, min_b)
    if c0 < c1:
        c0, c1 = c1, c0
    if c0 == c1:
        cbits = 0
    else:
        def from565(c: int) -> Tuple[int, int, int]:
            return (((c >> 11) & 31) * 255 // 31, ((c >> 5) & 63) * 255 // 63, (c & 31) * 255 // 31)

        r0, g0, b0 = from565(c0)
        r1, g1, b1 = from565(c1)
        cols = [
            (r0, g0, b0),
            (r1, g1, b1),
            ((2 * r0 + r1) // 3, (2 * g0 + g1) // 3, (2 * b0 + b1) // 3),
            ((r0 + 2 * r1) // 3, (g0 + 2 * g1) // 3, (b0 + 2 * b1) // 3),
        ]
        cbits = 0
        for i, p in enumerate(pixels):
            if p[3] <= 8:
                best_j = 1
            else:
                best_j = min(
                    range(4),
                    key=lambda j: (cols[j][0] - p[0]) ** 2
                    + (cols[j][1] - p[1]) ** 2
                    + (cols[j][2] - p[2]) ** 2,
                )
            cbits |= best_j << (i * 2)

    return bytes([a0, a1]) + abits.to_bytes(6, "little") + struct.pack("<HHI", c0, c1, cbits)


def swap_bc3_blocks(raw: bytearray, w: int, r1: Tuple[int, int, int, int], r2: Tuple[int, int, int, int]) -> None:
    """Lossless BC3 block swap when both rectangles are 4px-aligned and identical in size."""
    bw = w // 4
    x1, y1, rw, rh = r1
    x2, y2, rw2, rh2 = r2
    assert rw == rw2 and rh == rh2 and (x1 % 4 == 0) and (y1 % 4 == 0) and (x2 % 4 == 0) and (y2 % 4 == 0)
    assert (rw % 4 == 0) and (rh % 4 == 0)
    for dy in range(rh // 4):
        for dx in range(rw // 4):
            o1 = ((y1 // 4 + dy) * bw + (x1 // 4 + dx)) * 16
            o2 = ((y2 // 4 + dy) * bw + (x2 // 4 + dx)) * 16
            tmp = bytes(raw[o1 : o1 + 16])
            raw[o1 : o1 + 16] = raw[o2 : o2 + 16]
            raw[o2 : o2 + 16] = tmp


def swap_pixel_rects_in_bc3(
    raw: bytearray, w: int, h: int, r1: Tuple[int, int, int, int], r2: Tuple[int, int, int, int]
) -> None:
    """Swap two arbitrary pixel rectangles inside a linear BC3 buffer, re-encoding ONLY the
    touched 4x4 blocks (used when glyph rows share a 4x4 BC3 block boundary, e.g. FeFont_Small)."""
    bw = w // 4
    x1, y1, rw, rh = r1
    x2, y2, rw2, rh2 = r2
    assert rw == rw2 and rh == rh2

    # Collect every 4x4 block touched by r1 or r2
    touched = set()
    for rx, ry in ((x1, y1), (x2, y2)):
        for by in range(ry // 4, (ry + rh + 3) // 4):
            for bx in range(rx // 4, (rx + rw + 3) // 4):
                touched.add((bx, by))

    decoded: Dict[Tuple[int, int], List[Tuple[int, int, int, int]]] = {}
    for bx, by in touched:
        off = (by * bw + bx) * 16
        decoded[(bx, by)] = decode_bc3_block(bytes(raw[off : off + 16]))

    def get_px(x: int, y: int) -> Tuple[int, int, int, int]:
        return decoded[(x // 4, y // 4)][(y % 4) * 4 + (x % 4)]

    def set_px(x: int, y: int, val: Tuple[int, int, int, int]) -> None:
        decoded[(x // 4, y // 4)][(y % 4) * 4 + (x % 4)] = val

    for dy in range(rh):
        for dx in range(rw):
            p1 = get_px(x1 + dx, y1 + dy)
            p2 = get_px(x2 + dx, y2 + dy)
            set_px(x1 + dx, y1 + dy, p2)
            set_px(x2 + dx, y2 + dy, p1)

    for bx, by in touched:
        off = (by * bw + bx) * 16
        raw[off : off + 16] = encode_bc3_block(decoded[(bx, by)])


def swizzle_ps4_1dthin_bc3(linear: bytes, w: int, h: int) -> bytes:
    """Swizzle linear BC3 blocks into PS4 Thin1DThin 8x8-block Morton micro-tiles."""
    bw, bh = w // 4, h // 4
    out = bytearray(len(linear))

    def morton8(i: int) -> Tuple[int, int]:
        return (
            (i & 1) | ((i >> 1) & 2) | ((i >> 2) & 4),
            ((i >> 1) & 1) | ((i >> 2) & 2) | ((i >> 3) & 4),
        )

    dst_idx = 0
    for ty in range(bh // 8):
        for tx in range(bw // 8):
            for i in range(64):
                lx, ly = morton8(i)
                src_off = ((ty * 8 + ly) * bw + (tx * 8 + lx)) * 16
                out[dst_idx : dst_idx + 16] = linear[src_off : src_off + 16]
                dst_idx += 16
    return bytes(out)


def transform_atlas(pc_linear: bytes, w: int, h: int, is_big: bool, layout: str) -> bytes:
    buf = bytearray(pc_linear)
    if is_big:
        # Row 0 (40x40 exact 4px-aligned cells): [0]=Y, [1]=X, [2]=B, [3]=A, [4]=Start, [5]=Back.
        # PS4 places Touchpad in [4] and OPTIONS in [5], so swap Start <-> Back for both Xbox & Nintendo.
        swap_bc3_blocks(buf, w, (160, 0, 40, 40), (200, 0, 40, 40))
        if layout == "nintendo":
            swap_bc3_blocks(buf, w, (0, 0, 40, 40), (40, 0, 40, 40))     # Y <-> X
            swap_bc3_blocks(buf, w, (80, 0, 40, 40), (120, 0, 40, 40))   # B <-> A
    else:
        # FeFont_Small: Row 0 y=[0,26) (28px cell pitch), Row 1 y=[27,53).
        # PS4 puts OPTIONS in Row 0 cell 5 (x=140) and Touchpad in Row 0 cell 15 (x=428);
        # PC puts Back in cell 5 and Start in cell 15 -> swap them for both Xbox & Nintendo.
        swap_pixel_rects_in_bc3(buf, w, h, (140, 0, 28, 26), (428, 0, 28, 26))
        if layout == "nintendo":
            swap_pixel_rects_in_bc3(buf, w, h, (0, 0, 28, 26), (28, 0, 28, 26))     # Y <-> X
            swap_pixel_rects_in_bc3(buf, w, h, (56, 0, 28, 26), (84, 0, 28, 26))    # B <-> A
            swap_pixel_rects_in_bc3(buf, w, h, (84, 27, 28, 26), (112, 27, 28, 26)) # Row 1 A <-> B
    return swizzle_ps4_1dthin_bc3(bytes(buf), w, h)


def patch_ps4_fontbnd(ps4_dcx: bytes, pc_dcx: bytes, is_big: bool, layout: str) -> bytes:
    ps4_bnd, ps4_hdr, dcs_off = decompress_dcx(ps4_dcx)
    pc_bnd, _, _ = decompress_dcx(pc_dcx)
    w, h, pc_linear = extract_pc_bc3_sheet0(pc_bnd)
    swizzled = transform_atlas(pc_linear, w, h, is_big, layout)

    out_bnd = bytearray(ps4_bnd)
    patched = False
    for name, doff, dsz in parse_bnd4_entries(ps4_bnd):
        if name.lower().endswith("_0000_ps4.tpf"):
            tpf = ps4_bnd[doff : doff + dsz]
            file_off, file_sz = struct.unpack("<II", tpf[16:24])
            if file_sz != len(swizzled):
                raise ValueError(f"PS4 TPF payload size {file_sz} != {len(swizzled)} in {name}")
            out_bnd[doff + file_off : doff + file_off + file_sz] = swizzled
            patched = True
            break
    if not patched:
        raise FileNotFoundError("Sheet 0 PS4 TPF not found in PS4 fontbnd")
    return compress_dcx(bytes(out_bnd), ps4_hdr, dcs_off)


def main() -> int:
    ap = argparse.ArgumentParser(description="Build Xbox & Nintendo DS2 button-prompt font packs")
    ap.add_argument("--ps4-dir", required=True, help="Prepared PS4 app0 directory (contains font/)")
    ap.add_argument("--pc-dir", required=True, help="Steam PC DS2 Game directory (contains font/)")
    ap.add_argument("--out", required=True, help="Output prompts directory (creates xbox/ and nintendo/)")
    ap.add_argument(
        "--langs",
        nargs="*",
        default=None,
        help="Optional list of language folders (default: all languages present in both PS4 and PC)",
    )
    args = ap.parse_args()

    ps4_font = os.path.join(args.ps4_dir, "font")
    pc_font = os.path.join(args.pc_dir, "font")
    if not os.path.isdir(ps4_font) or not os.path.isdir(pc_font):
        print(f"Error: font/ folder missing in --ps4-dir ({ps4_font}) or --pc-dir ({pc_font})", file=sys.stderr)
        return 1

    pc_langs = {d.lower(): d for d in os.listdir(pc_font) if os.path.isdir(os.path.join(pc_font, d))}
    ps4_langs = sorted(d for d in os.listdir(ps4_font) if os.path.isdir(os.path.join(ps4_font, d)))
    wanted = {l.lower() for l in args.langs} if args.langs else None

    built = 0
    for lang in ps4_langs:
        if wanted and lang.lower() not in wanted:
            continue
        pc_lang = pc_langs.get(lang.lower())
        if not pc_lang:
            continue
        for ps4_name, pc_name, is_big in (
            ("fefont_big.fontbnd.dcx", "FeFont_Big.fontbnd.dcx", True),
            ("fefont_small.fontbnd.dcx", "FeFont_Small.fontbnd.dcx", False),
        ):
            ps4_path = os.path.join(ps4_font, lang, ps4_name)
            pc_path = os.path.join(pc_font, pc_lang, pc_name)
            if not os.path.isfile(ps4_path) or not os.path.isfile(pc_path):
                continue
            ps4_data = open(ps4_path, "rb").read()
            pc_data = open(pc_path, "rb").read()
            for layout in ("xbox", "nintendo"):
                patched = patch_ps4_fontbnd(ps4_data, pc_data, is_big, layout)
                dst_dir = os.path.join(args.out, layout, "font", lang)
                os.makedirs(dst_dir, exist_ok=True)
                dst_path = os.path.join(dst_dir, ps4_name)
                with open(dst_path, "wb") as f:
                    f.write(patched)
                built += 1
        print(f"Built xbox & nintendo prompts for '{lang}'")

    print(f"Done: wrote {built} patched font bundles to {args.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
