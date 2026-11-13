#!/usr/bin/env python3
"""The Options' "Controller" as "Controls" (the user, 187p): the title over the Vita picture on the Options screen and
Pan's help line under it. Only what to change is kept (runtime/upload_replace_ctl.h, by the hash of each upload):
upload_replace.c changes the game's bytes as they are uploaded, so nothing of the game's is in the port.

    controls.py <inputs dir> [preview dir]

The inputs dir holds the two pictures as uploaded (IW_UPLOAD_DUMP) and the title's palette (IW_TEX_PROBE=2fa0):
    help.bin              "Adjust the controller / buttons to your liking." (164 x 52, 4-bit, black at alphas)
    title.bin, title.clut the Options' panel titles (232 x 200, 8-bit: Save/Load, Controller, Screen, Sound,
                          Language, 40 rows each)

The help line, in the game's own lettering (moved, nothing redrawn): line 1's "controller" loses its second "l", its
"e" and its "r", and gets the "s" of "Adjust" after its "l" (its body two columns on, as the second "l" stood); line 2's
"buttons " is cut ("Adjust the controls / to your liking."); each line centred again.

The title: "Control" stays the game's; from the second "l" on (column 150) the columns are ours: an "s" (Nunito
Black, SIL Open Font License, fonts/) at the lower-case letters' height (fill rows 53-66, the first "l"'s rows 49-66),
two columns after the "l" as the second "l" stood, made the way the title's lettering is: the fill coloured by row
(each row's colour as the game's letters have it on that row), a black outline of 2 pixels, the light halo of 2
pixels (its colour by row, as the game's), a soft shadow under the halo (its fading over four rows read under the
game's first "l"), the first "l"'s own halo and shadow on its right; drawn 8 times over and taken down as premultiplied
colours, each pixel the palette entry nearest. The word then centred again in its 232 columns."""
import os, sys
import numpy as np
from PIL import Image, ImageDraw, ImageFont
from scipy import ndimage
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gshash import gshash

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
FONT = os.path.join(HERE, 'fonts', 'nunito-latin-900-normal.woff')
IN = sys.argv[1]
PREV = sys.argv[2] if len(sys.argv) > 2 else None
S = 8
if PREV:
    os.makedirs(PREV, exist_ok=True)

REP_ERASE, REP_COPY, REP_COPY_TO = -32768, -32767, -32766

def unpack4(b, w, h):
    a = np.frombuffer(b, dtype=np.uint8)
    p = np.empty(a.size * 2, dtype=np.uint8)
    p[0::2] = a & 15
    p[1::2] = a >> 4
    return p[:w * h].reshape(h, w).copy()

def pack4(p):
    f = p.reshape(-1).astype(np.uint8)
    return (f[0::2] | (f[1::2] << 4)).astype(np.uint8).tobytes()

def runs(v):
    out, s = [], None
    for i, x in enumerate(v):
        if x and s is None:
            s = i
        if not x and s is not None:
            out.append((s, i))
            s = None
    if s is not None:
        out.append((s, len(v)))
    return out

def apply_cuts(px, cuts, bg):
    """upload_replace.c's Rep cuts, the same way"""
    h, w = px.shape
    c = 0
    while c < len(cuts):
        y0, y1, x0, x1, sh = cuts[c]
        if sh == REP_ERASE:
            px[y0:min(y1, h), x0:min(x1, w)] = bg
        elif sh == REP_COPY:
            ty, tx = cuts[c + 1][0], cuts[c + 1][2]
            src = px[y0:y1, x0:x1].copy()
            px[ty:ty + (y1 - y0), tx:tx + (x1 - x0)] = src
            c += 1
        elif x0 < 0:
            raise ValueError('row moves not used here')
        else:
            for y in range(y0, min(y1, h)):
                row = [px[y, x] for x in range(w) if x < x0 or x >= x1]
                row += [bg] * (w - len(row))
                px[y] = [row[x - sh] if 0 <= x - sh < w else bg for x in range(w)]
        c += 1
    return px

out = []   # header text

