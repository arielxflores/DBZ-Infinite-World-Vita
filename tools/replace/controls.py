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

# ---------------------------------------------------------------- words in the menus' red lettering, with an "s" of ours
def load(name, w, h, bits):
    src = open(os.path.join(IN, name + '.bin'), 'rb').read()
    assert len(src) == w * h * bits // 8, (name, len(src))
    px = np.frombuffer(src, dtype=np.uint8).reshape(h, w).copy() if bits == 8 else unpack4(src, w, h)
    pal = np.frombuffer(open(os.path.join(IN, name + '.clut'), 'rb').read(), dtype=np.uint8).reshape(-1, 4)[:256].astype(np.float64)
    pal[:, 3] = np.minimum(pal[:, 3] / 128.0, 1.0)
    if bits == 4:
        pal = pal[:16]
    return src, px, pal

def nearest(pm, pal):
    pp = pal.copy()
    pp[:, :3] *= pp[:, 3:4]
    dd = ((pm[:, :, None, :3] - pp[None, None, :, :3]) ** 2).sum(-1) + (255.0 * (pm[:, :, None, 3] - pp[None, None, :, 3])) ** 2
    return dd.argmin(-1).astype(np.uint8)

edits = []   # (what, src, result, w, h, bits, px0, py0, pix, sy0, sy1, shift, fill)

