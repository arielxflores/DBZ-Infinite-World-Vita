#!/usr/bin/env python3
"""The Vita Settings page's words (build 243): every title, row, value and help line the page shows, drawn here once
in lettering made to look like the Options' own (the Screen page's: rounded bold letters, a cream-green fill under a
dark outline for the rows, teal for the values, the red lettering of the panel titles), into one picture of ours
(runtime/vspage_atlas.h: a PNG and where each word lies in it). Nothing of the game's is in it: the fonts are Nunito
Black and Liberation Sans (SIL Open Font License), the colours measured from the game's page.

    python3 tools/replace/vspage.py [preview.png]

The page (ux.c) is laid out in the stretched menus' pixels (960 x 544): rows 47.5 apart, their letters 20 pixels
tall; the 4:3 menus draw the same page narrower (the GPU).

(build 259) Also the L2 / R2 row ux.c adds to the game's Controls page (ctl:...): its label as the page's labels look
(the lit row's: a green fill lighter at the top, a dark outline, a cream ring and a soft halo; Nunito Black widened as
the page shows the game's 640 pixels across 960) and its values as the page's values ("ON", "A": wide heavy capitals,
teal lighter at the top, a black outline, a cream ring; Inter Black, SIL Open Font License, widened), fitted to the PC
build's picture of the page. The dull look of the row when not chosen is ux.c's (half the colour, as the game's)."""
import io, os, sys
import numpy as np
from PIL import Image, ImageDraw, ImageFont
from scipy import ndimage

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
NUNITO = os.path.join(HERE, 'fonts', 'nunito-latin-900-normal.woff')
INTER = '/usr/share/fonts/opentype/inter/Inter-Black.otf'   # (build 259: the Controls page's values)
SANS = '/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf'
S = 4

# ------------------------------------------------------------------ the page's words (ux.c asks for them by these)
TITLE = ['Vita Settings']
SECTIONS = ['Display', 'Extras', 'Player 1 (you)', 'Player 2']
ROWS = ['Menus', 'Fight HUD', 'Fight frame rate', 'Resolution', 'Aura Burst glow', 'Screen', 'Unlock All', 'Destroyed stages',
        'Hidden characters', 'Mission clock', 'Health', 'Ki', 'Fatigue', 'Ultimate Body', 'Speed', 'Fusion, Aura Burst']
VALUES = ['Stretched', '4:3 borders', '4:3 black bars', 'At the sides', 'In the middle', 'Off', 'On',
          '100%', '90%', '80%', '70%',
          'Normal', 'Infinite', 'One hit KOs', 'Up to 7 bars', 'None', 'Never drains', 'Never tired',
          'Tired after a hit', 'Fast', 'Very fast', 'Ultra fast', 'Unlimited', 'On? Press X', 'Off? Press X',
          'Up to 60', 'Even']
HELP = {
    'menus:0': ['The menus fill the 16:9 screen.', 'Fights and films are always 16:9.'],
    'menus:1': ['The menus in 4:3 with gold', 'borders at the sides.', 'Your own: ux0:data/iw/bars'],
    'menus:2': ['The menus in 4:3 with', 'black bars at the sides.'],
    'hud:0': ['The fight HUD unstretched,', 'each part at its side.'],
    'hud:1': ['The fight HUD unstretched,', 'in the middle, as on 4:3.'],
    'hud:2': ['The fight HUD stretched', 'across the screen.'],
    'res:0': ['Drawn at the screen\'s full', 'resolution, 960 x 544. A change', 'takes effect at the next start.'],
    'res:1': ['Drawn at fewer pixels, then', 'scaled up: softer, as the PS2.', 'Takes effect at the next start.'],
    'touch:0': ['L2 and R2 on the rear touch pad:', 'its left half is L2, its right', 'half R2.'],
    'touch:1': ['L2 and R2 on the screen: touch', 'its left half for L2, its right', 'half for R2.'],
    'pace:0': ['Fights as fast as the Vita can', 'draw them, up to 60: the most', 'pictures, the pace a little uneven.'],
    'pace:1': ['An even pace in fights: 60 where', 'the Vita keeps up, else a steady', '30. Some find it smoother.'],
    'aura_glow:0': ['On: the dark glow over a fighter', 'in Aura Burst, as in the game.'],
    'aura_glow:1': ['Off: no dark glow over a fighter', 'in Aura Burst, only the aura.'],
    'gamescreen': ['Press X to open the Screen page:', 'Brightness, Screen Display Mode', 'and No Flicker Mode.'],
    'unlock': ['Every fighter, stage, costume and', 'capsule, and 9,999,999 Zenni.', 'Save in the game to keep it.'],
    'unlock:on': ['Press X to unlock everything', 'for the save you load.'],
    'unlock:off': ['Press X: your own unlocks', 'and Zenni come back.'],
    'destroyed_stages': ['Namek, the Island, the City and', 'the Rocky Desert, destroyed.'],
    'hidden_characters': ['Seven costumes become the', 'characters the game hides.'],
    'mission_clock:0': ["On: Dragon Mission's timed", 'missions run on their clock,', 'as in the game.'],
    'mission_clock:1': ["Off: Dragon Mission's timed", 'missions never run out of time.'],
    'health': ['Infinite, one hit KOs, or healing', 'that fills up to 7 bars.'],
    'ki': ['Infinite, none at all, or ki', 'that never drains by itself.'],
    'fatigue': ['Never tired, or tired after', 'a single hit.'],
    'body': ['Normal hits never stagger,', 'as in Aura Burst.'],
    'speed': ['How fast the fighter moves:', '1.5, 2 or 2.5 times.'],
    'fusion': ['A fusion lasts the whole fight;', 'Aura Burst until tired.'],
    'section': ['Up and Down: a setting.', 'Left and Right: change it.', 'O: back.'],
    'vita': ['Settings for the PS Vita:', 'the menus, the HUD,', 'extras and cheats.'],
}

