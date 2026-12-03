#!/usr/bin/env python3
"""The Options' third row, "Screen", as "Vita Settings" (build 239, asked by the user: the port's settings screen in
the game's own Options menu, as the Tenkaichi 3 Vita port has it). ux.c opens the settings screen on that row; this
draws its name and its help line. Only what to change is kept (runtime/upload_replace_vs.h, by the hash of each
upload): upload_replace.c changes the game's bytes as they are uploaded, so nothing of the game's is in the port.

    vitasettings.py <ctl dir> <help.bin> [preview dir]

<ctl dir> holds the Options' panel title and list as uploaded, with their palettes (controls.py's inputs: title.bin /
.clut 232 x 200, list.bin / .clut 208 x 200, 8-bit, a word every 40 rows), and help.clut (the help lines' palette);
<help.bin> is the third row's help line as uploaded (188 x 104, 4-bit: "Change the brightness of / the monitor and
the / position of the health / gauge.", IW_UPLOAD_DUMP).

The name: the band of rows "Screen" stands in, all of it ours: "Vita Settings" in Nunito Black (SIL Open Font
License, fonts/) as tall as the game's capitals (its "S"), made the way the game's red lettering is (controls.py's
word_s: the fill coloured by row as the game's letters are on that row, a black outline of 2 pixels, the light halo
of 2 (its colour by row), a soft shadow under it as the game's fades), squeezed across if it would not fit; centred
in the panel title, where the game's word starts in the list. The help line: ours in Liberation Sans Regular (SIL
Open Font License), size, squeeze and weight fitted to the help lettering's "s" (controls.py's fit), each pixel the
palette entry whose alpha is nearest; lines centred, from the top, as the game's are."""
import os, re, sys
import numpy as np
from PIL import Image, ImageDraw, ImageFont
from scipy import ndimage
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gshash import gshash

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
FONT = os.path.join(HERE, 'fonts', 'nunito-latin-900-normal.woff')
HELP_FONT = '/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf'
CTL, HELP = sys.argv[1], sys.argv[2]
PREV = sys.argv[3] if len(sys.argv) > 3 else None
S = 8
WORD = 'Vita Settings'
HELP_LINES = []   # (build 243: the row's help line is the Vita Settings page's, ux.c / vspage.py: this one left empty)
if PREV:
    os.makedirs(PREV, exist_ok=True)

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

def palette(path, n):
    pal = np.frombuffer(open(path, 'rb').read(), dtype=np.uint8).reshape(-1, 4)[:n].astype(np.float64)
    pal[:, 3] = np.minimum(pal[:, 3] / 128.0, 1.0)
    return pal

def nearest(pm, pal):
    pp = pal.copy()
    pp[:, :3] *= pp[:, 3:4]
    dd = ((pm[:, :, None, :3] - pp[None, None, :, :3]) ** 2).sum(-1) + (255.0 * (pm[:, :, None, 3] - pp[None, None, :, 3])) ** 2
    return dd.argmin(-1).astype(np.uint8)

# the edits controls.py made (runtime/upload_replace_ctl.h): applied first at the upload, so the hash after both is ours
CTLH = open(os.path.join(ROOT, 'runtime', 'upload_replace_ctl.h')).read()
def ctl_apply(src, w, h, px):
    hs = '0x%016xull' % gshash(src)
    m = re.search(r'\{%s, (\d+), (\d+), (\d+), (\d+), 0x[0-9a-f]+ull, (\d+), (\d+), (\d+), (\d+), k_ctl_pix_(\d+), (\d+), (\d+), (\d+), (\d+)\}' % hs, CTLH)
    if not m:
        return px
    ln, ew, eh, bits, px0, py0, pw, ph, n, sy0, sy1, sh, fill = map(int, m.groups())
    assert bits == 8 and ew == w and eh == h
    arr = re.search(r'k_ctl_pix_%d\[\] = \{[^\n]*\n(.*?)\};' % n, CTLH, re.S).group(1)
    pix = np.array([int(v, 16) for v in re.findall(r'0x([0-9a-f]{2})', arr)], dtype=np.uint8).reshape(ph, pw)
    out = px.copy()
    out[py0:py0 + ph, px0:px0 + pw] = pix
    for y in range(sy0, sy1):
        if sh:
            out[y, sh:] = out[y, :w - sh].copy()
            out[y, :sh] = fill
    return out

