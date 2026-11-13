#!/usr/bin/env python3
"""Pictures of the game's with rows painted over in our own drawing, in each picture's palette indices
(runtime/upload_replace_paint.h, upload_replace.c's Paint list: by the hash of the game's upload, its rows replaced).
Only the painted rows are kept, all of them drawn here, so nothing of the game's is in the port.

    paints.py <inputs dir> [preview dir]

The inputs dir holds each picture as uploaded (IW_UPLOAD_DUMP: 4-bit, two pixels a byte) and its palette (16 RGBA
words, alpha 0-128: IW_TEX_PROBE, or read from a decode of the picture, IW_TEX_DUMP):
    label.bin/.clut   the Controller options' "Config. / Vibration" label (176 x 64)
    help.bin/.clut    its help line, "Set the vibration function." (120 x 52)
    select.bin/.clut  the menus' SELECT button picture (168 x 32: the button over its name)
    start.bin/.clut   the Controller page's START button picture (56 x 32)
    duel.bin/.clut    Dragon Duel's match list (232 x 160: four rows, "1P VS 2P" the second)

The label: "Vibration" as "Square Mash" (the Vita has no vibration; the setting switches the fights' stick turning
prompts to Square mashing, qte.c). Its palette: dark greens 0-5 (0 the outline), lighter greens 6-10 (the letters'
fill, light at the top), creams 11/12 (the edge), 13 clear, cream at a little and half alpha 15/14 (the soft halo). The
word is drawn the way the game's lettering is made: the letters (Nunito Black, SIL Open Font License, fonts/) filled
with the palette's gradient (10 at the cap line down to 5 at the baseline), an outline of 1.7 pixels in 0, a cream ring
and the halo, all eight times over and taken down as colours (premultiplied), each pixel then the palette entry nearest
to it. It sits where "Vibration" did (its halo's top at row 37), centred.

The help line: "Square instead / of the stick." in the game's help lettering: Liberation Sans Regular (SIL Open Font
License) at 24 pixels (cap 17 rows, x-height 13, as the game's), squeezed across to 0.71 (the game's help lines
measured), a little heavier, two lines of 26 rows centred. Each pixel's coverage becomes the palette entry whose alpha
is nearest (the help palettes are black at alphas in no order).

SELECT and START: the PS2's buttons (a flat rectangle, a triangle pointing right) drawn as the PS Vita's: the small
capsule both of its buttons are, in the pictures' greys - a black outline, the face light along its top and darker to
its bottom, a faint shadow round it - over the name, as the game's buttons sat (SELECT's capsule where its rectangle
was, START's over its name's middle, its bottom on the name's outline as SELECT's).

Dragon Duel: "1P VS 2P" (two players: on the Vita, two at one console are a multiplayer match) as "MULTIPLAYER" in the
list's lettering: heavy capitals (Inter Black, SIL Open Font License) with their fill rows where the game's are (18
rows, the palette's 5 at the top, 4 in the middle, 3 at the bottom), a dark outline of 2.5 pixels, a light grey halo
(lighter on the lit side, up and right) and its soft edge, and the drop shadow down and to the left, as the other
rows'; squeezed across to 0.9 to keep the row as wide as the others. The row's band (rows 44-80) is ours whole."""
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
DUEL_FONT = '/usr/share/fonts/opentype/inter/Inter-Black.otf'
S = 8   # (drawn this many times over, then taken down)
IN = sys.argv[1]
PREV = sys.argv[2] if len(sys.argv) > 2 else None

def unpack4(b, w, h):
    a = np.frombuffer(b, dtype=np.uint8)
    p = np.empty(a.size * 2, dtype=np.uint8)
    p[0::2] = a & 15
    p[1::2] = a >> 4
    return p.reshape(h, w).copy()

def pack4(p):
    f = p.reshape(-1).astype(np.uint8)
    return (f[0::2] | (f[1::2] << 4)).astype(np.uint8).tobytes()

def clut(name):
    return np.frombuffer(open(os.path.join(IN, name), 'rb').read(), dtype=np.uint8).reshape(-1, 4)[:16].astype(np.float64)

def upload(name, w, h):
    b = open(os.path.join(IN, name), 'rb').read()
    assert len(b) == w * h // 2, (name, len(b))
    return b, unpack4(b, w, h)

def nearest(pm, pal):
    """premultiplied colours (h, w, 4: alpha 0-1) to the palette's nearest entries (pal: alpha 0-1)"""
    pp = pal.copy()
    pp[:, :3] *= pp[:, 3:4]
    d = ((pm[:, :, None, :3] - pp[None, None, :, :3]) ** 2).sum(-1) + (255.0 * (pm[:, :, None, 3] - pp[None, None, :, 3])) ** 2
    return d.argmin(-1)

def down(rgba):
    """drawn S times over (straight alpha) to the picture's pixels, premultiplied"""
    pm = rgba.copy()
    pm[..., :3] *= pm[..., 3:4]
    gh, gw = pm.shape[0] // S, pm.shape[1] // S
    return pm[:gh * S, :gw * S].reshape(gh, S, gw, S, 4).mean((1, 3))

