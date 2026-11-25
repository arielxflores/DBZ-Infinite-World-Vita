#!/usr/bin/env python3
"""blackshots.py DIR...: Vita3K shots with a large black area beside a lit scene (black shapes over a picture, not a
fade): the fraction of near-black pixels in the game's area and the brightness of the rest."""
import sys, os
from PIL import Image
for d in sys.argv[1:]:
    sh = sorted(f for f in os.listdir(d) if f.endswith('.png') or f.endswith('.ppm'))
    hits = []
    for n in sh:
        im = Image.open(os.path.join(d, n)).convert('L')
        im = (im.crop((160, 206, 1120, 671)) if n.endswith('.png') else im).resize((240, 116))
        px = list(im.get_flattened_data()) if hasattr(im, "get_flattened_data") else list(im.getdata())
        blk = sum(1 for p in px if p < 2) / len(px)
        lit = [p for p in px if p >= 2]
        mean_lit = sum(lit) / len(lit) if lit else 0
        if 0.10 < blk < 0.95 and mean_lit > 25:
            hits.append('%s %.0f%% black, the rest %.0f' % (n, 100 * blk, mean_lit))
    print('%s: %d shots, %d with black shapes' % (d, len(sh), len(hits)))
    for h in hits: print('  ' + h)
