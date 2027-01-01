#!/usr/bin/env python3
"""Generates all platform app icons from packaging/icons/app-icon-master.png.

Outputs (all committed, so building the port needs no image-processing tools):
  - packaging/icons/app-icon-{16,24,32,48,64,128,256,512}.png  (Linux/Steam Deck hicolor & runtime window)
  - packaging/icons/app-icon.ico                               (Windows x64 executable & taskbar)
  - packaging/icons/app-icon.icns                              (macOS Apple Silicon app bundle)
  - packaging/icons/app-icon-android-{48,72,96,144,192}.png    (Android legacy square mipmaps)
  - packaging/icons/app-icon-android-round-{48..192}.png       (Android legacy round mipmaps)
  - packaging/icons/app-icon-android-fg-{108..432}.png         (Android adaptive foregrounds)

--check verifies all committed outputs using only the Python standard library.
Regenerating from app-icon-master.png requires Pillow (`pip install pillow`).

  python -I tools/make-app-icon.py
  python -I tools/make-app-icon.py --check
"""
import argparse
import io
import math
import pathlib
import struct
import sys
import zlib

ROOT = pathlib.Path(__file__).resolve().parent.parent
ICONS = ROOT / "packaging" / "icons"
ANDROID_RES = ROOT / "android" / "res"
MASTER = ICONS / "app-icon-master.png"

PNG_SIZES = (16, 24, 32, 48, 64, 128, 256, 512)
ICO_SIZES = (16, 24, 32, 48, 64, 128, 256)
# Apple ICNS PNG chunks (Big Sur+ supports PNG payloads for all sizes).
ICNS_ENTRIES = (
    (b"icp4", 16),
    (b"icp5", 32),
    (b"icp6", 64),
    (b"ic07", 128),
    (b"ic08", 256),
    (b"ic09", 512),
    (b"ic10", 1024),
    (b"ic11", 32),   # 16x16@2x
    (b"ic12", 64),   # 32x32@2x
    (b"ic13", 256),  # 128x128@2x
    (b"ic14", 512),  # 256x256@2x
)
ANDROID_DENSITIES = (
    ("mdpi", 48, 108),
    ("hdpi", 72, 162),
    ("xhdpi", 96, 216),
    ("xxhdpi", 144, 324),
    ("xxxhdpi", 192, 432),
)
PNG_SIGNATURE = bytes([0x89]) + b"PNG" + bytes([0x0D, 0x0A, 0x1A, 0x0A])

# Launcher accent gold (#E0BB32) from src/dcp_accent.h
ACCENT_TOP = (0xF2, 0xDC, 0x8A)
ACCENT_MID = (0xE0, 0xBB, 0x32)
ACCENT_BOT = (0x98, 0x71, 0x1E)
RIM_DARK = (0x1D, 0x14, 0x0D)


