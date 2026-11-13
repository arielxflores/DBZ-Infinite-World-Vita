#!/usr/bin/env python3
"""The Options' controller picture as a PS Vita. The game shows a DualShock 2 drawn as glowing green line art on its
radar grid (232 x 160, 8-bit palette picture, uploaded whole: the Options screen's "Controller" panel and the
Controller page, where lines from the button labels point at it). This draws a PS Vita in the same style: a dark
green body, bright green 1-texel outlines with a softer inner bevel, the face buttons' symbols in the game's own
symbol colours (green triangle, red circle, blue cross, pink square), and it is written in the picture's own palette
indices (the palette is the game's, unchanged: each pixel takes the nearest of its 256 colours, alpha included).
Only our drawing is kept (runtime/upload_replace_pad.h: the indices, run-length coded, by the hash of the game's
upload), so nothing of the game's is in the port.

The picture is shown 1.61 times wider and 1.21 times taller on the Vita's screen, so it is drawn here in screen
proportions (a Vita 2.18 times as wide as tall, round buttons) and squeezed into the picture's texels. Its face
buttons and shoulder buttons sit where the Controller page's label lines end (they were drawn for the DualShock 2).

    vitapad.py <the game's upload, 232x160 8-bit .bin (IW_UPLOAD_DUMP)> <its palette, 256 RGBA words (IW_TEX_PROBE)>
               [preview dir]"""
import os, sys
import numpy as np
from PIL import Image, ImageDraw
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gshash import gshash

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
W, H = 232, 160
SX, SY = 1.61, 1.21          # a texel on the Vita's screen (the picture is drawn 373 x 194 there)
S = 8                        # supersampling
BG, FILL, LINE = 9, 2, 255   # the palette's clear, its body fill and its brightest line

src = open(sys.argv[1], 'rb').read()
assert len(src) == W * H, len(src)
pal = np.fromfile(sys.argv[2], dtype='<u4')
assert pal.size == 256
pc = np.stack([(pal >> s) & 255 for s in (0, 8, 16, 24)], -1).astype(np.float32)
pa = np.minimum(pc[:, 3] / 128.0, 1.0)

# Two versions (runtime/upload_replace.c picks by the Options task's state as the game uploads it): the Options screen's
# "Controller" panel shows the picture alone on its grid, and there it is moved to the middle of the grid's visible part
# (175p's screenshot: x 431..944, y 165..398 under the "Controller" plate and above the guide's box; there a unit here is
# 1.0 px across, 0.83 down); the Controller page (its label lines end at the buttons) and the Custom page (the game's
# L and R above the shoulders) keep it where it was.
OFFSETS = ((0.0, 0.0), (2.0, -30.5))   # (the pages, the panel)
OX, OY = OFFSETS[0]

def T(x, y):
    return ((x + OX) / SX * S, (y + OY) / SY * S)

def rrect(x0, y0, x1, y1, r, n=24):
    """A rounded rectangle in screen proportions (round corners on the screen), as a polygon in the canvas."""
    pts = []
    for cx, cy, a0 in ((x1 - r, y0 + r, -90), (x1 - r, y1 - r, 0), (x0 + r, y1 - r, 90), (x0 + r, y0 + r, 180)):
        for k in range(n + 1):
            a = np.radians(a0 + 90.0 * k / n)
            pts.append(T(cx + r * np.cos(a), cy + r * np.sin(a)))
    return pts

def ellipse_box(cx, cy, r):
    (a, b), (c, d) = T(cx - r, cy - r), T(cx + r, cy + r)
    return [a, b, c, d]

class Layer:
    def __init__(self):
        self.im = Image.new('L', (W * S, H * S), 0)
        self.d = ImageDraw.Draw(self.im)

LW = int(round(1.05 * S))    # a line: about one texel, as the game's