def text_mask(text, font_path, px_cap, squeeze=1.0, ref='H'):
    """the letters' coverage at S x, their capitals px_cap pixels tall"""
    f = ImageFont.truetype(font_path, 200)
    bb = f.getbbox(ref)
    size = int(round(200 * px_cap * S / (bb[3] - bb[1])))
    f = ImageFont.truetype(font_path, size)
    bb = f.getbbox(text)
    asc = f.getbbox(ref)
    pad = 24 * S
    w, h = bb[2] - bb[0] + 2 * pad, int((asc[3] - asc[1]) * 1.6) + 2 * pad
    im = Image.new('L', (w, h), 0)
    ImageDraw.Draw(im).text((pad - bb[0], pad - asc[1]), text, font=f, fill=255)
    if squeeze != 1.0:
        im = im.resize((int(round(w * squeeze)), h), Image.LANCZOS)
    return np.asarray(im).astype(np.float64) / 255.0, pad - 0 * S, pad   # (the capitals' top at row pad)

def styled(text, font_path, cap, top, bottom, outline, outline_col, halo=0.0, halo_col=None, squeeze=1.0):
    a, _, captop = text_mask(text, font_path, cap, squeeze)
    F = a > 0.5
    d = ndimage.distance_transform_edt(~F) / S
    h, w = a.shape
    img = np.zeros((h, w, 4))
    ys = (np.arange(h) - captop) / max(cap * S, 1)
    t = np.clip(ys, 0, 1)[:, None]
    top, bottom = np.asarray(top) / 255.0, np.asarray(bottom) / 255.0
    outline_col = np.asarray(outline_col) / 255.0
    fill = top[None, None, :] * (1 - t[..., None]) + bottom[None, None, :] * t[..., None]
    fill = np.broadcast_to(fill, (h, w, 3))
    img[..., :3] = np.where(F[..., None], fill, 0)
    img[..., 3] = F
    O = (~F) & (d <= outline)
    img[O, :3] = outline_col
    img[O, 3] = 1.0
    if halo:
        H = (d > outline) & (d <= outline + halo)
        img[H, :3] = np.asarray(halo_col[:3]) / 255.0
        img[H, 3] = halo_col[3]
    # down to the screen's pixels (premultiplied), cropped
    pm = img.copy()
    pm[..., :3] *= pm[..., 3:4]
    hh, ww = h // S * S, w // S * S
    pm = pm[:hh, :ww].reshape(hh // S, S, ww // S, S, 4).mean((1, 3))
    al = pm[..., 3:4]
    rgb = np.where(al > 0, pm[..., :3] / np.maximum(al, 1e-6), 0)
    out = np.concatenate([rgb, al], -1)
    # (the rows from a capital's height above the capitals' middle to as far below it: every word the same height,
    #  its capitals' middle in its middle, so words are placed by their capitals whatever their letters)
    nz = np.where(out[..., 3] > 0.01)
    cc = captop / S + cap / 2.0
    y0, y1, x0, x1 = int(round(cc - cap)), int(round(cc + cap)), nz[1].min(), nz[1].max() + 1
    assert y0 >= 0 and y0 <= nz[0].min() and y1 >= nz[0].max() + 1, text
    return (np.clip(out[y0:y1, x0:x1], 0, 1) * 255 + 0.5).astype(np.uint8)

def styled_ring(text, font_path, cap, wide, top, bottom, outline, outline_col, ring, ring_col, halo, halo_col):
    """(build 259) the Controls page's lettering: the fill's gradient over the capitals, an outline, a ring round it
    and a soft halo (halo_col with its alpha), widened across by wide"""
    a, _, captop = text_mask(text, font_path, cap, wide)
    F = a > 0.5
    d = ndimage.distance_transform_edt(~F) / S
    h, w = a.shape
    img = np.zeros((h, w, 4))
    t = np.clip((np.arange(h) - captop) / max(cap * S, 1), 0, 1)[:, None]
    top, bottom = np.asarray(top) / 255.0, np.asarray(bottom) / 255.0
    fill = top[None, None, :] * (1 - t[..., None]) + bottom[None, None, :] * t[..., None]
    img[..., :3] = np.where(F[..., None], np.broadcast_to(fill, (h, w, 3)), 0)
    img[..., 3] = F
    for lo, hi, col, al in ((0, outline, outline_col, 1.0), (outline, outline + ring, ring_col, 1.0),
                            (outline + ring, outline + ring + halo, halo_col[:3], halo_col[3])):
        M = (~F) & (d > lo) & (d <= hi)
        img[M, :3] = np.asarray(col) / 255.0
        img[M, 3] = al
    pm = img.copy()
    pm[..., :3] *= pm[..., 3:4]
    hh, ww = h // S * S, w // S * S
    pm = pm[:hh, :ww].reshape(hh // S, S, ww // S, S, 4).mean((1, 3))
    al = pm[..., 3:4]
    rgb = np.where(al > 0, pm[..., :3] / np.maximum(al, 1e-6), 0)
    out = np.concatenate([rgb, al], -1)
    nz = np.where(out[..., 3] > 0.01)
    cc = captop / S + cap / 2.0
    y0, y1, x0, x1 = int(round(cc - cap)), int(round(cc + cap)), nz[1].min(), nz[1].max() + 1
    assert y0 >= 0 and y0 <= nz[0].min() and y1 >= nz[0].max() + 1, text
    return (np.clip(out[y0:y1, x0:x1], 0, 1) * 255 + 0.5).astype(np.uint8)

def help_line(text):
    """a help line as the game's own look in Pan's bubble: black, capitals 18.5 pixels tall, wide letters set close,
    a little heavier than Liberation Sans' regular"""
    f = ImageFont.truetype(SANS, 200)
    bb = f.getbbox('H')
    size = int(round(200 * 18.5 * S / (bb[3] - bb[1])))
    f = ImageFont.truetype(SANS, size)
    bb = f.getbbox('H')
    w, h = int(f.getlength(text)) + 32 * S, int(size * 1.5) + 8 * S
    im = Image.new('L', (w, h), 0)
    d = ImageDraw.Draw(im)
    x = 8 * S
    for i, ch in enumerate(text):   # (set 1.2 pixels closer than the font's spacing)
        d.text((x, 8 * S), ch, font=f, fill=255)
        x += f.getlength(text[:i + 1]) - f.getlength(text[:i]) - 1.2 * S
    a = np.asarray(im) > 127
    a = ndimage.distance_transform_edt(~a) / S <= 0.45   # (heavier by 0.45 pixels)
    a = np.asarray(Image.fromarray((a * 255).astype(np.uint8)).resize((int(w * 1.12), h), Image.LANCZOS)) / 255.0
    h, w = a.shape
    hh, ww = h // S * S, w // S * S
    cov = a[:hh, :ww].reshape(hh // S, S, ww // S, S).mean((1, 3))
    nz = np.where(cov > 0.01)
    cc = (8 * S + (bb[1] + bb[3]) / 2.0) / S   # (the capitals' middle: the line 32 rows high around it)
    y0 = int(round(cc - 16))
    assert y0 >= 0 and y0 <= nz[0].min() and y0 + 32 >= nz[0].max() + 1, text
    cov = cov[y0:y0 + 32, nz[1].min():nz[1].max() + 1]
    out = np.zeros(cov.shape + (4,), dtype=np.uint8)
    out[..., 3] = (np.clip(cov, 0, 1) * 255 + 0.5).astype(np.uint8)   # (black letters: alpha only)
    return out

def help_glyph(ch, phase):
    """(build 244) one letter of the help lines, as help_line draws them (the same size, weight and widening), its pen
    phase / 4 of a pixel on: (its pixels, 32 rows around the capitals' middle, alpha only; its left column's offset
    from the pen in whole pixels). The lines are set at run time from these (ux.c): the VPK ~250 KB smaller than
    with every line drawn whole (r243a / r243b: the Vita's upload timed out committing 243's larger package)"""
    f = ImageFont.truetype(SANS, 200)
    bb = f.getbbox('H')
    size = int(round(200 * 18.5 * S / (bb[3] - bb[1])))
    f = ImageFont.truetype(SANS, size)
    bb = f.getbbox('H')
    pad = 8 * S
    pen = (9 + phase / 4.0) * S / 1.12   # (the pen before the widening by 1.12: after it, at 9 + phase / 4 pixels)
    w, h = int(f.getlength(ch)) + 2 * pad + 4 * S, int(size * 1.5) + 8 * S
    im = Image.new('L', (w, h), 0)
    ImageDraw.Draw(im).text((pen, 8 * S), ch, font=f, fill=255)
    a = np.asarray(im) > 127
    if not a.any():
        return None, 0
    a = ndimage.distance_transform_edt(~a) / S <= 0.45
    a = np.asarray(Image.fromarray((a * 255).astype(np.uint8)).resize((int(w * 1.12), h), Image.LANCZOS)) / 255.0
    h2, w2 = a.shape
    hh, ww = h2 // S * S, w2 // S * S
    cov = a[:hh, :ww].reshape(hh // S, S, ww // S, S).mean((1, 3))
    cc = (8 * S + (bb[1] + bb[3]) / 2.0) / S
    y0 = int(round(cc - 16))
    cov = cov[y0:y0 + 32]
    cols = np.where(cov.max(0) > 0.01)[0]
    x0 = cols[0]
    cov = cov[:, x0:cols[-1] + 1]
    out = np.zeros(cov.shape + (4,), dtype=np.uint8)
    out[..., 3] = (np.clip(cov, 0, 1) * 255 + 0.5).astype(np.uint8)
    return out, int(x0) - 9   # (the pen at 9 + phase / 4 after the widening: the letter's columns from column 9)

def help_advance(ch):
    """the pen's move after a letter, in 64ths of a pixel (set 1.2 pixels closer, then widened 1.12)"""
    f = ImageFont.truetype(SANS, 200)
    bb = f.getbbox('H')
    size = int(round(200 * 18.5 * S / (bb[3] - bb[1])))
    f = ImageFont.truetype(SANS, size)
    return int(round((f.getlength(ch) - 1.2 * S) * 1.12 / S * 64))

entries = []   # (key, rgba)
for t in TITLE:
    entries.append(('title:' + t, styled(t, NUNITO, 22, (255, 64, 64), (176, 16, 24), 2.0, (0, 0, 0), 2.0, (250, 250, 250, 0.95))))
for t in SECTIONS:
    entries.append(('section:' + t, styled(t, NUNITO, 17, (200, 248, 96), (120, 200, 48), 2.0, (8, 20, 4))))
for t in ROWS:
    entries.append(('row:' + t, styled(t, NUNITO, 19, (236, 244, 196), (172, 196, 108), 2.0, (12, 20, 8))))
for t in VALUES:
    entries.append(('value:' + t, styled(t, NUNITO, 19, (120, 224, 236), (32, 132, 150), 2.0, (0, 0, 0))))
for k in ('<', '>'):
    entries.append(('arrow:' + k, styled(k, NUNITO, 19, (120, 224, 236), (32, 132, 150), 2.0, (0, 0, 0))))
# (build 259) the Controls page's L2 / R2 row
entries.append(('ctl:L2 / R2', styled_ring('L2 / R2', NUNITO, 18, 1.22, (176, 222, 108), (104, 156, 60), 1.8, (30, 38, 24),
                                           1.2, (214, 226, 172), 1.0, (190, 205, 150, 0.5))))
for t in ('REAR', 'FRONT'):
    entries.append(('ctl:' + t, styled_ring(t, INTER, 16, 1.42, (40, 206, 226), (0, 128, 146), 2.2, (0, 0, 0),
                                            1.7, (236, 234, 205), 0.8, (200, 205, 170, 0.5))))
glyphs = {}
for c in range(32, 127):
    for ph in range(4):
        im, ox = help_glyph(chr(c), ph)
        glyphs[(c, ph)] = ox
        if im is not None:
            entries.append(('glyph:%d:%d' % (c, ph), im))

# packed into rows of an atlas 1024 wide
W = 1024
x = y = rowh = 0
places = []
for key, im in entries:
    h, w = im.shape[:2]
    if x + w > W:
        x, y, rowh = 0, y + rowh + 1, 0
    places.append((key, x, y, w, h))
    x += w + 1
    rowh = max(rowh, h)
H = y + rowh
atlas = np.zeros((H, W, 4), dtype=np.uint8)
for (key, im), (_, px, py, w, h) in zip(entries, places):
    atlas[py:py + h, px:px + w] = im
buf = io.BytesIO()
# (as 256 colours with their alphas: a quarter of the size, each colour within a few levels of the drawn one)
Image.fromarray(atlas, 'RGBA').quantize(256, method=Image.Quantize.FASTOCTREE, dither=Image.Dither.NONE).save(buf, 'PNG', optimize=True)
png = buf.getvalue()
out = ['/* made by tools/replace/vspage.py: do not edit. The Vita Settings page\'s words, ours (Nunito Black, Liberation',
       '   Sans: SIL Open Font License), in a %d x %d picture: a PNG, and where each word lies in it. */' % (W, H),
       'static const unsigned char k_vsp_png[%d] = {' % len(png)]
for i in range(0, len(png), 24):
    out.append('    ' + ','.join('%d' % b for b in png[i:i + 24]) + ',')
out.append('};')
out.append('typedef struct { const char *key; unsigned short x, y, w, h; } VspWord;')
out.append('static const VspWord k_vsp_words[] = {')
pl = {}
for key, px, py, w, h in places:
    if key.startswith('glyph:'):
        pl[key] = (px, py, w, h)
        continue
    out.append('    {"%s", %d, %d, %d, %d},' % (key.replace('\\', '\\\\').replace('"', '\\"'), px, py, w, h))
out.append('    {0, 0, 0, 0, 0}};')
out.append('/* the help lines\' letters (32-126), each at four quarter-pixel phases of the pen: where it lies (w 0: none), its')
out.append('   left column from the pen; 32 rows, the capitals\' middle at row 16 */')
out.append('typedef struct { unsigned short x, y; unsigned char w, h; signed char ox, pad; } VspGlyph;')
out.append('static const VspGlyph k_vsp_glyph[95][4] = {')
for c in range(32, 127):
    row = []
    for ph in range(4):
        k = 'glyph:%d:%d' % (c, ph)
        if k in pl:
            px, py, w, h = pl[k]
            row.append('{%d, %d, %d, %d, %d, 0}' % (px, py, w, h, glyphs[(c, ph)]))
        else:
            row.append('{0, 0, 0, 0, 0, 0}')
    out.append('    {%s},   /* %r */' % (', '.join(row), chr(c)))
out.append('};')
out.append('static const unsigned short k_vsp_adv64[95] = {%s};' % ', '.join(str(help_advance(chr(c))) for c in range(32, 127)))
out.append('typedef struct { const char *key; const char *line[3]; } VspHelp;')
out.append('static const VspHelp k_vsp_help[] = {')
def cstr(t):
    return '"%s"' % t.replace('\\', '\\\\').replace('"', '\\"')
for key, lines in HELP.items():
    out.append('    {%s, {%s}},' % (cstr(key), ', '.join(cstr(l) for l in lines) + ''.join(', 0' for _ in range(3 - len(lines)))))
out.append('    {0, {0, 0, 0}}};')
open(os.path.join(ROOT, 'runtime', 'vspage_atlas.h'), 'w').write('\n'.join(out) + '\n')
print('atlas %d x %d, %d words, PNG %d bytes' % (W, H, len(places), len(png)))
if len(sys.argv) > 1:
    bg = np.zeros((H, W, 3), dtype=np.uint8)
    bg[:] = (20, 60, 20)
    a = atlas[..., 3:4] / 255.0
    Image.fromarray((atlas[..., :3] * a + bg * (1 - a)).astype(np.uint8)).save(sys.argv[1])
