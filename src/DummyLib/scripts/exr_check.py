"""Strict single-part scanline EXR validator for the dataset dumps (`--dump-dataset`).

Deliberately independent of the vendored tinyexr that writes the files: it is written from
OpenEXR's own `website/OpenEXRFileLayout.rst`, so it catches container mistakes that a writer and
its own reader agree on (which is exactly how the hand-written writer of Dec 2026 went unnoticed
until an external viewer rejected the files). It must also accept files authored by the official
OpenEXR library - check it against one before trusting a run.

Layout (version 0x2, no flags): magic, version, then the header as *attributes* only, terminated by
a 0 byte (channels, compression, dataWindow, displayWindow, lineOrder, pixelAspectRatio,
screenWindowCenter, screenWindowWidth - there are no fixed-length header fields); then the chunk
offset table (unsigned long long per block); then the blocks `y(Int32) + dataSize(Int32) + data`.
Within a block scan lines are contiguous and, within a scan line, each channel's pixels are
contiguous **in alphabetical channel order** - which is why the writer emits B,G,R and why a file
whose chlist is not alphabetical is decoded with the channels swapped by a spec-following reader.

Pixel data is decoded only for NO_COMPRESSION (what the dumps use); other compressions are checked
structurally. Prints per-channel means to compare against the "Dataset fNNNN ..." stats line the dump logs.
Averages cannot prove the row layout (a wrong row stride permutes pixels and preserves them), so the
dump also records exact probe pixels in `fNNNN.json` (`"planes": [{"feature": ..., "probes":
[[x, y, r, g, b], ...]}]`, file scanline coordinates); those are compared against the decoded pixels.
The probes only exist for the level dumped last, so they are checked for the `_ref` files.

Usage: exr_check.py <file-or-dir>...   (exit code 1 if any file fails)
"""

import json
import os
import re
import struct
import sys

# compression enum -> scan lines per chunk (only BMP_RLE-typed variants differ from 1)
BLOCK_LINES = {0: 1, 1: 1, 2: 1, 3: 16, 4: 32, 5: 16, 6: 32, 7: 32, 8: 32, 9: 256}
# channel pixel type enum -> byte size (UINT, HALF, FLOAT)
TYPE_SIZE = {0: 4, 1: 2, 2: 4}
REQUIRED_ATTRS = {'channels', 'compression', 'dataWindow', 'displayWindow', 'lineOrder',
                  'pixelAspectRatio', 'screenWindowCenter', 'screenWindowWidth'}


def read_header(b):
    """Header attributes, channel list, dataWindow, compression, and the offset past the terminator."""
    attrs, channels, window, compression, p = [], [], None, None, 8
    while b[p] != 0:
        end = b.index(b'\x00', p)
        name = b[p:end].decode('ascii')
        p = end + 1
        end = b.index(b'\x00', p)
        typ = b[p:end].decode('ascii')
        p = end + 1
        size = struct.unpack_from('<i', b, p)[0]
        p += 4
        if size < 0 or p + size > len(b):
            raise ValueError(f'attribute {name!r} has bad size {size}')
        attrs.append(name)
        if typ == 'chlist':
            q, attr_end = p, p + size
            while b[q] != 0:
                end = b.index(b'\x00', q)
                cname = b[q:end].decode('ascii')
                ctype = struct.unpack_from('<i', b, end + 1)[0]
                x_sampling, y_sampling = struct.unpack_from('<2i', b, end + 9)
                channels.append((cname, ctype, x_sampling, y_sampling))
                # name, pixel type, pLinear + 3 reserved, xSampling, ySampling
                q = end + 1 + 4 + 4 + 4 + 4
            if q + 1 != attr_end:  # the chlist ends with an empty channel name
                raise ValueError(f'chlist consumed {q - p} of {size} bytes')
        elif typ == 'compression':
            compression = b[p]
        elif name == 'dataWindow':
            window = struct.unpack_from('<4i', b, p)
        p += size
    return attrs, channels, window, compression, p + 1


def probe_errors(path, rows, window, w, data_order):
    """Probe pixels recorded in the frame's JSON vs the same coordinates in the decoded file."""
    base = os.path.basename(path)
    if '_ref.' not in base:  # the JSON is written once per frame, by the last (target) level
        return None
    match = re.match(r'^(f\d{4})', base)
    meta = os.path.join(os.path.dirname(path), (match.group(1) if match else '') + '.json')
    if not match or not os.path.exists(meta) or not rows:
        return None
    with open(meta, 'r', encoding='utf-8') as f:
        planes = json.load(f).get('planes', [])
    entry = next((pl for pl in planes if pl.get('feature') == base.split('.')[-2]), None)
    if entry is None:
        return None

    x0, y0 = window[0], window[1]
    want = {'R': 2, 'G': 3, 'B': 4, 'A': 5}  # probe layout: [x, y, r, g, b, a]
    errors, checked = [], 0
    for probe in entry.get('probes', []):
        x, y = probe[0] - x0, probe[1] - y0
        row = rows.get(y0 + y)
        if row is None:
            errors.append(f'probe ({probe[0]},{probe[1]}) outside the decoded rows')
            continue
        for di, (cname, _, _, _) in enumerate(data_order):
            if want[cname] >= len(probe):
                errors.append(f'({probe[0]},{probe[1]}) {cname} channel has no probe value')
                continue
            got, exp = row[di * w + x], probe[want[cname]]
            checked += 1
            if abs(got - exp) > 1e-6 * max(1.0, abs(exp)):
                errors.append(f'({probe[0]},{probe[1]}) {cname}={got!r}, metadata says {exp!r}')
    return errors, checked