def build():
    """The picture's indices drawn with the offset (OX, OY) now set."""
    body = Layer()      # the body's dark fill
    line = Layer()      # the bright outlines
    soft = Layer()      # the softer inner lines (bevels, recesses)
    cols = {k: Layer() for k in ('tri', 'circ', 'cross', 'sq')}

    def outline(layer, pts, w=LW):
        layer.d.line(pts + [pts[0]], fill=255, width=w, joint='curve')

    def circle(layer, cx, cy, r, w=LW, fill=None):
        if fill is not None:
            fill.d.ellipse(ellipse_box(cx, cy, r), fill=255)
        layer.d.ellipse(ellipse_box(cx, cy, r), outline=255, width=w)

    # ---- the Vita (screen coordinates in the picture's 373 x 194) ----
    # (the BT3 Vita port's picture's proportions and spacing, port/vita/tools/vita_pic.py, its 128 units x 2.42 here)
    BX0, BY0, BX1, BY1, BR = 37, 47, 337, 180, 61   # (as much of the body below the screen as above it: 20)
    # L and R along the top corners' curve (behind the body: only their outer band shows)
    def band(cx, cy, r0, r1, a0, a1, n=28):
        outer = [T(cx + r1 * np.cos(np.radians(a0 + (a1 - a0) * k / n)), cy + r1 * np.sin(np.radians(a0 + (a1 - a0) * k / n)))
                 for k in range(n + 1)]
        inner = [T(cx + r0 * np.cos(np.radians(a1 - (a1 - a0) * k / n)), cy + r0 * np.sin(np.radians(a1 - (a1 - a0) * k / n)))
                 for k in range(n + 1)]
        return outer + inner
    for p in (band(BX0 + BR, BY0 + BR, BR - 6, BR + 6.5, 204, 266), band(BX1 - BR, BY0 + BR, BR - 6, BR + 6.5, 274, 336)):
        body.d.polygon(p, fill=255)
        outline(line, p)
    pb = rrect(BX0, BY0, BX1, BY1, BR)
    body.d.polygon(pb, fill=255)
    # (the tabs' lower halves hidden under the body: their lines cleared inside it)
    mask = Image.new('L', (W * S, H * S), 0)
    ImageDraw.Draw(mask).polygon(rrect(BX0 + 1.2, BY0 + 1.2, BX1 - 1.2, BY1 - 1.2, BR - 1.2), fill=255)
    line.im.paste(0, mask=mask)
    line.d = ImageDraw.Draw(line.im)
    outline(line, pb)
    outline(soft, rrect(BX0 + 5, BY0 + 5, BX1 - 5, BY1 - 5, BR - 5))
    # the screen (16:9) and its glass
    outline(line, rrect(107, 67, 267, 160, 5))
    outline(soft, rrect(111, 71, 263, 156, 2))
    for k in range(2):                                  # a glint on the glass
        x = 232 + 8 * k
        soft.d.line([T(x, 74), T(x + 14, 88)], fill=150, width=LW)
    # the d-pad: four arrow buttons in a round recess
    DX, DY = 73, 89
    circle(soft, DX, DY, 23)
    arm, half = 19.5, 5.6
    cross = [(DX - half, DY - arm), (DX + half, DY - arm), (DX + half, DY - half), (DX + arm, DY - half),
             (DX + arm, DY + half), (DX + half, DY + half), (DX + half, DY + arm), (DX - half, DY + arm),
             (DX - half, DY + half), (DX - arm, DY + half), (DX - arm, DY - half), (DX - half, DY - half)]
    outline(line, [T(*p) for p in cross])
    for dx, dy in ((0, -1), (1, 0), (0, 1), (-1, 0)):  # an arrow in each arm
        tip = (DX + dx * (arm - 4.5), DY + dy * (arm - 4.5))
        base = (DX + dx * (arm - 9.5), DY + dy * (arm - 9.5))
        px, py = -dy * 2.8, dx * 2.8
        line.d.polygon([T(*tip), T(base[0] + px, base[1] + py), T(base[0] - px, base[1] - py)], fill=255)
    # the face buttons, their symbols in the game's colours
    FX, FY, FDX, FDY, FR = 301, 89, 16.2, 16.2, 8.3
    for (dx, dy), what in (((0, -1), 'tri'), ((1, 0), 'circ'), ((0, 1), 'cross'), ((-1, 0), 'sq')):
        cx, cy = FX + dx * FDX, FY + dy * FDY
        circle(line, cx, cy, FR)
        c = cols[what]
        s = 4.0
        if what == 'tri':
            p = [T(cx, cy - s - 0.4), T(cx + s * 0.95, cy + s * 0.62), T(cx - s * 0.95, cy + s * 0.62)]
            outline(c, p)
        elif what == 'circ':
            circle(c, cx, cy, s)
        elif what == 'cross':
            c.d.line([T(cx - s * 0.8, cy - s * 0.8), T(cx + s * 0.8, cy + s * 0.8)], fill=255, width=LW)
            c.d.line([T(cx + s * 0.8, cy - s * 0.8), T(cx - s * 0.8, cy + s * 0.8)], fill=255, width=LW)
        else:
            outline(c, rrect(cx - s * 0.8, cy - s * 0.8, cx + s * 0.8, cy + s * 0.8, 0.3, 2))
    # the sticks, small, beside the screen's lower corners
    for sx in (89, 284):
        circle(line, sx, 143, 13.5)
        circle(soft, sx, 143, 7.4)

    # ---- to the picture's texels and palette ----
    def down(layer):
        return np.asarray(layer.im.resize((W, H), Image.BOX), dtype=np.float32) / 255.0

    fb, ln, sf = down(body), down(line), down(soft)
    rgb = np.zeros((H, W, 3), np.float32)
    alpha = fb.copy()
    rgb[:] = pc[FILL, :3] * fb[..., None]                     # premultiplied
    def over(cov, colour):
        nonlocal rgb, alpha
        rgb = rgb * (1 - cov[..., None]) + np.asarray(colour, np.float32) * cov[..., None]
        alpha = alpha * (1 - cov) + cov
    over(np.minimum(sf * 0.62, 1), pc[LINE, :3])
    over(ln, pc[LINE, :3])
    for what, idx in (('tri', 172), ('circ', 175), ('cross', 180), ('sq', 209)):
        over(down(cols[what]), pc[idx, :3])

    # nearest palette colour (premultiplied colour and alpha)
    pre = pc[:, :3] * pa[:, None]
    want = np.concatenate([rgb, alpha[..., None] * 255.0], -1).reshape(-1, 4)
    have = np.concatenate([pre, pa[:, None] * 255.0], -1)
    d = ((want[:, None, :] - have[None, :, :]) ** 2 * np.array([1, 1.4, 0.7, 1.2], np.float32)).sum(-1)
    idx = d.argmin(1).astype(np.uint8).reshape(H, W)
    idx[alpha < 0.04] = BG
    sym = sum(down(cols[k]) for k in cols)
    idx[(fb > 0.96) & (ln < 0.03) & (sf < 0.03) & (sym < 0.03)] = FILL   # (the body's plain inside: its own fill)
    newb = idx.tobytes()
    return idx, newb

