"""Converts renderer frame captures (build/userdata/capture/*.raw, written on F12) to PNG.

Each .raw file has a 16-byte header (width, height, DXGI format, row pitch) followed by rows.
Float formats are shown as-is clamped to [0, 1]; single-channel formats as grey.
Usage: python tools/capture.py [capture dir] [output dir]
"""
import glob, os, struct, sys
import numpy as np
from PIL import Image

src = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), '..', 'build', 'userdata', 'capture')
out = sys.argv[2] if len(sys.argv) > 2 else src

def decode(fmt, rows, w):
    if fmt in (28, 29):    # R8G8B8A8_UNORM
        return rows[:, :w * 4].reshape(-1, w, 4) / 255.0
    if fmt == 24:          # R10G10B10A2_UNORM
        v = rows[:, :w * 4].copy().view(np.uint32).reshape(-1, w)
        return np.stack([(v & 1023) / 1023.0, ((v >> 10) & 1023) / 1023.0, ((v >> 20) & 1023) / 1023.0,
                         (v >> 30) / 3.0], -1)
    if fmt == 10:          # R16G16B16A16_FLOAT
        return rows[:, :w * 8].copy().view(np.float16).reshape(-1, w, 4).astype(np.float32)
    if fmt == 34:          # R16G16_FLOAT
        v = rows[:, :w * 4].copy().view(np.float16).reshape(-1, w, 2).astype(np.float32)
        return np.concatenate([v, np.zeros_like(v[..., :1]), np.ones_like(v[..., :1])], -1)
    if fmt == 41:          # R32_FLOAT
        v = rows[:, :w * 4].copy().view(np.float32).reshape(-1, w)
        return np.stack([v, v, v, np.ones_like(v)], -1)
    if fmt == 37:          # R16G16_SNORM
        v = rows[:, :w * 4].copy().view(np.int16).reshape(-1, w, 2) / 32767.0 * 0.5 + 0.5
        return np.concatenate([v, np.zeros_like(v[..., :1]), np.ones_like(v[..., :1])], -1)
    return None

for f in sorted(glob.glob(os.path.join(src, '*.raw'))):
    data = open(f, 'rb').read()
    w, h, fmt, pitch = struct.unpack('<4I', data[:16])
    rows = np.frombuffer(data[16:16 + pitch * h], np.uint8).reshape(h, pitch)
    img = decode(fmt, rows, w)
    name = os.path.basename(f)
    if img is None:
        print('%s: format %u not handled' % (name, fmt))
        continue
    rgb = img[..., :3]
    print('%s: min %.3f max %.3f mean %.3f' % (name, float(np.nanmin(rgb)), float(np.nanmax(rgb)), float(np.nanmean(rgb))))
    rgb = np.nan_to_num(np.clip(rgb, 0, 1))
    Image.fromarray((rgb * 255 + 0.5).astype(np.uint8)).save(os.path.join(out, name[:-4] + '.png'))