def rgba_pixels(png):
    width, height = struct.unpack(">II", png[16:24])
    data, pos = b"", 8
    while pos < len(png):
        length, kind = struct.unpack(">I4s", png[pos:pos + 8])
        if kind == b"IDAT":
            data += png[pos + 8:pos + 8 + length]
        pos += 12 + length
    raw, stride = zlib.decompress(data), width * 4
    rows, prev = [], bytearray(stride)
    for y in range(height):
        kind = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for x in range(stride):
            left = line[x - 4] if x >= 4 else 0
            up = prev[x]
            corner = prev[x - 4] if x >= 4 else 0
            if kind == 1:
                line[x] = (line[x] + left) & 255
            elif kind == 2:
                line[x] = (line[x] + up) & 255
            elif kind == 3:
                line[x] = (line[x] + (left + up) // 2) & 255
            elif kind == 4:
                p = left + up - corner
                pa, pb, pc = abs(p - left), abs(p - up), abs(p - corner)
                line[x] = (line[x] + (left if pa <= pb and pa <= pc else up if pb <= pc else corner)) & 255
        rows.append(line)
        prev = line
    return rows


def dib_frame(png):
    rows = rgba_pixels(png)
    size = len(rows)
    pixels, mask = b"", b""
    for line in reversed(rows):
        pixels += b"".join(bytes((line[i + 2], line[i + 1], line[i], line[i + 3])) for i in range(0, size * 4, 4))
        bits = "".join("1" if line[i + 3] == 0 else "0" for i in range(0, size * 4, 4)).ljust((size + 31) // 32 * 32, "0")
        mask += int(bits, 2).to_bytes(len(bits) // 8, "big")
    header = struct.pack("<IiiHHIIiiII", 40, size, size * 2, 1, 32, 0, len(pixels) + len(mask), 0, 0, 0, 0)
    return header + pixels + mask


def build_ico(pngs):
    frames = [(size, pngs[size] if size == 256 else dib_frame(pngs[size])) for size in ICO_SIZES]
    out = struct.pack("<HHH", 0, 1, len(frames))
    offset = 6 + 16 * len(frames)
    for size, data in frames:
        out += struct.pack("<BBBBHHII", size % 256, size % 256, 0, 0, 1, 32, len(data), offset)
        offset += len(data)
    return out + b"".join(data for _, data in frames)


def build_icns(pngs):
    chunks = []
    for ostype, size in ICNS_ENTRIES:
        payload = pngs[size]
        chunks.append(struct.pack(">4sI", ostype, 8 + len(payload)) + payload)
    body = b"".join(chunks)
    return struct.pack(">4sI", b"icns", 8 + len(body)) + body


def alpha_range(rows, offset):
    values = [line[i] for line in rows for i in range(offset, len(line), 4)]
    return min(values), max(values)


def check_png(path, expected_size, require_transparent_corners=True):
    if not path.is_file():
        return f"missing {path.relative_to(ROOT)}"
    png = path.read_bytes()
    if png[:8] != PNG_SIGNATURE:
        return f"{path.relative_to(ROOT)} is not a PNG"
    width, height, depth, color = struct.unpack(">IIBB", png[16:26])
    if (width, height, depth, color) != (expected_size, expected_size, 8, 6):
        return f"{path.relative_to(ROOT)} is not an 8-bit RGBA {expected_size}x{expected_size} PNG"
    if require_transparent_corners:
        rows = rgba_pixels(png)
        if rows[0][3] != 0 or rows[0][-1] != 0 or rows[-1][3] != 0 or rows[-1][-1] != 0:
            return f"{path.relative_to(ROOT)} does not have transparent corners"
    return None


def verify():
    """Checks committed ICO, ICNS, desktop PNGs, and Android mipmap PNGs + XMLs."""
    problems = []

    # 1. Windows ICO
    ico_path = ICONS / "app-icon.ico"
    if not ico_path.is_file():
        problems.append("missing packaging/icons/app-icon.ico")
    else:
        ico = ico_path.read_bytes()
        reserved, kind, count = struct.unpack("<HHH", ico[:6])
        if (reserved, kind) != (0, 1):
            problems.append("app-icon.ico is not an icon file")
        if count != len(ICO_SIZES):
            problems.append(f"app-icon.ico has {count} frames, expected {len(ICO_SIZES)}")
        for index in range(min(count, len(ICO_SIZES))):
            width, height, _, _, planes, bits, length, offset = struct.unpack(
                "<BBBBHHII", ico[6 + 16 * index:22 + 16 * index])
            width, height = width or 256, height or 256
            data = ico[offset:offset + length]
            expected = ICO_SIZES[index]
            if (width, height) != (expected, expected):
                problems.append(f"ICO frame {index} is {width}x{height}, expected {expected}x{expected}")
            if bits != 32:
                problems.append(f"ICO frame {expected} directory says {bits} bits")
            if data[:8] == PNG_SIGNATURE:
                depth, color = struct.unpack(">BB", data[24:26])
                if (depth, color) != (8, 6):
                    problems.append(f"ICO frame {expected} PNG is not 8-bit RGBA")
                low, high = alpha_range(rgba_pixels(data), 3)
                frame = "PNG 8-bit RGBA"
            else:
                header = struct.unpack("<IiiHHI", data[:20])
                if (header[0], header[1], header[2], header[4]) != (40, expected, expected * 2, 32):
                    problems.append(f"ICO frame {expected} DIB header is not 32-bit {expected}x{expected}")
                pixels = data[40:40 + expected * expected * 4]
                low, high = min(pixels[3::4]), max(pixels[3::4])
                frame = "DIB 32-bit BGRA"
            if low != 0 or high != 255:
                problems.append(f"ICO frame {expected} alpha runs {low}..{high}: expected transparent corners and opaque pixels")
            print(f"  ICO  {expected:>3}x{expected:<3} {frame}, alpha {low}..{high}")

    # 2. Desktop / Linux / Steam Deck PNGs
    for size in PNG_SIZES:
        err = check_png(ICONS / f"app-icon-{size}.png", size)
        if err:
            problems.append(err)
    print(f"  PNG  {len(PNG_SIZES)} desktop sizes checked")

    # 3. macOS ICNS
    icns_path = ICONS / "app-icon.icns"
    if not icns_path.is_file():
        problems.append("missing packaging/icons/app-icon.icns")
    else:
        icns = icns_path.read_bytes()
        magic, total_len = struct.unpack(">4sI", icns[:8])
        if magic != b"icns" or total_len != len(icns):
            problems.append("app-icon.icns has invalid header or length")
        pos, found = 8, {}
        while pos + 8 <= len(icns):
            ostype, length = struct.unpack(">4sI", icns[pos:pos + 8])
            if length < 8 or pos + length > len(icns):
                problems.append(f"app-icon.icns has truncated chunk {ostype!r}")
                break
            found[ostype] = icns[pos + 8:pos + length]
            pos += length
        for ostype, size in ICNS_ENTRIES:
            payload = found.get(ostype)
            if not payload or payload[:8] != PNG_SIGNATURE:
                problems.append(f"app-icon.icns missing PNG chunk {ostype.decode()}")
                continue
            w, h, depth, color = struct.unpack(">IIBB", payload[16:26])
            if (w, h, depth, color) != (size, size, 8, 6):
                problems.append(f"app-icon.icns {ostype.decode()} is {w}x{h} (expected {size}x{size} RGBA)")
        print(f"  ICNS {len(ICNS_ENTRIES)} chunks checked")

    # 4. Android adaptive & legacy mipmaps
    for xml in (
        ANDROID_RES / "mipmap-anydpi-v26" / "ic_launcher.xml",
        ANDROID_RES / "mipmap-anydpi-v26" / "ic_launcher_round.xml",
        ANDROID_RES / "drawable" / "ic_launcher_background.xml",
        ANDROID_RES / "drawable" / "ic_launcher_monochrome.xml",
    ):
        if not xml.is_file():
            problems.append(f"missing {xml.relative_to(ROOT)}")
    for _, legacy_px, fg_px in ANDROID_DENSITIES:
        for name, px in (
            (f"app-icon-android-{legacy_px}.png", legacy_px),
            (f"app-icon-android-round-{legacy_px}.png", legacy_px),
            (f"app-icon-android-fg-{fg_px}.png", fg_px),
        ):
            err = check_png(ICONS / name, px)
            if err:
                problems.append(err)
    print(f"  APK  {len(ANDROID_DENSITIES) * 3} Android mipmap PNGs + 4 XML drawables checked")
    return problems


def _lerp_rgb(c0, c1, t):
    t = max(0.0, min(1.0, t))
    return (
        int(round(c0[0] + (c1[0] - c0[0]) * t)),
        int(round(c0[1] + (c1[1] - c0[1]) * t)),
        int(round(c0[2] + (c1[2] - c0[2]) * t)),
    )


def _gold_at(ny):
    """Vertical antique-gold sheen centered on #E0BB32."""
    if ny < 0.5:
        return _lerp_rgb(ACCENT_TOP, ACCENT_MID, ny * 2.0)
    return _lerp_rgb(ACCENT_MID, ACCENT_BOT, (ny - 0.5) * 2.0)


def _crop_center(img, span, dy=0):
    w, h = img.size
    half = span / 2.0
    cx, cy = w / 2.0, h / 2.0 + dy
    box = (int(round(cx - half)), int(round(cy - half)), int(round(cx + half)), int(round(cy + half)))
    return img.crop(box)


def _build_framed_badge(master, size, shape="squircle", margin_frac=0.025, rim_frac=0.032, crop_span=680):
    """Renders a crisp desktop/legacy icon with sculpted antique-gold rim and transparent corners."""
    from PIL import Image, ImageFilter

    # Supersample at >= 1024 for silky anti-aliased rims and squircle edges.
    work = max(1024, size * 2)
    cropped = _crop_center(master, crop_span).resize((work, work), Image.Resampling.LANCZOS)
    src = cropped.load()

    out = Image.new("RGBA", (work, work), (0, 0, 0, 0))
    dst = out.load()

    half = (work - 1) / 2.0
    radius = 1.0 - margin_frac * 2.0  # outer edge in normalized [-1, 1] coords
    # Rim layers (from outside in): dark hairline bevel -> gold band -> thin dark inner seam
    outer_dark = radius - rim_frac * 0.30
    inner_gold = radius - rim_frac * 1.15
    inner_seam = radius - rim_frac * 1.45
    aa = 2.0 / work  # ~1px anti-aliasing band in normalized coords
    power = 5.0 if shape == "squircle" else 2.0

    def smoothstep(edge0, edge1, x):
        if x <= edge0:
            return 0.0
        if x >= edge1:
            return 1.0
        t = (x - edge0) / (edge1 - edge0)
        return t * t * (3.0 - 2.0 * t)

    for y in range(work):
        ny = (y - half) / half
        gold = _gold_at((y / (work - 1)))
        ay = abs(ny) ** power
        for x in range(work):
            nx = (x - half) / half
            d = (abs(nx) ** power + ay) ** (1.0 / power)
            if d > radius + aa:
                continue
            alpha = 1.0 - smoothstep(radius - aa, radius + aa, d)
            sr, sg, sb, _ = src[x, y]
            if d <= inner_seam - aa:
                r, g, b = sr, sg, sb
            elif d <= inner_gold:
                # Subtle dark inner bevel separating artwork from the gold rim.
                t = smoothstep(inner_seam - aa, inner_gold, d)
                r = int(round(sr * (1.0 - 0.55 * t) + RIM_DARK[0] * (0.55 * t)))
                g = int(round(sg * (1.0 - 0.55 * t) + RIM_DARK[1] * (0.55 * t)))
                b = int(round(sb * (1.0 - 0.55 * t) + RIM_DARK[2] * (0.55 * t)))
            elif d <= outer_dark:
                # Metallic antique-gold bezel with a soft specular highlight on the upper half.
                t_in = smoothstep(inner_gold, inner_gold + aa * 2.0, d)
                r = int(round(RIM_DARK[0] * (1.0 - t_in) + gold[0] * t_in))
                g = int(round(RIM_DARK[1] * (1.0 - t_in) + gold[1] * t_in))
                b = int(round(RIM_DARK[2] * (1.0 - t_in) + gold[2] * t_in))
            else:
                t_out = smoothstep(outer_dark, outer_dark + aa * 2.0, d)
                r = int(round(gold[0] * (1.0 - t_out) + RIM_DARK[0] * t_out))
                g = int(round(gold[1] * (1.0 - t_out) + RIM_DARK[1] * t_out))
                b = int(round(gold[2] * (1.0 - t_out) + RIM_DARK[2] * t_out))
            dst[x, y] = (r, g, b, int(round(alpha * 255.0)))

    if size != work:
        out = out.resize((size, size), Image.Resampling.LANCZOS)
        if size <= 48:
            # Mild sharpening keeps the coiled blade and eclipse ring crisp at 16/24/32/48 px.
            rgb = out.convert("RGB").filter(ImageFilter.UnsharpMask(radius=0.8, percent=95, threshold=2))
            out = Image.merge("RGBA", (*rgb.split(), out.getchannel("A")))
    return out


def _build_macos_icon(master, size):
    """macOS Big Sur+ icon: 82.4% squircle centered in transparent canvas with subtle drop shadow."""
    from PIL import Image, ImageFilter

    work = 1024
    inner_px = int(round(work * 0.824))
    badge = _build_framed_badge(master, inner_px, shape="squircle", margin_frac=0.0, rim_frac=0.032, crop_span=680)
    offset = (work - inner_px) // 2

    canvas = Image.new("RGBA", (work, work), (0, 0, 0, 0))
    # Subtle soft drop shadow matching macOS dock icon lighting.
    shadow_alpha = badge.getchannel("A").point(lambda a: int(a * 0.38))
    shadow = Image.new("RGBA", (work, work), (0, 0, 0, 0))
    shadow.paste(Image.merge("RGBA", (
        Image.new("L", (inner_px, inner_px), 0),
        Image.new("L", (inner_px, inner_px), 0),
        Image.new("L", (inner_px, inner_px), 0),
        shadow_alpha,
    )), (offset, offset + 14))
    shadow = shadow.filter(ImageFilter.GaussianBlur(radius=18))
    canvas.alpha_composite(shadow)
    canvas.alpha_composite(badge, (offset, offset))
    if size != work:
        canvas = canvas.resize((size, size), Image.Resampling.LANCZOS)
    return canvas


def _build_android_foreground(master, size):
    """108dp Android adaptive foreground: emblem centered in the 66dp safe zone, soft alpha feather to edges."""
    from PIL import Image

    work = max(432, size * 2)
    # 960px crop shifted slightly down keeps both pommel and wide coal base centered inside Android's 66dp safe circle.
    cropped = _crop_center(master, 960, dy=10).resize((work, work), Image.Resampling.LANCZOS)
    px = cropped.load()
    half = (work - 1) / 2.0
    r_inner = 0.68  # 100% opaque across emblem & ember glow
    r_outer = 0.94  # fades cleanly to transparent before edges so adaptive background blends seamlessly

    for y in range(work):
        ny = (y - half) / half
        for x in range(work):
            nx = (x - half) / half
            dist = math.hypot(nx, ny)
            if dist <= r_inner:
                continue
            r, g, b, _ = px[x, y]
            if dist >= r_outer:
                px[x, y] = (r, g, b, 0)
            else:
                t = (dist - r_inner) / (r_outer - r_inner)
                fade = 1.0 - (t * t * (3.0 - 2.0 * t))
                px[x, y] = (r, g, b, int(round(fade * 255.0)))

    if size != work:
        cropped = cropped.resize((size, size), Image.Resampling.LANCZOS)
    return cropped


def _to_png_bytes(img):
    buf = io.BytesIO()
    img.save(buf, format="PNG", optimize=True)
    return buf.getvalue()


def generate(preview_path=None):
    try:
        from PIL import Image
    except ImportError:
        sys.exit("Pillow is required to regenerate icons: pip install pillow")
    if not MASTER.is_file():
        sys.exit(f"Master icon not found: {MASTER}")

    master = Image.open(MASTER).convert("RGBA")

    # 1. Desktop / Linux / Steam Deck PNGs + Windows ICO
    desktop_hi = _build_framed_badge(master, 1024, shape="squircle", margin_frac=0.025, rim_frac=0.032, crop_span=680)
    png_bytes = {}
    for size in PNG_SIZES:
        if size <= 48:
            img = _build_framed_badge(master, size, shape="squircle", margin_frac=0.025, rim_frac=0.042, crop_span=660)
        else:
            img = desktop_hi.resize((size, size), Image.Resampling.LANCZOS)
        data = _to_png_bytes(img)
        png_bytes[size] = data
        (ICONS / f"app-icon-{size}.png").write_bytes(data)

    (ICONS / "app-icon.ico").write_bytes(build_ico(png_bytes))

    # 2. macOS ICNS
    macos_hi = _build_macos_icon(master, 1024)
    icns_pngs = {}
    for _, size in ICNS_ENTRIES:
        if size not in icns_pngs:
            img = macos_hi if size == 1024 else macos_hi.resize((size, size), Image.Resampling.LANCZOS)
            icns_pngs[size] = _to_png_bytes(img)
    (ICONS / "app-icon.icns").write_bytes(build_icns(icns_pngs))

    # 3. Android mipmaps (stored in packaging/icons/ and staged into res/mipmap-* at APK build time)
    round_hi = _build_framed_badge(master, 512, shape="circle", margin_frac=0.025, rim_frac=0.034, crop_span=680)
    fg_hi = _build_android_foreground(master, 432)
    for _, legacy_px, fg_px in ANDROID_DENSITIES:
        sq = desktop_hi.resize((legacy_px, legacy_px), Image.Resampling.LANCZOS)
        rd = round_hi.resize((legacy_px, legacy_px), Image.Resampling.LANCZOS)
        fg = fg_hi if fg_px == 432 else fg_hi.resize((fg_px, fg_px), Image.Resampling.LANCZOS)
        (ICONS / f"app-icon-android-{legacy_px}.png").write_bytes(_to_png_bytes(sq))
        (ICONS / f"app-icon-android-round-{legacy_px}.png").write_bytes(_to_png_bytes(rd))
        (ICONS / f"app-icon-android-fg-{fg_px}.png").write_bytes(_to_png_bytes(fg))

    if preview_path:
        _write_preview(pathlib.Path(preview_path), desktop_hi, macos_hi, round_hi, fg_hi)

    print(
        f"Wrote {len(PNG_SIZES)} desktop PNGs, app-icon.ico, app-icon.icns, "
        f"and {len(ANDROID_DENSITIES) * 3} Android mipmap PNGs."
    )


def _write_preview(path, desktop_hi, macos_hi, round_hi, fg_hi):
    """Writes a contact sheet on dark & light strips to visually inspect all platform masks and sizes."""
    from PIL import Image, ImageDraw

    w, h = 1120, 620
    sheet = Image.new("RGBA", (w, h), (26, 26, 30, 255))
    draw = ImageDraw.Draw(sheet)
    # Light strip on bottom half to verify edge contrast on light wallpapers/taskbars.
    draw.rectangle([0, 310, w, h], fill=(238, 240, 244, 255))

    def paste(im, xy):
        sheet.alpha_composite(im, xy)

    # Top row (dark bg): Desktop 256, Android adaptive circle/squircle, macOS 192, small sizes 64/48/32/24/16
    paste(desktop_hi.resize((220, 220), Image.Resampling.LANCZOS), (30, 45))
    paste(round_hi.resize((190, 190), Image.Resampling.LANCZOS), (285, 60))
    paste(macos_hi.resize((220, 220), Image.Resampling.LANCZOS), (510, 45))

    # Simulated Android adaptive icon (72/108 visible circle crop over #14100D background)
    bg = Image.new("RGBA", (432, 432), (20, 16, 13, 255))
    bg.alpha_composite(fg_hi)
    # Crop central 72/108 (288x288) and mask to circle
    c0, c1 = 72, 360
    ad_vis = bg.crop((c0, c0, c1, c1)).resize((190, 190), Image.Resampling.LANCZOS)
    cmask = Image.new("L", (190, 190), 0)
    ImageDraw.Draw(cmask).ellipse([0, 0, 189, 189], fill=255)
    ad_vis.putalpha(cmask)
    paste(ad_vis, (760, 60))

    # Small desktop sizes on dark
    x = 985
    for idx, sz in enumerate((64, 48, 32, 24, 16)):
        im = Image.open(ICONS / f"app-icon-{sz}.png").convert("RGBA")
        paste(im, (x, 45 + idx * 50))

    # Bottom row (light bg): same icons to verify contrast on light surfaces
    paste(desktop_hi.resize((220, 220), Image.Resampling.LANCZOS), (30, 355))
    paste(round_hi.resize((190, 190), Image.Resampling.LANCZOS), (285, 370))
    paste(macos_hi.resize((220, 220), Image.Resampling.LANCZOS), (510, 355))
    paste(ad_vis, (760, 370))
    for idx, sz in enumerate((64, 48, 32, 24, 16)):
        im = Image.open(ICONS / f"app-icon-{sz}.png").convert("RGBA")
        paste(im, (x, 355 + idx * 50))

    path.parent.mkdir(parents=True, exist_ok=True)
    sheet.save(path, "PNG")


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--check", action="store_true", help="only verify committed icons (stdlib only)")
    parser.add_argument("--preview", help="optional path to write a dark/light contact-sheet PNG")
    args = parser.parse_args()
    if not args.check:
        generate(preview_path=args.preview)
    problems = verify()
    if problems:
        sys.exit("\n".join(problems))


if __name__ == "__main__":
    main()
