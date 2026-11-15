#!/usr/bin/env python3
"""gdump.py LOG OUTDIR: IW_GRID_DUMP's pictures (plat_vita.c, 195f) as PNGs: OUTDIR/gdump-<picture>-<0 before|1 it>.png,
each the screen's bottom 112 rows, columns 0-719, every other pixel (360 x 56), shown at twice that size; and
OUTDIR/gdump-<picture>-diff.png, the two side by side over their difference (x4)."""
import os
import re
import sys
from PIL import Image

W, H = 360, 56


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 1
    parts = {}
    for line in open(sys.argv[1], errors='replace'):
        m = re.search(r'gdump (\d+) (\d) (\d+) ([0-9a-f]+)', line)
        if m:
            parts.setdefault((int(m.group(1)), int(m.group(2))), {})[int(m.group(3))] = m.group(4)
    os.makedirs(sys.argv[2], exist_ok=True)
    imgs = {}
    for key, ls in sorted(parts.items()):
        data = bytes.fromhex(''.join(ls[k] for k in sorted(ls)))
        if len(data) < W * H * 3:
            print('picture %d/%d: %d of %d bytes' % (key[0], key[1], len(data), W * H * 3))
            continue
        im = Image.frombytes('RGB', (W, H), data[:W * H * 3]).resize((W * 2, H * 2), Image.NEAREST)
        imgs[key] = im
        im.save(os.path.join(sys.argv[2], 'gdump-%d-%d.png' % key))
    for (pic, which), im in imgs.items():
        if which != 1:
            continue
        before = [v for (p, w), v in imgs.items() if w == 0 and p < pic]
        if not before:
            continue
        b = before[-1]
        from PIL import ImageChops
        d = ImageChops.difference(b, im).point(lambda v: min(255, v * 4))
        out = Image.new('RGB', (W * 2, H * 6))
        out.paste(b, (0, 0)); out.paste(im, (0, H * 2)); out.paste(d, (0, H * 4))
        out.save(os.path.join(sys.argv[2], 'gdump-%d-diff.png' % pic))
        print('picture %d: before / it / difference: gdump-%d-diff.png' % (pic, pic))
    return 0


if __name__ == '__main__':
    sys.exit(main())
