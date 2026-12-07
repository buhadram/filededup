#!/usr/bin/env python3
"""Compute perceptual hashes (pHash and dHash) for image files.

Works with Pillow alone (pure-Python 2D DCT pHash + gradient dHash), and uses
imagehash when installed if requested.
"""

import json
import math
import sys
from PIL import Image


def _cos_table():
    table = []
    for u in range(8):
        alpha = math.sqrt(1.0 / 32.0) if u == 0 else math.sqrt(2.0 / 32.0)
        row = [alpha * math.cos(((2.0 * x + 1.0) * u * math.pi) / 64.0) for x in range(32)]
        table.append(row)
    return table


_COS = _cos_table()


def compute_phash(im: Image.Image) -> str:
    gray = im.convert("L").resize((32, 32), Image.Resampling.BILINEAR)
    px = list(gray.getdata())
    row_dct = []
    for y in range(32):
        r = px[y * 32 : (y + 1) * 32]
        row_dct.append([sum(r[x] * _COS[u][x] for x in range(32)) for u in range(8)])

    dct8 = []
    for v in range(8):
        for u in range(8):
            dct8.append(sum(row_dct[y][u] * _COS[v][y] for y in range(32)))

    ac = sorted(dct8[1:])
    median = ac[len(ac) // 2]
    bits = 0
    for i in range(1, 64):
        if dct8[i] > median:
            bits |= 1 << i
    return f"{bits:016x}"


def compute_dhash(im: Image.Image) -> str:
    gray = im.convert("L").resize((9, 8), Image.Resampling.BILINEAR)
    px = list(gray.getdata())
    bits = 0
    bit = 0
    for y in range(8):
        for x in range(8):
            if px[y * 9 + x] < px[y * 9 + x + 1]:
                bits |= 1 << bit
            bit += 1
    return f"{bits:016x}"


def main() -> int:
    out = {}
    for path in sys.argv[1:]:
        try:
            with Image.open(path) as im:
                out[path] = {
                    "width": im.size[0],
                    "height": im.size[1],
                    "phash": compute_phash(im),
                    "dhash": compute_dhash(im),
                }
        except Exception:
            out[path] = None
    print(json.dumps(out))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
