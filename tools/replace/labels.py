#!/usr/bin/env python3
"""The Controller options' "Vibration" label as "Square Mash" (the Vita has no vibration; the setting switches the
fights' stick turning prompts to Square mashing, qte.c). The game's label picture (176 x 64, 4-bit: "Config." over
"Vibration", uploaded whole) keeps its own palette: the word's rows are cleared and the new words drawn in them with
the palette's colours as the game's lettering uses them (dark outline 0-2, a fill from 10 at the top to 6 at the
bottom, the soft cream edge 14/15, 13 clear). Our lettering is Poppins Bold (SIL Open Font License), rasterised
here; only the patch is kept (runtime/upload_replace_paint.h: the rows' pixels as palette indices, by the hash of
the game's upload), so nothing of the game's is in the port.

The help line under it, "Set the vibration function." (120 x 52, 4-bit: 0 clear, 2 the ink, 3-15 lighter for the
edges), is written again as "Square instead of / turning the stick." (Liberation Sans Bold, SIL Open Font License,
squeezed across as the game's lettering is).

    labels.py <the label's upload, 176x64 4-bit .bin> <the help line's, 120x52 4-bit .bin> (IW_UPLOAD_DUMP) [preview dir]"""
import os, sys
import numpy as np
from PIL import Image, ImageDraw, ImageFont, ImageFilter
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gshash import gshash

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
FONT = '/usr/share/fonts/truetype/google-fonts/Poppins-Bold.ttf'
W, H = 176, 64
ROWS = (34, 61)          # the word's band ("Vibration": rows 37-57, columns 43-133)
TEXT = 'Square Mash'

src = open(sys.argv[1], 'rb').read()
assert len(src) == W * H // 2, len(src)
a = np.frombuffer(src, dtype=np.uint8)
px = np.empty(a.size * 2, dtype=np.uint8)
px[0::2] = a & 15
px[1::2] = a >> 4
px = px.reshape(H, W).copy()

# the lettering, 8 times over, then down
S = 8
cap = 15.0               # the original's capitals: "V" 17 rows with its outline, ~14 without
font = ImageFont.truetype(FONT, int(cap * S * 1.36))
tw = font.getbbox(TEXT)
big = Image.new('L', (tw[2] - tw[0] + 8 * S, tw[3] - tw[1] + 8 * S), 0)
ImageDraw.Draw(big).text((4 * S - tw[0], 4 * S - tw[1]), TEXT, font=font, fill=255)

