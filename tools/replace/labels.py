#!/usr/bin/env python3
"""The Controller options' "Vibration" label as "Square Mash" (the Vita has no vibration; the setting switches the
fights' stick turning prompts to Square mashing, qte.c), and its help line.

The label picture (176 x 64, 4-bit: "Config." over "Vibration", uploaded whole) keeps its own palette: dark greens 0-5
(0 the outline), lighter greens 6-10 (the letters' fill, light at the top), creams 11/12 (the edge), 13 clear, cream
at a little and half alpha 15/14 (the soft halo). The new word is drawn the way the game's lettering is made: the
letters (Nunito Black, SIL Open Font License, tools/replace/fonts) filled with the palette's gradient (10 at the cap
line down to 5 at the baseline), an outline of 1.7 pixels in 0, a cream ring and the halo, all eight times over and
taken down as colours (premultiplied), each pixel then the palette entry nearest to it: its edges in the palette's
in-between greens and creams, as the game's "Config." (build 179: thresholded to five entries, it was jagged beside
the game's words). It sits where "Vibration" did (its halo's top at row 37), centred.

The help line under it (120 x 52, 4-bit, "Set the vibration function.") is drawn again as "Square instead / of the
stick." in the game's own help lettering: Liberation Sans Regular (SIL Open Font License) at 24 pixels (cap 17 rows,
x-height 13, as the game's), squeezed across to 0.71 (the game's help lines, "Set the controller / configuration to
Type A.", measured: 0.71 of the font's width), a little heavier (the game's ink, summed over a line, as much), two lines
of 26 rows centred. Each pixel's coverage becomes the palette entry whose alpha is nearest: the help palettes are
black at alphas in no order (index 2 full, 4 at 124 of 128, 1 at 52, 0 clear, ...; build 179 took 3-15 as lighter
and lighter, which they are not: a bold, blotchy line).

Only the patches are kept (runtime/upload_replace_paint.h: the rows' pixels as palette indices, by the hash of the
game's upload), so nothing of the game's is in the port.

    labels.py <label upload, 176x64 4-bit .bin> <its palette .clut> <help upload, 120x52 4-bit .bin> <its palette .clut>
              [preview dir]
(uploads: IW_UPLOAD_DUMP; palettes, 16 RGBA words: IW_TEX_PROBE, the decode of each on the Controller page)"""
import os, sys
import numpy as np
from PIL import Image, ImageDraw, ImageFont, ImageFilter
from scipy import ndimage
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gshash import gshash

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
LABEL_FONT = os.path.join(HERE, 'fonts', 'nunito-latin-900-normal.woff')
HELP_FONT = '/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf'
S = 8   # (drawn this many times over, then taken down)

def unpack4(b, w, h):
    a = np.frombuffer(b, dtype=np.uint8)
    p = np.empty(a.size * 2, dtype=np.uint8)
    p[0::2] = a & 15
    p[1::2] = a >> 4
    return p.reshape(h, w).copy()

def pack4(p):
    f = p.reshape(-1).astype(np.uint8)
    return (f[0::2] | (f[1::2] << 4)).astype(np.uint8).tobytes()

def clut(path):
    return np.frombuffer(open(path, 'rb').read(), dtype=np.uint8).reshape(-1, 4)[:16].astype(np.float64)

# ---- the label ----
W, H = 176, 64
ROWS = (34, 61)          # the word's band ("Vibration": its halo rows 37-57, columns 43-133)
TEXT = 'Square Mash'
CAP, TRACK = 13.0, 0.4   # (the game's "Config.": cap ~13 rows inside its outline; "Config." drawn so: 73 wide, the game's 72)
W_OUT, W_CREAM, W_HALO, W_HALO2 = 1.7, 0.7, 0.7, 0.6

src = open(sys.argv[1], 'rb').read()
assert len(src) == W * H // 2, len(src)
px = unpack4(src, W, H)
pal = clut(sys.argv[2])
pal[:, 3] = np.minimum(pal[:, 3] / 126.0, 1.0)   # (the label's opaque entries: alpha 126 of 128)

f = ImageFont.truetype(LABEL_FONT, 400)
capb = f.getbbox('H')
f = ImageFont.truetype(LABEL_FONT, int(round(400 * CAP * S / (capb[3] - capb[1]))))
capb = f.getbbox('H')
xs_, x = [], 0.0
for ch in TEXT:
    xs_.append(x)
    x += f.getlength(ch) + TRACK * S
M = 12 * S
big = Image.new('L', (int(x) + 2 * M, int(CAP * S * 2) + 2 * M), 0)
dr = ImageDraw.Draw(big)
for ch, cx in zip(TEXT, xs_):
    dr.text((M + cx, M - capb[1]), ch, font=f, fill=255)
glyph = np.asarray(big) > 127
dout = ndimage.distance_transform_edt(~glyph) / S      # (outside the letters, in the picture's pixels)
gh, gw = glyph.shape
yy = np.arange(gh, dtype=np.float64)[:, None] * np.ones((1, gw))
t = np.clip((yy - M) / (CAP * S), 0.0, 1.0)            # (0 at the cap line, 1 at the baseline)
stops = [(0.0, 10), (0.35, 9), (0.6, 8), (0.8, 7), (0.92, 6), (1.0, 5)]
rgba = np.zeros((gh, gw, 4))
for c in range(4):
    rgba[..., c] = np.interp(t, [s[0] for s in stops], [pal[s[1]][c] for s in stops])