# ---------------------------------------------------------------- the help line (4-bit, 164 x 52)
HW, HH = 164, 52
hsrc = open(os.path.join(IN, 'help.bin'), 'rb').read()
assert len(hsrc) == HW * HH // 2
hpx = unpack4(hsrc, HW, HH)
ink = hpx != 0
L1, L2 = (0, 27), (27, 52)
r1 = runs(ink[L1[0]:L1[1]].any(0))
r2 = runs(ink[L2[0]:L2[1]].any(0))
# (the layout as the game has it: line 1 "Adjust the controller", line 2 "buttons to your liking.")
assert r1[1] == (32, 53) and r1[-4:] == [(136, 138), (140, 142), (143, 152), (153, 158)], r1
assert r2[0] == (2, 10) and r2[3] == (61, 77), r2
S_X0, S_X1 = 40, 48       # the "s" of "Adjust" (its foot at 40, beside the u's stem at 38-39; the t from 48 on)
assert ink[L1[0]:L1[1], 40].sum() <= 3 and ink[L1[0]:L1[1], 48].sum() <= 3 and ink[L1[0]:L1[1], 49].sum() > 10
NEW_S = 139               # its body (41 on) two columns after the first "l" of "controller" (136-137), as the second was
cuts = [(L1[0], L1[1], NEW_S, HW, REP_ERASE),
        (L1[0], L1[1], S_X0, S_X1, REP_COPY), (L1[0], 0, NEW_S, 0, REP_COPY_TO)]
tmp = apply_cuts(hpx.copy(), cuts, 0)
e1 = runs((tmp[L1[0]:L1[1]] != 0).any(0))
x0, x1 = e1[0][0], e1[-1][1]
k1 = ((HW - x1) - x0) // 2
cuts.append((L1[0], L1[1], HW, HW, k1))
cut2 = (r2[0][0], r2[3][0])   # "buttons " (from the "b" to the "t" of "to")
tmp = apply_cuts(hpx.copy(), [(L2[0], L2[1], cut2[0], cut2[1], 0)], 0)
e2 = runs((tmp[L2[0]:L2[1]] != 0).any(0))
k2 = ((HW - e2[-1][1]) - e2[0][0]) // 2
cuts.append((L2[0], L2[1], cut2[0], cut2[1], k2))
hnew = apply_cuts(hpx.copy(), cuts, 0)
hnb = pack4(hnew)
print('help: line 1 moved %d, line 2 cut %d-%d moved %d: %016x -> %016x' % (k1, cut2[0], cut2[1], k2, gshash(hsrc), gshash(hnb)))
out.append('static const RepCut k_ctl_cuts_help[] = {%s};   /* "controller" -> "controls", "buttons " cut */'
           % ', '.join('{%d, %d, %d, %d, %d}' % c for c in cuts))
rep_line = '    {0x%016xull, %d, %d, %d, 0, 0x%016xull, %d, k_ctl_cuts_help},' % (gshash(hsrc), len(hsrc), HW, HH, gshash(hnb), len(cuts))

# ---------------------------------------------------------------- the title (8-bit, 232 x 200)
TW, TH = 232, 200
tsrc = open(os.path.join(IN, 'title.bin'), 'rb').read()
assert len(tsrc) == TW * TH
tpx = np.frombuffer(tsrc, dtype=np.uint8).reshape(TH, TW).copy()
pal = np.frombuffer(open(os.path.join(IN, 'title.clut'), 'rb').read(), dtype=np.uint8).reshape(-1, 4)[:256].astype(np.float64)
pal[:, 3] = np.minimum(pal[:, 3] / 128.0, 1.0)
B0, B1 = 41, 80            # the "Controller" band
rgba = pal[tpx]
band = rgba[B0:B1]
fillm = (band[..., 3] >= 0.999) & (band[..., 0] > 200) & (band[..., 1] < 170)   # the letters' red fill
outm = (band[..., 3] >= 0.999) & (band[..., :3].sum(-1) < 60)                    # their black outline
assert runs(fillm.any(0))[-4:-2] == [(143, 148), (150, 155)], runs(fillm.any(0))   # (the two "l"s)
CUT = 150                  # ours from the second "l"'s fill on (148-149: the first "l"'s right outline, the game's)
L1C = (143, 148)
FROW0, FROW1 = 53 - B0, 67 - B0   # the lower-case letters' fill rows (53-66)
# each row's fill colour, the game's (median over the row's fill pixels)
rowfill = {}
for y in range(band.shape[0]):
    m = fillm[y]
    if m.sum() >= 3:
        rowfill[y] = np.median(band[y][m][:, :3], 0)