edits = []   # (what, src, result, w, h, bits, px0, py0, pix)

def word(what, name, w, h, band, outline, halo, align):
    src = open(os.path.join(CTL, name + '.bin'), 'rb').read()
    px = np.frombuffer(src, dtype=np.uint8).reshape(h, w).copy()
    pal = palette(os.path.join(CTL, name + '.clut'), 256)
    rgba = pal[px]
    B0, B1 = band
    bd = rgba[B0:B1]
    lum = bd[..., :3].mean(-1)
    fillm = (bd[..., 3] >= 0.999) & (bd[..., 0] > 140) & (bd[..., 0] > bd[..., 1] + 60)
    outm = (bd[..., 3] >= 0.999) & (bd[..., :3].sum(-1) < 60)
    fr = runs(fillm.any(0))
    S0 = fr[0]                                           # (the game's "S": its fill's columns)
    srows = runs(fillm[:, S0[0]:S0[1]].any(1))
    cap0, cap1 = srows[0][0], srows[-1][1]               # (its fill's rows: the capitals' height)
    rowfill = {y: np.median(bd[y][fillm[y]][:, :3], 0) for y in range(B1 - B0) if fillm[y].sum() >= 3}
    def at(tab, y):
        return tab[y] if y in tab else tab[min(tab, key=lambda k: abs(k - y))]
    dist_out = ndimage.distance_transform_edt(~(fillm | outm))
    rowhalo = {}
    if halo:
        halom = (bd[..., 3] > 0.55) & (bd[..., 3] < 0.97) & (lum > 170) & (dist_out <= halo + 0.5)
        rowhalo = {y: np.median(bd[y][halom[y]], 0) for y in range(B1 - B0) if halom[y].sum() >= 2}
    body1 = bd[..., 3] > 0.5
    shadm = (bd[..., 3] > 0.0) & (bd[..., 3] <= 0.85) & (lum < 160) & ~fillm
    prof = []
    for k in range(1, 7):
        vals = []
        for x in range(S0[0], S0[1]):
            ys = np.where(body1[:, x])[0]
            yb = ys.max() + k
            vals.append(bd[yb, x, 3] if yb < bd.shape[0] and shadm[yb, x] else 0.0)
        prof.append(float(np.median(vals)))
    while prof and prof[-1] == 0.0:
        prof.pop()
    shadow_col = np.median(bd[shadm][:, :3], 0) if shadm.any() else np.zeros(3)
    left = runs((bd[..., 3] > 0).any(0))[0][0]           # (where the game's word starts, its halo and all)
    # the word at 8x, its "S" as tall as the game's
    f = ImageFont.truetype(FONT, 400)
    bb = f.getbbox('S')
    size = int(round(400 * (cap1 - cap0) * S / (bb[3] - bb[1])))
    f = ImageFont.truetype(FONT, size)
    bbS = f.getbbox('S')
    bbW = f.getbbox(WORD)
    bh = (B1 - B0) * S
    tw = bbW[2] - bbW[0] + 2 * S
    big = Image.new('L', (tw, bh), 0)
    ImageDraw.Draw(big).text((S - bbW[0], cap0 * S - bbS[1]), WORD, font=f, fill=255)
    room = (w - 2 * (outline + halo) - 6) * S
    sq = min(1.0, room / tw)
    nw = int(round(tw * sq))
    big = big.resize((nw, bh), Image.LANCZOS)
    wordw = nw / S + 2 * (outline + halo)
    x0 = (w - wordw) / 2 + outline + halo if align == 'centre' else left + outline + halo
    x0 = int(round(x0 * S))
    canvas = Image.new('L', (w * S, bh), 0)
    canvas.paste(big, (x0, 0))
    F = np.asarray(canvas) > 127
    d = ndimage.distance_transform_edt(~F) / S
    O = (d > 0) & (d <= outline)
    H = (d > outline) & (d <= outline + halo)
    img = np.zeros((bh, w * S, 4))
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
    ring = (bd[..., 3] == 0.0) & (dist_out <= outline + halo + 3)
    ci = np.bincount(px[B0:B1][ring].astype(int), minlength=len(pal)) if ring.any() else np.zeros(len(pal))
    clear_i = int(max(clear, key=lambda i: ci[i]))
    nb = nearest(pm, pal)
    nb[pm[..., 3] < 0.5 / 128] = clear_i
    before = ctl_apply(src, w, h, px)
    final = before.copy()
    final[B0:B1] = nb
    res = final.tobytes()
    print('%s: caps rows %d-%d, font %d/8, squeeze %.2f, shadow %s: %016x -> %016x' % (
        what, cap0 + B0, cap1 + B0 - 1, size, sq, [round(v, 3) for v in prof], gshash(src), gshash(res)))
    edits.append((what, src, res, w, h, 8, 0, B0, nb))
    if PREV:
        def show(p):
            c = pal[p]
            bg = np.array([60.0, 120.0, 60.0])
            return (c[..., :3] * c[..., 3:4] + bg * (1 - c[..., 3:4])).clip(0, 255).astype(np.uint8)
        im = np.concatenate([show(px), show(final)], 1)
        Image.fromarray(im).resize((im.shape[1] * 3, im.shape[0] * 3), Image.NEAREST).save(os.path.join(PREV, name + '.png'))

