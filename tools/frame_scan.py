"""Scans a frame dump (DCP_FRAME_DUMP: f0000.ppm ..., frames.txt) for frames that blink.

A frame whose region differs from both neighbours while the neighbours agree with each other is something that
appeared or vanished for one frame. Three checks:

  ui      per grid cell (24 x 16): score = min(|f[i]-f[i-1]|, |f[i]-f[i+1]|) - |f[i-1]-f[i+1]| (mean absolute
          grey difference); an event is a frame with a cell above the threshold (default 6). Sensitive: the
          game's own animations (characters, the video preview, the prompt blinking on a press) count too;
          '--min-cells 3' leaves most of them out.
  strict  as ui, but an event also needs >= 4 cells, a score >= 15 and a stable draw count (the frame and both
          neighbours drew the same number of draws, from frames.txt): loading hitches and screen changes are
          left out. It also misses flicker whose flips came at uneven draw counts (the UI flicker did).
  flash   whole-screen (96 x 54 greyscale): the stale-buffer flash (the previous screen for a frame).

The window can change size during a run (the first frames, a display change): triples across a size change are
skipped. Usage:
  python -I tools/frame_scan.py ui <dump folder> [--threshold 6] [--min-cells 1] [--save <folder>]
  python -I tools/frame_scan.py strict <dump folder> [--save <folder>]
  python -I tools/frame_scan.py flash <dump folder>
--save copies each event's three frames as PNG. The first output line ends with ': <n> events'.
"""
import argparse
from pathlib import Path

import numpy as np
from PIL import Image

GX, GY = 24, 16


def load(path, size=None):
    image = Image.open(path).convert('L')
    if size:
        image = image.resize(size)
    return np.asarray(image, dtype=np.int16)


def cells(diff):
    h, w = diff.shape
    return diff[:h - h % GY, :w - w % GX].reshape(GY, h // GY, GX, w // GX).mean(axis=(1, 3))


def draws_per_frame(folder):
    """Draws processed per presented frame (frames.txt column 5 is a running total); None where unknown."""
    result, previous = {}, None
    index = folder / 'frames.txt'
    if not index.exists():
        return result
    for line in index.read_text().splitlines():
        parts = line.split()
        if len(parts) >= 5:
            total = int(parts[4])
            result[int(parts[0])] = None if previous is None else total - previous
            previous = total
    return result


def triples(files, size=None):
    """(index, previous, current, next) of consecutive frames of one size."""
    if len(files) < 3:
        return
    prev, cur = load(files[0], size), load(files[1], size)
    for i in range(1, len(files) - 1):
        nxt = load(files[i + 1], size)
        if prev.shape == cur.shape == nxt.shape:
            yield i, prev, cur, nxt
        prev, cur = cur, nxt


def save_event(files, i, out):
    out.mkdir(parents=True, exist_ok=True)
    for j in (i - 1, i, i + 1):
        Image.open(files[j]).save(out / ('f%04d.png' % j))


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('check', choices=('ui', 'strict', 'flash'))
    parser.add_argument('folder', type=Path)
    parser.add_argument('--threshold', type=float, default=6.0)
    parser.add_argument('--min-cells', type=int, default=1)
    parser.add_argument('--save', type=Path)
    args = parser.parse_args()
    files = sorted(args.folder.glob('f*.ppm'))
    events = []
    if args.check == 'flash':
        for i, prev, cur, nxt in triples(files, (96, 54)):
            a, b = np.abs(cur - prev).mean(), np.abs(cur - nxt).mean()
            if min(a, b) - np.abs(prev - nxt).mean() > 8:
                events.append((i, 'brightness %.1f between %.1f and %.1f' % (cur.mean(), prev.mean(), nxt.mean())))
    else:
        draws = draws_per_frame(args.folder) if args.check == 'strict' else {}
        for i, prev, cur, nxt in triples(files):
            score = (np.minimum(cells(np.abs(cur - prev)), cells(np.abs(cur - nxt)))
                     - cells(np.abs(prev - nxt)))
            hit = int((score > args.threshold).sum())
            peak = float(score.max())
            if args.check == 'strict':
                d = (draws.get(i - 1), draws.get(i), draws.get(i + 1))
                if hit < 4 or peak < 15 or None in d or max(d) - min(d) > 2:
                    continue
            elif hit < max(1, args.min_cells):
                continue
            events.append((i, '%d cells, max %.1f' % (hit, peak)))
    for i, _ in events:
        if args.save:
            save_event(files, i, args.save)
    print('%s: %d frames, %s check: %d events' % (args.folder.name, len(files), args.check, len(events)))
    for i, what in events[:40]:
        print('  frame %d: %s' % (i, what))


if __name__ == '__main__':
    main()