def show(idx, pal, bg):
    c = pal[idx]
    al = c[..., 3:4]
    return (c[..., :3] * al + np.array(bg, dtype=np.float64) * (1 - al)).astype(np.uint8)

def preview(name, before, after, pal, bg, scale=4):
    if PREV:
        im = np.concatenate([show(before, pal, bg), show(after, pal, bg)], 0)
        Image.fromarray(im).resize((im.shape[1] * scale, im.shape[0] * scale), Image.NEAREST).save(os.path.join(PREV, name + '.png'))

paints = []   # (what, hash of the game's upload, its length, hash of the result, width, first row, rows, their bytes)

def keep(what, src, new, w, y0, y1):
    nb = pack4(new)
    paints.append((what, gshash(src), len(src), gshash(nb), w, y0, y1 - y0, nb[y0 * w // 2: y1 * w // 2]))
    print('%-28s %016x -> %016x, rows %d-%d' % (what[:28], gshash(src), gshash(nb), y0, y1))

if PREV:
    os.makedirs(PREV, exist_ok=True)

# ---- the Controller options' label ----
W, H = 176, 64
ROWS = (34, 61)          # the word's band ("Vibration": its halo rows 37-57, columns 43-133)
TEXT = 'Square Mash'
CAP, TRACK = 13.0, 0.4   # (the game's "Config.": cap ~13 rows inside its outline; "Config." drawn so: 73 wide, the game's 72)
W_OUT, W_CREAM, W_HALO, W_HALO2 = 1.7, 0.7, 0.7, 0.6
src, px = upload('label.bin', W, H)
pal = clut('label.clut')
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
pm = down(rgba)
word = nearest(pm, pal)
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
keep('the Controller options\' "Vibration": "%s"' % TEXT, src, new, W, ROWS[0], ROWS[1])
preview('label', px, new, pal, (120, 160, 70))

# ---- its help line ----
HW, HH = 120, 52
HELP = ('Square instead', 'of the stick.')
HPX, SQUEEZE, EMBOLDEN = 24, 0.71, 5
hsrc, hpx = upload('help.bin', HW, HH)
hpal = clut('help.clut')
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
keep('its help line: "%s"' % ' '.join(HELP), hsrc, hp, HW, 0, HH)
if PREV:
    hpal_s = hpal.copy()
    hpal_s[:, 3] = halpha
    preview('help', hpx, hp, hpal_s, (225, 228, 215))

# ---- the PS Vita's START and SELECT buttons ----
def capsule(w, h, cx, top, bw, bh):
    """the PS Vita's START / SELECT button, bw x bh (its outline's outer edge), its top at row top, centred on cx:
    premultiplied colours, the picture's size"""
    gy, gx = np.mgrid[0:h * S, 0:w * S]
    y = (gy + 0.5) / S
    x = (gx + 0.5) / S
    r = bh / 2.0
    x0, x1, yc = cx - bw / 2.0 + r, cx + bw / 2.0 - r, top + r
    d = np.sqrt((x - np.clip(x, x0, x1)) ** 2 + (y - yc) ** 2) - r     # (< 0 inside the outline's outer edge)
    OUT = 1.25
    rgba = np.zeros((h * S, w * S, 4))
    face = d <= -OUT
    t = np.clip((y - (top + OUT)) / (bh - 2 * OUT), 0, 1)     # (0 the face's top, 1 its bottom)
    g = np.interp(t, [0.0, 0.12, 0.3, 0.32, 0.55, 0.8, 1.0], [205, 205, 150, 128, 112, 92, 64])
    g = g * (1.0 - 0.35 * np.clip((d + OUT + 1.6) / 1.6, 0, 1))  # (darker toward its rim: rounded)
    for c in range(3):
        rgba[face, c] = g[face]
    rgba[face, 3] = 1
    rgba[(d > -OUT) & (d <= 0)] = [0, 0, 0, 1]
    rgba[(d > 0) & (d <= 1.2)] = [0, 0, 0, 0.42]
    return down(rgba)

def over(pm, base, pal):
    """premultiplied colours over a picture's pixels (indices): each pixel drawn on, the palette entry nearest"""
    pp = pal.copy()
    pp[:, :3] *= pp[:, 3:4]
    q = nearest(pm + pp[base] * (1 - pm[..., 3:4]), pal)
    return np.where(pm[..., 3] > 0.004, q, base)

sw, sh_ = 168, 32
ssrc, spx = upload('select.bin', sw, sh_)
spal = clut('select.clut')
spal[:, 3] = np.minimum(spal[:, 3] / 128.0, 1.0)
base = spx.copy()
base[0:11, :] = 0                       # (the rectangle: rows 0-10, its bottom shadow on the name's outline)
snew = spx.copy()
snew[0:12] = over(capsule(sw, sh_, 25.0, 0.0, 25.0, 11.0)[0:12], base[0:12], spal)
keep('SELECT as the Vita\'s', ssrc, snew, sw, 0, 12)
preview('select', spx, snew, spal, (60, 95, 60), 8)

tw, th = 56, 32
tsrc, tpx = upload('start.bin', tw, th)
tpal = clut('start.clut')
tpal[:, 3] = np.minimum(tpal[:, 3] / 128.0, 1.0)
base = tpx.copy()
base[0:15, :] = 0                       # (the triangle: rows 0-14, then into the name's outline, under the capsule's)
tnew = tpx.copy()
tnew[0:17] = over(capsule(tw, th, 26.5, 5.0, 25.0, 11.0)[0:17], base[0:17], tpal)
keep('START as the Vita\'s', tsrc, tnew, tw, 0, 17)
preview('start', tpx, tnew, tpal, (60, 95, 60), 8)

# ---- Dragon Duel: "1P VS 2P" as "MULTIPLAYER" ----
DW, DH = 232, 160
BAND = (44, 80)                          # (the second row's band, its halo and shadow: rows 40-45 clear)
DTEXT, DCAP, DSQ, DTRACK, DFILL_TOP = 'MULTIPLAYER', 18.0, 0.9, 3.5, 51
D_OUT, D_HALO, D_SOFT = 2.5, 2.7, 0.9
dsrc, dpx = upload('duel.bin', DW, DH)
dpal = clut('duel.clut')
dpal[:, 3] = np.minimum(dpal[:, 3] / 128.0, 1.0)
CLEAR = 15
f = ImageFont.truetype(DUEL_FONT, 400)
cb = f.getbbox('H')
f = ImageFont.truetype(DUEL_FONT, int(round(400 * DCAP * S / (cb[3] - cb[1]))))
cb = f.getbbox('H')
xs_, x = [], 0.0
for ch in DTEXT:
    xs_.append(x)
    x += f.getlength(ch) * DSQ + DTRACK * S
M = 12 * S
big = Image.new('L', (int(x / DSQ) + 2 * M + 50 * S, int(DCAP * S * 2) + 2 * M), 0)
dr = ImageDraw.Draw(big)
for ch, cx in zip(DTEXT, xs_):
    dr.text((M + cx / DSQ, M - cb[1]), ch, font=f, fill=255)
big = big.resize((int(big.width * DSQ), big.height), Image.LANCZOS)
glyph = np.asarray(big) > 127
dout, ind = ndimage.distance_transform_edt(~glyph, return_indices=True)
dout = dout / S
gh, gw = glyph.shape
yy, xx = np.mgrid[0:gh, 0:gw]
lit = ((xx - ind[1]) - (yy - ind[0])) > 0   # (right of or above the letter: the lit side)
t = np.clip((yy - M) / (DCAP * S), 0, 1)
stops = [(0.0, 5), (0.38, 5), (0.42, 4), (0.66, 4), (0.7, 3), (1.0, 3)]
rgba = np.zeros((gh, gw, 4))
for c in range(4):
    rgba[..., c] = np.interp(t, [s[0] for s in stops], [dpal[s[1]][c] for s in stops])
rgba[~glyph] = 0
w1, w2 = D_OUT, D_OUT + D_HALO
w3 = w2 + D_SOFT
ring = lambda a, b: (~glyph) & (dout > a) & (dout <= b)
rgba[ring(-1, w1)] = dpal[0]
hal = ring(w1, w2)
rgba[hal & lit] = dpal[13]
rgba[hal & ~lit] = dpal[11]
rgba[ring(w2, w3) & lit] = dpal[14]
fig = dout <= w2
shadow = np.zeros_like(fig)
o = 2 * S
shadow[o:, :-o] = fig[:-o, o:]            # (the figure 2 down, 2 left)
rgba[shadow & ~(dout <= w3)] = dpal[6]
pm = down(rgba)
word = nearest(pm, dpal)
word[pm[..., 3] < 0.03] = CLEAR
ys, xs = np.nonzero(word != CLEAR)
word = word[ys.min():ys.max() + 1, xs.min():xs.max() + 1]
wh, ww = word.shape
oy = DFILL_TOP - int(np.nonzero((word == 5).any(1))[0][0])
ox = (DW - ww) // 2
if ww > DW - 4 or oy < BAND[0] or oy + wh > BAND[1]:
    raise SystemExit('MULTIPLAYER does not fit: %d x %d at %d' % (ww, wh, oy))
dnew = dpx.copy()
dnew[BAND[0]:BAND[1], :] = CLEAR
dnew[oy:oy + wh, ox:ox + ww] = word
keep('Dragon Duel: "%s"' % DTEXT, dsrc, dnew, DW, BAND[0], BAND[1])
preview('duel', dpx, dnew, dpal, (40, 90, 150), 3)

hdr = os.path.join(ROOT, 'runtime', 'upload_replace_paint.h')
with open(hdr, 'w') as f:
    f.write('/* made by tools/replace/paints.py: do not edit. Pictures of the game\'s with rows painted over (our own\n'
            '   drawing in the picture\'s palette indices): the hash of the game\'s upload, its length, the hash of the\n'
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
print(len(paints), 'pictures in', hdr)