# the halo: light pixels at alpha 0.6-0.95 one or two out from the outline; its colour by row
dist_out = ndimage.distance_transform_edt(~(fillm | outm))
halom = (band[..., 3] > 0.55) & (band[..., 3] < 0.97) & (band[..., :3].mean(-1) > 170) & (dist_out <= 2.5)
rowhalo = {}
for y in range(band.shape[0]):
    m = halom[y]
    if m.sum() >= 2:
        rowhalo[y] = np.median(band[y][m], 0)
hy = sorted(rowhalo)
def halo_at(y):
    if y in rowhalo:
        return rowhalo[y]
    near = min(hy, key=lambda k: abs(k - y))
    return rowhalo[near]
def fill_at(y):
    ks = sorted(rowfill)
    if y in rowfill:
        return rowfill[y]
    near = min(ks, key=lambda k: abs(k - y))
    return rowfill[near]
# the shadow: under the halo, fading over four rows; its alpha by rows below the halo's bottom, as the game's has it
# under the first "l" (the median over its fill's columns), then softened a little across
shadm = (band[..., 3] > 0.0) & (band[..., 3] < 0.5) & (band[..., :3].mean(-1) < 160)
lcols = range(L1C[0], L1C[1])
prof = []
for k in range(1, 5):
    vals = []
    for x in lcols:
        col = band[:, x]
        hb = max(y for y in range(band.shape[0]) if col[y, 3] > 0.5)   # (the halo's last row there)
        vals.append(col[hb + k, 3] if hb + k < band.shape[0] else 0.0)
    prof.append(float(np.median(vals)))