def rle_of(newb):   # run-length coded: (count 1..255, index) pairs
    rle = bytearray()
    i = 0
    while i < len(newb):
        j = i
        while j < len(newb) and j - i < 255 and newb[j] == newb[i]:
            j += 1
        rle += bytes((j - i, newb[i]))
        i = j
    return rle
h0 = gshash(src)
variants = []
for OX, OY in OFFSETS:
    idx, newb = build()
    rle = rle_of(newb)
    variants.append((idx, rle, gshash(newb)))
    print('upload %016x -> %016x (offset %g, %g), %d bytes run-length coded' % (h0, variants[-1][2], OX, OY, len(rle)))

hdr = os.path.join(ROOT, 'runtime', 'upload_replace_pad.h')
with open(hdr, 'w') as f:
    f.write('/* made by tools/replace/vitapad.py: do not edit. The Options\' controller picture (232 x 160, 8-bit) as a PS\n'
            '   Vita, our own drawing in the picture\'s palette indices, run-length coded ((count, index) pairs): the hash\n'
            '   of the game\'s upload, its length, the hash of the result, its width and height, the pairs. */\n')
    for v, (_, rle, _) in enumerate(variants):
        f.write('static const uint8_t k_pad8_%d[] = {   /* %s */\n' % (v, ('the Controller and Custom pages', "the Options' Controller panel, moved to its grid's middle")[v]))
        for k in range(0, len(rle), 24):
            f.write('    ' + ', '.join('%d' % c for c in rle[k:k + 24]) + ',\n')
        f.write('};\n')
    f.write('/* (variant: 0 the pages, 1 the Options\' panel; upload_replace.c picks) */\n')
    f.write('typedef struct { uint64_t hash; uint32_t len; uint64_t new_hash; uint16_t w, h; uint32_t nrle; const uint8_t *rle; uint8_t variant; } Paint8;\n')
    f.write('static const Paint8 k_paint8[] = {\n')
    for v, (_, rle, h1) in enumerate(variants):
        f.write('    {0x%016xull, %d, 0x%016xull, %d, %d, %d, k_pad8_%d, %d},\n' % (h0, len(src), h1, W, H, len(rle), v, v))
    f.write('    {0, 0, 0, 0, 0, 0, 0, 0}};\n')

if len(sys.argv) > 3:   # previews: the game's and ours in the palette, over the radar grid's green
    out = sys.argv[3]
    def show(ix):
        c = pc[ix]
        a = np.minimum(c[..., 3] / 128.0, 1)[..., None]
        g = np.zeros((H, W, 3), np.float32); g[..., 1] = 45; g[::8, :, 1] = 90; g[:, ::8, 1] = 90
        return (c[..., :3] * a + g * (1 - a)).astype(np.uint8)
    old = np.frombuffer(src, np.uint8).reshape(H, W)
    idx = variants[1][0]
    Image.fromarray(show(variants[0][0])).resize((int(W * SX * 2), int(H * SY * 2)), Image.BILINEAR).save(os.path.join(out, 'vitapad_screen_pages.png'))
    both = np.concatenate([show(old), show(idx)], 1)
    Image.fromarray(both).resize((W * 2 * 3, H * 3), Image.NEAREST).save(os.path.join(out, 'vitapad_texels.png'))
    # as on the Vita's screen (1.61 x 1.21)
    Image.fromarray(show(idx)).resize((int(W * SX * 2), int(H * SY * 2)), Image.BILINEAR).save(os.path.join(out, 'vitapad_screen.png'))