def word_s(what, name, w, h, bits, band, l1, l2, outline, halo, align):
    """band: the word's rows; l1 / l2: the two "l"s' fill columns; outline / halo: their widths in pixels (halo 0:
    none); align: 'centre' (the word centred again in its picture) or 'left' (it stays where it starts)"""
    src, px, pal = load(name, w, h, bits)
    B0, B1 = band
    rgba = pal[px]
    bd = rgba[B0:B1]
    lum = bd[..., :3].mean(-1)
    fillm = (bd[..., 3] >= 0.999) & (bd[..., 0] > 140) & (bd[..., 0] > bd[..., 1] + 60)   # (the red fill)
    outm = (bd[..., 3] >= 0.999) & (bd[..., :3].sum(-1) < 60)
    fr = runs(fillm.any(0))
    assert (l1 in fr) and (l2 in fr), (what, fr)
    CUT = l2[0]
    # the fill rows: the first "l"'s (cap) and the lower-case letters' (the "o" after the "r": the run before l1)
    orow = runs(fillm[:, fr[fr.index(l1) - 1][0]:fr[fr.index(l1) - 1][1]].any(1))
    xr0, xr1 = orow[0][0], orow[-1][1]
    rowfill = {y: np.median(bd[y][fillm[y]][:, :3], 0) for y in range(B1 - B0) if fillm[y].sum() >= 3}
    def at(tab, y):
        if y in tab:
            return tab[y]
        return tab[min(tab, key=lambda k: abs(k - y))]
    dist_out = ndimage.distance_transform_edt(~(fillm | outm))
    rowhalo = {}
    if halo:
        halom = (bd[..., 3] > 0.55) & (bd[..., 3] < 0.97) & (lum > 170) & (dist_out <= halo + 0.5)
        rowhalo = {y: np.median(bd[y][halom[y]], 0) for y in range(B1 - B0) if halom[y].sum() >= 2}
    # the shadow under the word: its alpha by rows below the body (fill, outline, halo) under the first "l"
    body1 = bd[..., 3] > 0.5
    shadm = (bd[..., 3] > 0.0) & (bd[..., 3] <= 0.85) & (lum < 160) & ~fillm
    prof = []
    for k in range(1, 7):
        vals = []
        for x in range(l1[0], l1[1]):
            ys = np.where(body1[:, x])[0]
            yb = ys.max() + k
            vals.append(bd[yb, x, 3] if yb < bd.shape[0] and shadm[yb, x] else 0.0)
        prof.append(float(np.median(vals)))
    while prof and prof[-1] == 0.0:
        prof.pop()
    shadow_col = np.median(bd[shadm][:, :3], 0) if shadm.any() else np.zeros(3)
    # the "s" at 8x: Nunito Black at the lower-case fill's height, its left edge where the second "l"'s was
    f = ImageFont.truetype(FONT, 400)
    bb = f.getbbox('s')
    f = ImageFont.truetype(FONT, int(round(400 * (xr1 - xr0) * S / (bb[3] - bb[1]))))
    bb = f.getbbox('s')
    bh, bw = (B1 - B0) * S, w * S
    big = Image.new('L', (bw, bh), 0)
    ImageDraw.Draw(big).text((CUT * S - bb[0], xr0 * S - bb[1]), 's', font=f, fill=255)
    sfill = np.asarray(big) > 127
    lsmall = fillm.copy()
    lsmall[:, :l1[0]] = False
    lsmall[:, l1[1]:] = False
    F = sfill | np.kron(lsmall, np.ones((S, S), dtype=bool))
    d = ndimage.distance_transform_edt(~F) / S
    O = (d > 0) & (d <= outline)
    H = (d > outline) & (d <= outline + halo)
    img = np.zeros((bh, bw, 4))
    for y in range(B1 - B0):
        rs = slice(y * S, (y + 1) * S)
        fc = at(rowfill, y)
        img[rs][F[rs]] = [fc[0], fc[1], fc[2], 1.0]
        img[rs][O[rs]] = [0, 0, 0, 1.0]
        if halo:
            hc = at(rowhalo, y)
            img[rs][H[rs]] = [hc[0], hc[1], hc[2], hc[3]]
    bodyS = d <= outline + halo
    cov = bodyS.reshape(B1 - B0, S, w, S).mean((1, 3))
    sh = np.zeros_like(cov)
    for x in range(w):
        ys = np.where(cov[:, x] > 0.5)[0]
        if len(ys):
            for k, v in enumerate(prof):
                if ys.max() + 1 + k < sh.shape[0]:
                    sh[ys.max() + 1 + k, x] = v
    sh = ndimage.gaussian_filter1d(sh, 0.6, axis=1)
    free = ~bodyS
    img[free, :3] = shadow_col
    img[free, 3] = np.clip(np.kron(sh, np.ones((S, S)))[free], 0, 1)
    pm = img.copy()
    pm[..., :3] *= pm[..., 3:4]
    pm = pm.reshape(B1 - B0, S, w, S, 4).mean((1, 3))
    clear = [i for i in range(len(pal)) if pal[i, 3] == 0.0]
    # (clear pixels: the clear entry the game's word is ringed with, else the first)
    ring = (bd[..., 3] == 0.0) & (dist_out <= outline + halo + 3)
    ci = np.bincount(px[B0:B1][ring].astype(int), minlength=len(pal)) if ring.any() else np.zeros(len(pal))
    clear_i = int(max(clear, key=lambda i: ci[i]))
    nb = nearest(pm, pal)
    nb[pm[..., 3] < 0.5 / 128] = clear_i
    new = px.copy()
    new[B0:B1, CUT:] = nb[:, CUT:]
    wc = runs((pal[new[B0:B1]][..., 3] > 0).any(0))
    oc = runs((bd[..., 3] > 0).any(0))
    if align == 'centre':
        k = (((w - wc[-1][1]) - wc[0][0]) // 2) if align == 'centre' else 0
        k = max(k, 0)
    else:
        k = 0
    final = new.copy()
    if k:
        final[B0:B1] = clear_i
        final[B0:B1, k:] = new[B0:B1, :w - k]
    res = final.tobytes() if bits == 8 else pack4(final)
    print('%s: lower-case rows %d-%d, shadow %s, the word %d-%d (was %d-%d), moved %d: %016x -> %016x' % (
        what, xr0 + B0, xr1 + B0 - 1, [round(v, 3) for v in prof], wc[0][0], wc[-1][1], oc[0][0], oc[-1][1], k, gshash(src), gshash(res)))
    edits.append((what, src, res, w, h, bits, CUT, B0, new[B0:B1, CUT:], B0, B1, k, clear_i))
    if PREV:
        def show(p):
            c = pal[p]
            bg = np.array([60.0, 120.0, 60.0])
            return (c[..., :3] * c[..., 3:4] + bg * (1 - c[..., 3:4])).clip(0, 255).astype(np.uint8)
        im = np.concatenate([show(px[max(B0 - 2, 0):B1 + 2]), show(final[max(B0 - 2, 0):B1 + 2])], 0)
        Image.fromarray(im).resize((im.shape[1] * 5, im.shape[0] * 5), Image.NEAREST).save(os.path.join(PREV, name + '.png'))

# the Options' panel title (232 x 200, 8-bit): "Controller" in rows 41-80
word_s('the panel title', 'title', 232, 200, 8, (41, 80), (143, 148), (150, 155), 2.0, 2.0, 'centre')
# the Options' list (208 x 200, 8-bit): "Controller" in rows 47-77, the words left-aligned
word_s('the list', 'list', 208, 200, 8, (45, 80), (92, 97), (98, 103), 2.0, 2.0, 'left')
# the Controller page's header (216 x 104, 4-bit): black outline of 3, no halo, a shadow
word_s('the page header', 'header', 216, 104, 4, (34, 74), (145, 152), (154, 161), 3.0, 0.0, 'centre')

# ---------------------------------------------------------------- the Config help lines: an "s" of ours in the game's help lettering
# The Config lines ("Set the controller / configuration to Type A." / "B.") have no lower-case "s" of their own: one is
# drawn in Liberation Sans Regular (SIL Open Font License), its size, squeeze, weight and place fitted to the shape
# of the help lettering's "s" ("Adjust": the fit is of our drawing's parameters; nothing of the game's is kept),
# each pixel the entry of the line's palette whose alpha is nearest.
_, hp, hpal = load('help', 164, 52, 4)
ref = hpal[hp[0:27, 40:48]][..., 3]            # (the help lettering's "s", as alphas: the target of the fit)
def draw_s(size, sq, bold, ox, oy, W=8, H=27):
    f = ImageFont.truetype(HELP_FONT, int(round(size * S)))
    big = Image.new('L', (int(W * S / sq) + 8 * S, H * S), 0)
    bb = f.getbbox('s')
    ImageDraw.Draw(big).text((4 * S - bb[0] + ox * S / sq, oy * S - bb[1]), 's', font=f, fill=255)
    a = np.asarray(big).astype(np.float64) / 255.0
    if bold > 0:
        a = ndimage.grey_dilation(a, size=(1, int(round(bold * S)) + 1))
    nw = int(round(a.shape[1] * sq))
    a = np.asarray(Image.fromarray((a * 255).astype(np.uint8)).resize((nw, a.shape[0]), Image.BILINEAR)).astype(np.float64) / 255
    a = a[:, 4 * S:4 * S + W * S]
    if a.shape[1] < W * S:
        a = np.pad(a, ((0, 0), (0, W * S - a.shape[1])))
    return a.reshape(H, S, W, S).mean((1, 3))
HELP_FONT = '/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf'
best = None
ry = np.where(ref.max(1) > 0)[0]
for size in (22.0, 23.0, 24.0):
    for sq in (0.66, 0.69, 0.72, 0.75, 0.78):
        for bold in (0.6, 0.9, 1.2, 1.5, 1.8):
            for ox in (0.5, 1.0, 1.5, 2.0, 2.5, 3.0):
                for oy in (ry[0] - 1.0, ry[0] - 0.5, ry[0] * 1.0, ry[0] + 0.5):
                    a = draw_s(size, sq, bold, ox, oy)
                    e = ((a - ref) ** 2).sum()
                    if best is None or e < best[0]:
                        best = (e, size, sq, bold, ox, oy)
e, *SP = best
s_alpha = draw_s(*SP)
print('help "s": fitted size %.1f squeeze %.2f bold %.1f at %+.2f, %+.2f (squared error %.2f over %d pixels)' % (*SP, e, ref.size))
if PREV:
    im = np.concatenate([ref, np.full((27, 2), 0.5), s_alpha], 1)
    Image.fromarray((255 - im * 255).astype(np.uint8)).resize((im.shape[1] * 16, 27 * 16), Image.NEAREST).save(os.path.join(PREV, 's_fit.png'))
def help_s(what, name):
    src, px, pal = load(name, 180, 52, 4)
    ink = px != 0
    r1 = runs(ink[0:27].any(0))
    assert r1[-4:-2] == [(132, 134), (136, 138)], (what, r1)
    foot = r1[-4][1] + 1                                # (two columns after the first "l", as in "Adjust the controls")
    # (the same rows as the help line's "s": the lines' letters stand on the same rows; checked by the "o" of "co")
    o_this = runs(ink[0:27, r1[-7][0]:r1[-7][1]].any(1))
    o_ref = runs((hp[0:27, 95:105] != 0).any(1))
    dy = o_this[0][0] - o_ref[0][0]
    alphas = pal[:, 3]
    pix = np.zeros((27, 180 - foot), dtype=np.uint8)
    for y in range(27):
        for x in range(8):
            yy = y - dy
            if 0 <= yy < 27 and foot + x < 180:
                a = s_alpha[yy, x]
                pix[y, x] = 0 if a < 0.5 * alphas[1:].min() else int(np.argmin(np.abs(alphas - a)))
    new = px.copy()
    new[0:27, foot:] = pix
    e1 = runs((new[0:27] != 0).any(0))
    k = ((180 - e1[-1][1]) - e1[0][0]) // 2
    final = new.copy()
    final[0:27] = 0
    final[0:27, k:] = new[0:27, :180 - k]
    res = pack4(final)
    print('%s: "s" from column %d, line 1 moved %d: %016x -> %016x' % (what, foot, k, gshash(src), gshash(res)))
    edits.append((what, src, res, 180, 52, 4, foot, 0, pix, 0, 27, k, 0))
    if PREV:
        im = np.concatenate([np.where(px == 0, 255, 255 - (alphas[px] * 255)).astype(np.uint8), np.full((3, 180), 128, np.uint8),
                             np.where(final == 0, 255, 255 - (alphas[final] * 255)).astype(np.uint8)], 0)
        Image.fromarray(im).resize((180 * 4, im.shape[0] * 4), Image.NEAREST).save(os.path.join(PREV, name + '.png'))
help_s('Config. Type A help', 'cfgA')
help_s('Config. Type B help', 'cfgB')

for n, e in enumerate(edits):
    what, src, res, w, h, bits, px0, py0, pix, sy0, sy1, k, fill = e
    out.append('static const uint8_t k_ctl_pix_%d[] = {   /* %s: columns %d-%d of rows %d-%d, ours (an index a byte) */' % (
        n, what, px0, px0 + pix.shape[1] - 1, py0, py0 + pix.shape[0] - 1))
    flat = pix.reshape(-1)
    for i in range(0, len(flat), 24):
        out.append('    ' + ', '.join('0x%02x' % v for v in flat[i:i + 24]) + ',')
    out.append('};')
edit_lines = []
for n, e in enumerate(edits):
    what, src, res, w, h, bits, px0, py0, pix, sy0, sy1, k, fill = e
    edit_lines.append('    {0x%016xull, %d, %d, %d, %d, 0x%016xull, %d, %d, %d, %d, k_ctl_pix_%d, %d, %d, %d, %d},   /* %s */' % (
        gshash(src), len(src), w, h, bits, gshash(res), px0, py0, pix.shape[1], pix.shape[0], n, sy0, sy1, k, fill, what))

if PREV:
    def show4(p):
        a = np.where(p == 0, 0, 255).astype(np.uint8)
        return 255 - a
    im = np.concatenate([show4(hpx), np.full((4, HW), 128, np.uint8), show4(hnew)], 0)
    Image.fromarray(im).resize((HW * 4, im.shape[0] * 4), Image.NEAREST).save(os.path.join(PREV, 'help.png'))

hdr = ['/* made by tools/replace/controls.py: do not edit. "Controller" as "Controls" in the Options and on the Controller',
       '   page: the Options help line\'s cuts (the game\'s own lettering moved); for the panel title, the list, the page\'s',
       '   header and its Config help lines the columns from the second "l" on (ours: an "s" in their lettering) and the',
       '   rows to move across. By the hash of the game\'s upload. */'] + out
hdr += ['static const Rep k_rep_ctl[] = {', rep_line, '    {0, 0, 0, 0, 0, 0, 0, 0}};',
        'static const Edit k_edit[] = {'] + edit_lines + ['    {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}};']
open(os.path.join(ROOT, 'runtime', 'upload_replace_ctl.h'), 'w').write('\n'.join(hdr) + '\n')
print('runtime/upload_replace_ctl.h written')