rgba[..., 3] = 1.0
rgba[~glyph] = 0.0
ring = lambda a, b: (~glyph) & (dout > a) & (dout <= b)
w1 = W_OUT; w2 = w1 + W_CREAM; w3 = w2 + W_HALO; w4 = w3 + W_HALO2
rgba[ring(-1, w1)] = pal[0]
rgba[ring(w1, w2)] = pal[12]
rgba[ring(w2, w3)] = pal[15]
rgba[ring(w3, w4)] = pal[14]
pm = rgba.copy()
pm[..., :3] *= pm[..., 3:4]
gh2, gw2 = gh // S, gw // S
pm = pm[:gh2 * S, :gw2 * S].reshape(gh2, S, gw2, S, 4).mean((1, 3))
pp = pal.copy()
pp[:, :3] *= pp[:, 3:4]
d = ((pm[:, :, None, :3] - pp[None, None, :, :3]) ** 2).sum(-1) + (255.0 * (pm[:, :, None, 3] - pp[None, None, :, 3])) ** 2
word = d.argmin(-1)
word[pm[..., 3] < 0.02] = 13
ys, xs = np.nonzero(word != 13)
word = word[ys.min():ys.max() + 1, xs.min():xs.max() + 1]
wh, ww = word.shape
oy, ox = 37, (W - ww) // 2           # (its halo's top where "Vibration"'s was)
if ww > W - 2 or oy + wh > ROWS[1]:
    raise SystemExit('the word does not fit: %d x %d' % (ww, wh))
new = px.copy()
new[ROWS[0]:ROWS[1], :] = 13
new[oy:oy + wh, ox:ox + ww] = word
newb = pack4(new)
h0, h1 = gshash(src), gshash(newb)
paints = [('the Controller options\' "Vibration": "%s"' % TEXT, h0, len(src), h1, W, ROWS[0], ROWS[1] - ROWS[0],
           newb[ROWS[0] * W // 2: ROWS[1] * W // 2])]
print('label %016x -> %016x, the word %dx%d at %d,%d' % (h0, h1, ww, wh, ox, oy))

# ---- the help line ----
HW, HH = 120, 52
HELP = ('Square instead', 'of the stick.')
HPX, SQUEEZE, EMBOLDEN = 24, 0.71, 5
hsrc = open(sys.argv[3], 'rb').read()
assert len(hsrc) == HW * HH // 2, len(hsrc)
hpal = clut(sys.argv[4])
halpha = np.minimum(hpal[:, 3] / 128.0, 1.0)
hf = ImageFont.truetype(HELP_FONT, HPX * S)
capt = hf.getbbox('H')[1]
cov = np.zeros((HH, HW))
for li, line in enumerate(HELP):
    bb = hf.getbbox(line)
    b = Image.new('L', (bb[2] - bb[0] + 4 * S, 26 * S), 0)
    ImageDraw.Draw(b).text((2 * S - bb[0], 4 * S - capt), line, font=hf, fill=255)   # (the cap line at row 4)
    b = b.filter(ImageFilter.MaxFilter(EMBOLDEN))
    b = b.resize((int(round(b.width * SQUEEZE / S)) * S, b.height), Image.LANCZOS)
    c = np.asarray(b, dtype=np.float64) / 255.0
    c = c.reshape(c.shape[0] // S, S, c.shape[1] // S, S).mean((1, 3))
    ys, xs = np.nonzero(c > 0.02)
    c = c[:, xs.min():xs.max() + 1]
    if c.shape[1] > HW:
        raise SystemExit('too wide: %r %d' % (line, c.shape[1]))
    ox_ = (HW - c.shape[1]) // 2
    cov[li * 26: li * 26 + 26, ox_:ox_ + c.shape[1]] = np.maximum(cov[li * 26: li * 26 + 26, ox_:ox_ + c.shape[1]], c[:26])
hp = np.abs(cov[..., None] - halpha[None, None, :]).argmin(-1).astype(np.uint8)
hb = pack4(hp)
paints.append(('its help line: "%s"' % ' '.join(HELP), gshash(hsrc), len(hsrc), gshash(hb), HW, 0, HH, hb))
print('help %016x -> %016x' % (gshash(hsrc), gshash(hb)))

if len(sys.argv) > 5:   # previews in the pictures' own palettes
    def show(idx, p, a, bg):
        c = p[idx]
        al = a[idx][..., None]
        return (c[..., :3] * al + np.array(bg, dtype=np.float64) * (1 - al)).astype(np.uint8)
    im = np.concatenate([show(px, pal, pal[:, 3], (120, 160, 70)), show(new, pal, pal[:, 3], (120, 160, 70))], 0)
    Image.fromarray(im).resize((W * 4, im.shape[0] * 4), Image.NEAREST).save(os.path.join(sys.argv[5], 'label.png'))
    im = np.concatenate([show(unpack4(hsrc, HW, HH), hpal, halpha, (225, 228, 215)), show(hp, hpal, halpha, (225, 228, 215))], 0)
    Image.fromarray(im).resize((HW * 4, im.shape[0] * 4), Image.NEAREST).save(os.path.join(sys.argv[5], 'help.png'))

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