shadow_col = np.median(band[shadm][:, :3], 0)
print('title: shadow under the halo %s, colour %s' % ([round(v, 3) for v in prof], shadow_col.round()))
# the "s", at 8x: its fill rows 53-66, its left edge at column CUT
f = ImageFont.truetype(FONT, 400)
bb = f.getbbox('s')
xh = (FROW1 - FROW0) * S
f = ImageFont.truetype(FONT, int(round(400 * xh / (bb[3] - bb[1]))))
bb = f.getbbox('s')
bh, bwid = band.shape[0] * S, TW * S
big = Image.new('L', (bwid, bh), 0)
ImageDraw.Draw(big).text((CUT * S - bb[0], FROW0 * S - bb[1]), 's', font=f, fill=255)
sfill = np.asarray(big) > 127
# the first "l"'s fill, from the game's picture (only for where its halo and shadow fall right of it)
lfill = np.zeros_like(sfill)
lsmall = fillm.copy()
lsmall[:, :L1C[0]] = False
lsmall[:, L1C[1]:] = False
lfill = np.kron(lsmall, np.ones((S, S), dtype=bool))
F = sfill | lfill
d = ndimage.distance_transform_edt(~F) / S             # (outside the fill, in the picture's pixels)
O = (d > 0) & (d <= 2.0)
H = (d > 2.0) & (d <= 4.0)
yy = (np.arange(bh) // S)[:, None] * np.ones((1, bwid), dtype=int)
img = np.zeros((bh, bwid, 4))
for y in range(band.shape[0]):
    rs = slice(y * S, (y + 1) * S)
    fc, hc = fill_at(y), halo_at(y)
    img[rs][F[rs]] = [fc[0], fc[1], fc[2], 1.0]
    img[rs][O[rs]] = [0, 0, 0, 1.0]
    img[rs][H[rs]] = [hc[0], hc[1], hc[2], hc[3]]
bodyS = (d <= 4.0)
cov = bodyS.reshape(band.shape[0], S, TW, S).mean((1, 3))     # (the halo's coverage, at 1x)
sh = np.zeros_like(cov)
for x in range(TW):
    ys = np.where(cov[:, x] > 0.5)[0]
    if len(ys):
        hb = ys.max()
        for k, v in enumerate(prof):
            if hb + 1 + k < sh.shape[0]:
                sh[hb + 1 + k, x] = v
sh = ndimage.gaussian_filter1d(sh, 0.6, axis=1)
shS = np.kron(sh, np.ones((S, S)))
free = ~bodyS
img[free, :3] = shadow_col
img[free, 3] = np.clip(shS[free], 0, 1)
# taken down (premultiplied), the nearest palette entry (premultiplied too)
pm = img.copy()
pm[..., :3] *= pm[..., 3:4]
pm = pm.reshape(band.shape[0], S, TW, S, 4).mean((1, 3))
pp = pal.copy()
pp[:, :3] *= pp[:, 3:4]
# (clear pixels: the clear entry nearest to the halo's light colour, as the game's clear pixels round its words)
clear = [i for i in range(256) if pal[i, 3] == 0.0]
light = np.array([247.0, 245.0, 226.0])
clear_i = min(clear, key=lambda i: ((pal[i, :3] - light) ** 2).sum())
dd = ((pm[:, :, None, :3] - pp[None, None, :, :3]) ** 2).sum(-1) + (255.0 * (pm[:, :, None, 3] - pp[None, None, :, 3])) ** 2
newband = dd.argmin(-1).astype(np.uint8)
newband[pm[..., 3] < 0.5 / 128] = clear_i
tnew = tpx.copy()
tnew[B0:B1, CUT:] = newband[:, CUT:]
# centred again: the word's columns as drawn
wc = runs((pal[tnew[B0:B1]][..., 3] > 0).any(0))
wx0, wx1 = wc[0][0], wc[-1][1]
ox = runs((band[..., 3] > 0).any(0))
k3 = ((TW - wx1) - wx0) // 2
print('title: the word %d-%d (was %d-%d), moved %d' % (wx0, wx1, ox[0][0], ox[-1][1], k3))
final = tnew.copy()
final[B0:B1] = clear_i
final[B0:B1, k3:] = tnew[B0:B1, :TW - k3]
tnb = final.tobytes()
pix = tnew[B0:B1, CUT:]
out.append('static const uint8_t k_ctl_title_pix[] = {   /* the title\'s "Controls": columns %d-%d of rows %d-%d, ours */' % (CUT, TW - 1, B0, B1 - 1))
flat = pix.reshape(-1)
for i in range(0, len(flat), 24):
    out.append('    ' + ', '.join('0x%02x' % v for v in flat[i:i + 24]) + ',')
out.append('};')
edit_line = '    {0x%016xull, %d, %d, %d, 0x%016xull, %d, %d, %d, %d, k_ctl_title_pix, %d, %d, %d, %d},' % (
    gshash(tsrc), len(tsrc), TW, TH, gshash(tnb), CUT, B0, TW - CUT, B1 - B0, B0, B1, k3, clear_i)
print('title: %016x -> %016x' % (gshash(tsrc), gshash(tnb)))

if PREV:
    def show8(p):
        c = pal[p]
        bg = np.array([60.0, 120.0, 60.0])
        return (c[..., :3] * c[..., 3:4] + bg * (1 - c[..., 3:4])).clip(0, 255).astype(np.uint8)
    im = np.concatenate([show8(tpx[B0 - 2:B1 + 2]), show8(final[B0 - 2:B1 + 2])], 0)
    Image.fromarray(im).resize((im.shape[1] * 5, im.shape[0] * 5), Image.NEAREST).save(os.path.join(PREV, 'title.png'))
    def show4(p):
        a = np.where(p == 0, 0, 255).astype(np.uint8)
        return 255 - a
    im = np.concatenate([show4(hpx), np.full((4, HW), 128, np.uint8), show4(hnew)], 0)
    Image.fromarray(im).resize((HW * 4, im.shape[0] * 4), Image.NEAREST).save(os.path.join(PREV, 'help.png'))

hdr = ['/* made by tools/replace/controls.py: do not edit. The Options\' "Controller" as "Controls": the help line\'s',
       '   cuts (the game\'s own lettering moved) and the title\'s columns from the second "l" on (ours: an "s" in the',
       '   title\'s lettering), with the rows to centre again. By the hash of the game\'s upload. */'] + out
hdr += ['static const Rep k_rep_ctl[] = {', rep_line, '    {0, 0, 0, 0, 0, 0, 0, 0}};',
        'static const Edit8 k_edit8[] = {', edit_line, '    {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}};']
open(os.path.join(ROOT, 'runtime', 'upload_replace_ctl.h'), 'w').write('\n'.join(hdr) + '\n')
print('runtime/upload_replace_ctl.h written')
