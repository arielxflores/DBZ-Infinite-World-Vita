#!/usr/bin/env python3
"""The Options' help lines that name the PS2's memory card ("Save game on the memory card (PS2) in MEMORY CARD slot
1.", "Load game from the memory card (PS2) ..."): 4-bit pictures of their own (188 x 78, three lines 26 rows apart,
not among messages.py's #AMT messages), made without the "(PS2)" as messages.py does it: the word cut out of its
line with the space before it, the line centred again - the game's own lettering, nothing redrawn. Only what to cut
is kept (runtime/upload_replace_data2.h, by the hash of each upload), so nothing of the game's is in the port.

The word is found by its shape: the opaque columns of "(PS2)" as the first picture has it (the last word of its
second line), compared with every word of every line of each picture given.

    help_ps2.py <4-bit uploads (IW_UPLOAD_DUMP: <hash>_14_<w>x<h>_<dbp>.bin) ...> [--preview dir]"""
import os, re, sys
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gshash import gshash

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
args = sys.argv[1:]
prev = None
if '--preview' in args:
    i = args.index('--preview')
    prev = args[i + 1]
    del args[i:i + 2]

def unpack4(b, w, h):
    a = np.frombuffer(b, dtype=np.uint8)
    px = np.empty(a.size * 2, dtype=np.uint8)
    px[0::2] = a & 15
    px[1::2] = a >> 4
    return px[:w * h].reshape(h, w).copy()

def pack4(px):
    p = px.reshape(-1)
    return ((p[0::2] & 15) | (p[1::2] << 4)).astype(np.uint8).tobytes()

def runs(v, gap=1):
    """runs of True, those less than gap apart joined"""
    out = []
    x = 0
    while x < len(v):
        if v[x]:
            x0 = x
            while x < len(v) and v[x]:
                x += 1
            if out and x0 - out[-1][1] < gap:
                out[-1] = (out[-1][0], x)
            else:
                out.append((x0, x))
        else:
            x += 1
    return out

pics = {}
for p in args:
    m = re.match(r'([0-9a-f]{16})_14_(\d+)x(\d+)_', os.path.basename(p))
    if not m:
        continue
    b = open(p, 'rb').read()
    w, h = int(m.group(2)), int(m.group(3))
    if len(b) != w * h // 2:
        continue
    pics.setdefault(gshash(b), (b, w, h, os.path.basename(p)))

# the template: "(PS2)" in the Save help line (its second line's last word)
tmpl = None
for hh, (b, w, h, name) in pics.items():
    if w == 188 and h == 78:
        px = unpack4(b, w, h)
        op = px != px[0, 0]
        words = runs(op[26:52].any(0), gap=4)
        if len(words) >= 3:
            a, e = words[-1]
            cand = op[26:52, a:e]
            if 30 <= e - a <= 45:
                tmpl = cand
                break
assert tmpl is not None, 'no Save / Load help line among the uploads'

out = []
for hh, (b, w, h, name) in sorted(pics.items(), key=lambda t: t[1][3]):
    px = unpack4(b, w, h)
    bg = int(px[0, 0])
    op = px != bg
    cuts = []
    for y0, y1 in runs(op.any(1), gap=3):
        y0, y1 = max(0, y0 - 2), min(h, y1 + 2)
        if y1 - y0 < tmpl.shape[0] - 6 or y1 - y0 > tmpl.shape[0] + 6:
            continue
        words = runs(op[y0:y1].any(0), gap=4)
        for k in range(len(words) - 1, 0, -1):
            a, e = words[k]
            if e - a != tmpl.shape[1]:
                continue
            seg = op[y0:y1, a:e]
            n = min(seg.shape[0], tmpl.shape[0])
            # (rows aligned on the first with something in them)
            sy = np.nonzero(seg.any(1))[0][0]
            ty = np.nonzero(tmpl.any(1))[0][0]
            s2, t2 = seg[sy:], tmpl[ty:]
            n = min(len(s2), len(t2))
            if (s2[:n] != t2[:n]).mean() > 0.04:
                continue
            x0 = words[k - 1][1]                 # (from the word before's end: the space goes too)
            x1 = e
            # the line centred again: its drawing's middle kept
            line = op[y0:y1].any(0)
            xs = np.nonzero(line)[0]
            mid = (xs[0] + xs[-1] + 1) / 2.0
            keep = np.r_[0:x0, x1:w]
            nl = line[keep]
            nxs = np.nonzero(nl)[0]
            shift = int(round(mid - (nxs[0] + nxs[-1] + 1) / 2.0))
            cuts.append((y0, y1, x0, x1, shift))
            break
    if not cuts:
        continue
    new = px.copy()
    for (y0, y1, x0, x1, shift) in cuts:   # (as upload_replace.c does it)
        for y in range(y0, y1):
            row = list(new[y, :x0]) + list(new[y, x1:])
            row += [bg] * (w - len(row))
            new[y] = [row[x - shift] if 0 <= x - shift < w else bg for x in range(w)]
    nb = pack4(new)
    out.append((hh, len(b), w, h, bg, cuts, gshash(nb), name))
    print('%s: %d cut(s) %s' % (name, len(cuts), cuts))
    if prev:
        from PIL import Image
        os.makedirs(prev, exist_ok=True)
        Image.fromarray(np.concatenate([px, new]) * 17).resize((w * 3, h * 6), Image.NEAREST).save(
            os.path.join(prev, name.replace('.bin', '.png')))

hdr = os.path.join(ROOT, 'runtime', 'upload_replace_data2.h')
with open(hdr, 'w') as f:
    f.write('/* made by tools/replace/help_ps2.py: do not edit. The Options\' help lines naming the PS2\'s memory card, as\n'
            '   upload_replace_data.h\'s: the hash of the game\'s upload, its length, width, height (4-bit), the index left\n'
            '   where columns go, the hash of the result, its cuts (rows y0..y1: columns x0..x1 out, the rows moved right\n'
            '   by shift) */\n')
    for k, (hh, ln, w, h, bg, cuts, nh, name) in enumerate(out):
        f.write('static const RepCut k_cuts2_%d[] = {%s};   /* %s */\n' % (
            k, ', '.join('{%d, %d, %d, %d, %d}' % c for c in cuts), name.split('_')[0]))
    f.write('static const Rep k_rep2[] = {\n')
    for k, (hh, ln, w, h, bg, cuts, nh, name) in enumerate(out):
        f.write('    {0x%016xull, %d, %d, %d, %d, 0x%016xull, %d, k_cuts2_%d},\n' % (hh, ln, w, h, bg, nh, len(cuts), k))
    f.write('    {0, 0, 0, 0, 0, 0, 0, 0}};\n')
print('%d pictures -> %s' % (len(out), hdr))