def check(path):
    with open(path, 'rb') as f:
        b = f.read()

    if b[:4] != b'\x76\x2f\x31\x01':
        raise ValueError('bad magic')
    version = struct.unpack_from('<I', b, 4)[0]
    if (version & 0xFF) != 2:
        raise ValueError(f'bad version {version:#x}')
    if version >> 8:
        raise ValueError(f'unsupported flags {version >> 8:#x} (tiled/deep/multipart/longname)')

    attrs, channels, window, compression, p = read_header(b)
    missing = REQUIRED_ATTRS - set(attrs)
    if missing:
        raise ValueError(f'missing attributes {sorted(missing)}')
    if compression not in BLOCK_LINES:
        raise ValueError(f'unknown compression {compression}')
    if not channels or any(xs != 1 or ys != 1 for _, _, xs, ys in channels):
        raise ValueError('bad or sub-sampled channel list')

    names = [c for c, _, _, _ in channels]
    if names != sorted(names):
        raise ValueError(f'chlist not alphabetical: {names}; the scan line data *is* alphabetical, so a '
                         'spec-following reader assigns the planes to the wrong channels')
    # pixel order is alphabetical by name, not chlist order (they coincide for OpenEXR-written files)
    data_order = sorted(channels, key=lambda ch: ch[0])

    x0, y0, x1, y1 = window
    w, h = x1 - x0 + 1, y1 - y0 + 1
    per_block = BLOCK_LINES[compression]
    num_blocks = (h + per_block - 1) // per_block

    table = [struct.unpack_from('<Q', b, p + 8 * i)[0] for i in range(num_blocks)]
    table_end = p + 8 * num_blocks
    if table != sorted(table) or table[0] != table_end:
        raise ValueError(f'chunk offset table: first={table[0]}, expected {table_end}')

    line_stride = sum(w * TYPE_SIZE[t] for _, t, _, _ in channels)
    rows = {}
    for i, off in enumerate(table):
        y, data_size = struct.unpack_from('<2i', b, off)
        lines = min(per_block, h - i * per_block)
        if y != y0 + i * per_block:
            raise ValueError(f'block {i} starts at y={y}, expected {y0 + i * per_block}')
        if compression == 0 and data_size != lines * line_stride:
            raise ValueError(f'block {i} holds {data_size} bytes, expected {lines * line_stride}')
        if off + 8 + data_size > len(b):
            raise ValueError(f'block {i} data runs past EOF')
        if compression != 0:
            continue
        pos = off + 8
        for line in range(lines):
            vals, q = [], pos
            for _, ctype, _, _ in data_order:
                fmt = {0: '<I', 1: '<e', 2: '<f'}[ctype]
                vals += [struct.unpack_from(fmt, b, q + x * TYPE_SIZE[ctype])[0] for x in range(w)]
                q += w * TYPE_SIZE[ctype]
            rows[y + line] = vals
            pos += line_stride

    last_y, last_size = struct.unpack_from('<2i', b, table[-1])
    trailing = len(b) - (table[-1] + 8 + last_size)
    # rows[y] holds that scan line's channel planes concatenated: channel di spans [di*w, (di+1)*w)
    means = []
    for di, (cname, _, _, _) in enumerate(data_order):
        got = [v for r in rows.values() for v in r[di * w:(di + 1) * w]]
        if got:
            means.append(f'{cname}={sum(got) / len(got):.4f}')
    probes = probe_errors(path, rows, window, w, data_order)
    probe_note = ''
    if probes is not None:
        errors, checked = probes
        if errors:
            raise ValueError('; '.join(errors[:3]) + (f' (+{len(errors) - 3} more)' if len(errors) > 3 else ''))
        probe_note = f' probes={checked}'

    print(f'  {os.path.basename(path):28} {w:5}x{h:<5} comp={compression} ch={names} '
          f'blocks={num_blocks} rows={len(rows)} {" ".join(means)}{probe_note} trailing={trailing}')
    return {'w': w, 'h': h, 'window': window, 'rows': rows, 'channels': data_order}


if __name__ == '__main__':
    files = []
    for arg in sys.argv[1:]:
        if os.path.isdir(arg):
            for root, _, entries in os.walk(arg):  # datasets keep one sub-directory per scene tag
                files += [os.path.join(root, f) for f in sorted(entries) if f.endswith('.exr')]
        else:
            files.append(arg)

    bad = 0
    for path in files:
        try:
            check(path)
        except Exception as e:  # noqa: BLE001
            print(f'  FAIL {path}: {e}')
            bad += 1
    print(f'{len(files) - bad}/{len(files)} OK')
    sys.exit(1 if bad else 0)