def band_of(name, w, h, k):
    """the k-th word's rows (0: Save/Load ...): its body's rows inside the k-th 40-row band, a little room kept"""
    px = np.frombuffer(open(os.path.join(CTL, name + '.bin'), 'rb').read(), dtype=np.uint8).reshape(h, w)
    pal = palette(os.path.join(CTL, name + '.clut'), 256)
    a = pal[px][..., 3] > 0
    r = runs(a[40 * k:40 * (k + 1)].any(1))
    return 40 * k + max(r[0][0] - 1, 0), 40 * k + min(r[-1][1] + 1, 40)

# (build 243: the panel title left as the game's, "Screen": the Vita Settings page draws its own title over the panel,
#  and the game's own Screen page, opened from that page, keeps its name)
if os.environ.get('VS_TITLE'):
    word('the panel title', 'title', 232, 200, band_of('title', 232, 200, 2), 2.0, 2.0, 'centre')
word('the list', 'list', 208, 200, band_of('list', 208, 200, 2), 2.0, 2.0, 'left')

# ---------------------------------------------------------------- the help line, ours in a lettering fitted to the game's
ref_src = open(os.path.join(CTL, 'help.bin'), 'rb').read()
hp = unpack4(ref_src, 164, 52)
hpal = palette(os.path.join(CTL, 'help.clut'), 16)
alphas = hpal[:, 3]
ref = hpal[hp[0:27, 40:48]][..., 3]                    # ("Adjust"'s "s", as alphas: what the fit matches)
def draw_text(t, size, sq, bold, W, H=27, oy=0.0):
    f = ImageFont.truetype(HELP_FONT, int(round(size * S)))
    bb = f.getbbox('s')
    big = Image.new('L', (int(W * S / sq) + 16 * S, H * S), 0)
    ImageDraw.Draw(big).text((4 * S - f.getbbox(t)[0], oy * S - bb[1]), t, font=f, fill=255)
    a = np.asarray(big).astype(np.float64) / 255.0
    if bold > 0:
        a = ndimage.grey_dilation(a, size=(1, int(round(bold * S)) + 1))
    nw = int(round(a.shape[1] * sq))
    a = np.asarray(Image.fromarray((a * 255).astype(np.uint8)).resize((nw, a.shape[0]), Image.BILINEAR)).astype(np.float64) / 255
    a = a[:, 4 * S:4 * S + W * S]
    if a.shape[1] < W * S:
        a = np.pad(a, ((0, 0), (0, W * S - a.shape[1])))
    return a.reshape(H, S, W, S).mean((1, 3))
