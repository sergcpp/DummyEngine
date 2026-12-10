"""pu-clamp scan for dataset dumps: per-scene worst-frame fraction of target pixels the net's
target clamp (radiance > 1.003, see plan: target = min(1, PU(v))) would flatten.

Scans every fNNNN_ref.hdr.exr of each scene dir (never frame 0 only - camera paths brighten
mid-route), RGB channels ONLY (the A channel of 4-ch dumps carries depth, values >> 1.003 are
normal there). Rule from unet_training_plan.md: EV must keep the WORST frame under ~3% clamped.

Usage: clamp_scan.py <dataset-root> [more roots...]   (exit 1 if any scene's worst frame >= 3%)
"""

import array
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from exr_check import read_header  # noqa: E402

CLAMP = 1.003
LIMIT = 0.03


def scan(path):
    with open(path, 'rb') as f:
        b = f.read()
    _, channels, window, compression, p = read_header(b)
    if compression != 0:
        raise ValueError(f'{path}: compression {compression}, expected uncompressed dumps')
    w = window[2] - window[0] + 1
    h = window[3] - window[1] + 1
    order = sorted(channels, key=lambda ch: ch[0])
    rgb = [di for di, (cname, t, _, _) in enumerate(order) if cname in ('R', 'G', 'B')]
    if len(rgb) != 3:
        raise ValueError(f'{path}: RGB channels not found: {[c[0] for c in order]}')
    chans = [array.array('f') for _ in range(3)]
    off = p + 8 * h  # skip chunk offset table (one line per block, uncompressed)
    for _ in range(h):
        y, size = struct.unpack_from('<2i', b, off)
        data = off + 8
        for k, di in enumerate(rgb):
            chans[k].frombytes(b[data + di * w * 4: data + di * w * 4 + w * 4])
        off = data + size
    over = bytearray(len(chans[0]))
    cmax = 0.0
    for ch in chans:
        cmax = max(cmax, max(ch))
        for i, v in enumerate(ch):
            if v > CLAMP:
                over[i] = 1
    return cmax, sum(over) / len(over)


def main():
    bad = 0
    for root in sys.argv[1:]:
        # accept either a dataset root (one dir per scene) or a single scene dir
        if any(f.endswith('_ref.hdr.exr') for f in os.listdir(root)):
            scene_dirs = [(root, os.path.basename(root.rstrip('/\\')))]
        else:
            scene_dirs = [(os.path.join(root, s), s) for s in sorted(os.listdir(root))
                          if os.path.isdir(os.path.join(root, s))]
        for sdir, tag in scene_dirs:
            scene = tag or os.path.basename(sdir)
            files = sorted(f for f in os.listdir(sdir) if f.endswith('_ref.hdr.exr'))
            if not files:
                continue
            worst_frac, worst_name, worst_max = 0.0, '', 0.0
            for i, fname in enumerate(files):
                cmax, frac = scan(os.path.join(sdir, fname))
                if frac > worst_frac or cmax > worst_max:
                    worst_frac, worst_name, worst_max = frac, fname, cmax
                print(f'\r  {scene:14} {i + 1}/{len(files)} scanned, worst so far '
                      f'{worst_frac * 100:.2f}% ({worst_name})', end='', flush=True)
            ok = worst_frac < LIMIT
            bad += 0 if ok else 1
            print(f'\r  {scene:14} {len(files)} frames  worst clamped {worst_frac * 100:.2f}%  '
                  f'chmax {worst_max:.3f}  in {worst_name}  [{"OK" if ok else ">=3% - EV too high"}]')
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