def down(im):
    w, h = im.size
    return np.asarray(im.resize((w // S, h // S), Image.BOX), dtype=np.float32) / 255.0

fill = down(big)
outl = down(big.filter(ImageFilter.MaxFilter(2 * int(1.4 * S) + 1)))
halo = down(big.filter(ImageFilter.MaxFilter(2 * int(2.3 * S) + 1)))
gh, gw = fill.shape
if gw > W - 4:
    raise SystemExit('too wide: %d' % gw)
ys, xs = np.nonzero(fill > 0.5)
top, bot = ys.min(), ys.max()

# placed where the word was: centred on its columns, its glyphs' rows on the old ones
cx = (43 + 133) // 2
ox = cx - gw // 2
oy = 37 + 2 - (top - 2)   # (the old word's first outline row 37, its glyphs from ~39)
oy = min(max(oy, ROWS[0]), ROWS[1] - gh)
new = px.copy()
new[ROWS[0]:ROWS[1], :] = 13
for y in range(gh):
    for x in range(gw):
        Y, X = oy + y, ox + x
        if not (ROWS[0] <= Y < ROWS[1] and 0 <= X < W):
            continue
        f, o, h_ = fill[y, x], outl[y, x], halo[y, x]
        if f > 0.5:
            t = (y - top) / max(1, bot - top)              # the fill: light at the top, darker below
            v = int(round(10 - 4 * t))
            if t > 0.92:
                v = 2
            new[Y, X] = v
        elif o > 0.5:
            new[Y, X] = 0 if o > 0.8 else 1
        elif h_ > 0.25:
            new[Y, X] = 15 if h_ > 0.6 else 14
out = np.empty(W * H // 2, dtype=np.uint8)
flat = new.reshape(-1)
out[:] = flat[0::2] | (flat[1::2] << 4)
newb = out.tobytes()
h0, h1 = gshash(src), gshash(newb)

paints = [('the Controller options\' "Vibration": "%s"' % TEXT, h0, len(src), h1, W, ROWS[0], ROWS[1] - ROWS[0],
           newb[ROWS[0] * W // 2: ROWS[1] * W // 2])]
print('upload %016x -> %016x, lettering %dx%d at %d,%d' % (h0, h1, gw, gh, ox, oy))

if len(sys.argv) > 3:   # a preview in the label's own colours (an approximation of its colours)
    lut = np.zeros((16, 4), dtype=np.uint8)
    for k in range(11):   # (an approximation: dark to light green)
        lut[k] = (30 + 15 * k, 35 + 19 * k, 28 + 9 * k, 255)
    lut[11], lut[12], lut[13], lut[14], lut[15] = (220, 220, 200, 255), (250, 250, 230, 255), (40, 40, 40, 255), \
        (110, 110, 100, 255), (170, 170, 150, 255)
    im = np.concatenate([lut[px], lut[new]], axis=0)
    Image.fromarray(im, 'RGBA').resize((W * 4, H * 8), Image.NEAREST).save(os.path.join(sys.argv[3], 'label.png'))

# ---- the help line ----
HW, HH = 120, 52
HELP = ('Square instead of', 'turning the stick.')
hsrc = open(sys.argv[2], 'rb').read()
assert len(hsrc) == HW * HH // 2, len(hsrc)
hfont = ImageFont.truetype('/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf', int(17 * S * 1.4))
hp = np.zeros((HH, HW), dtype=np.uint8)
for li, line in enumerate(HELP):
    bb = hfont.getbbox(line)
    big = Image.new('L', (bb[2] - bb[0] + 2 * S, int(26 * S)), 0)
    capt = hfont.getbbox('S')
    ImageDraw.Draw(big).text((S - bb[0], 4 * S - capt[1]), line, font=hfont, fill=255)   # (capitals' top at row 4)
    sq = min(1.0, (HW - 2) * S / big.width)               # squeezed across to fit, as the game's lines are (~0.55)
    sq = min(sq, 0.58)
    big = big.resize((max(S, int(big.width * sq)) // S * S, big.height), Image.LANCZOS)
    cov = down(big)
    gh_, gw_ = cov.shape
    ox_ = (HW - gw_) // 2
    oy_ = li * 26
    for y in range(gh_):
        for x in range(gw_):
            c = cov[y, x]
            if c < 0.06 or not (0 <= ox_ + x < HW and 0 <= oy_ + y < HH):
                continue
            hp[oy_ + y, ox_ + x] = 2 if c > 0.88 else int(round(3 + (0.88 - c) / 0.82 * 12))
flat = hp.reshape(-1)
hb = (flat[0::2] | (flat[1::2] << 4)).astype(np.uint8).tobytes()
paints.append(('its help line: "%s"' % ' '.join(HELP), gshash(hsrc), len(hsrc), gshash(hb), HW, 0, HH, hb))
print('help %016x -> %016x' % (gshash(hsrc), gshash(hb)))
if len(sys.argv) > 3:
    a = np.frombuffer(hsrc, dtype=np.uint8)
    o = np.empty(a.size * 2, dtype=np.uint8); o[0::2] = a & 15; o[1::2] = a >> 4
    lut = np.array([255] + [0] * 2 + [int(17 * k) for k in range(3, 16)], dtype=np.uint8)
    lut[1] = 40
    Image.fromarray(np.concatenate([lut[o.reshape(HH, HW)], lut[hp]], axis=0)).resize((HW * 4, HH * 8), Image.NEAREST).save(
        os.path.join(sys.argv[3], 'help.png'))

hdr = os.path.join(ROOT, 'runtime', 'upload_replace_paint.h')
with open(hdr, 'w') as f:
    f.write('/* made by tools/replace/labels.py: do not edit. Pictures of the game\'s with rows painted over (our own\n'
            '   lettering in the picture\'s palette indices): the hash of the game\'s upload, its length, the hash of the\n'
            '   result, its width, the first row, the rows, and their bytes (4-bit, two pixels a byte, as uploaded). */\n')
    for k, (what, a0, ln, a1, w, y0, n, b) in enumerate(paints):
        f.write('static const uint8_t k_paint_%d[] = {   /* %s */\n' % (k, what))
        for i in range(0, len(b), 24):
            f.write('    ' + ', '.join('0x%02x' % c for c in b[i:i + 24]) + ',\n')
        f.write('};\n')
    f.write('static const Paint k_paint[] = {\n')
    for k, (what, a0, ln, a1, w, y0, n, b) in enumerate(paints):
        f.write('    {0x%016xull, %d, 0x%016xull, %d, %d, %d, k_paint_%d},\n' % (a0, ln, a1, w, y0, n, k))
    f.write('    {0, 0, 0, 0, 0, 0, 0}};\n')