ry = np.where(ref.max(1) > 0)[0]
best = None
for size in (22.0, 23.0, 24.0):
    for sq in (0.66, 0.69, 0.72, 0.75, 0.78):
        for bold in (0.6, 0.9, 1.2, 1.5, 1.8):
            for ox in (0.5, 1.0, 1.5, 2.0, 2.5, 3.0):
                for oy in (ry[0] - 1.0, ry[0] - 0.5, ry[0] * 1.0, ry[0] + 0.5):
                    f = ImageFont.truetype(HELP_FONT, int(round(size * S)))
                    a = draw_text('s', size, sq, bold, 8, oy=oy)
                    a = np.roll(a, int(round(ox)), axis=1)
                    e = ((a - ref) ** 2).sum()
                    if best is None or e < best[0]:
                        best = (e, size, sq, bold, oy)
e, SIZE, SQ, BOLD, OY = best
print('help lettering: size %.1f squeeze %.2f bold %.1f, the "s" row %+.1f (squared error %.2f)' % (SIZE, SQ, BOLD, OY, e))
src = open(HELP, 'rb').read()
HW, HH = 188, 104
px = unpack4(src, HW, HH)
new = np.zeros_like(px)
for i, t in enumerate(HELP_LINES):
    a = draw_text(t, SIZE, SQ, BOLD, HW + 40, oy=OY)
    cols = np.where(a.max(0) > 0.02)[0]
    a = a[:, cols[0]:cols[-1] + 1]
    if a.shape[1] > HW:
        raise SystemExit('help line %d too wide (%d)' % (i, a.shape[1]))
    x0 = (HW - a.shape[1]) // 2
    for y in range(27):
        yy = 26 * i + y
        if yy >= HH:
            break
        for x in range(a.shape[1]):
            v = a[y, x]
            if v >= 0.5 * alphas[1:].min():
                new[yy, x0 + x] = int(np.argmin(np.abs(alphas - v)))
res = pack4(new)
print('the help line: %016x -> %016x' % (gshash(src), gshash(res)))
edits.append(('the third row\'s help line', src, res, HW, HH, 4, 0, 0, new))
if PREV:
    im = np.concatenate([np.where(px == 0, 255, 255 - alphas[px] * 255), np.full((3, HW), 128),
                         np.where(new == 0, 255, 255 - alphas[new] * 255)], 0).astype(np.uint8)
    Image.fromarray(im).resize((HW * 4, im.shape[0] * 4), Image.NEAREST).save(os.path.join(PREV, 'help.png'))

out = ['/* made by tools/replace/vitasettings.py: do not edit. The Options\' third row, "Screen", as "Vita Settings":',
       '   rows of ours in the panel title and the list (after controls.py\'s edits of theirs), and the row\'s help line.',
       '   By the hash of the game\'s upload. */']
lines = []
for n, (what, src, res, w, h, bits, px0, py0, pix) in enumerate(edits):
    out.append('static const uint8_t k_vs_pix_%d[] = {   /* %s: rows %d-%d, ours (an index a byte) */' % (n, what, py0, py0 + pix.shape[0] - 1))
    flat = pix.reshape(-1)
    for i in range(0, len(flat), 32):
        out.append('    ' + ','.join('0x%02x' % v for v in flat[i:i + 32]) + ',')
    out.append('};')
    lines.append('    {0x%016xull, %d, %d, %d, %d, 0x%016xull, %d, %d, %d, %d, k_vs_pix_%d, 0, 0, 0, 0},   /* %s */' % (
        gshash(src), len(src), w, h, bits, gshash(res), px0, py0, pix.shape[1], pix.shape[0], n, what))
out += ['static const Edit k_edit_vs[] = {'] + lines + ['    {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}};']
open(os.path.join(ROOT, 'runtime', 'upload_replace_vs.h'), 'w').write('\n'.join(out) + '\n')
print('runtime/upload_replace_vs.h written')
