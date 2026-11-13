#!/usr/bin/env python3
"""The game's messages that name the PS2 (its memory card's "(PS2)", "Playstation(R)2", "DUALSHOCK(R)2"), made
without it: the pictures as the game has them, the words cut out and each changed line centred again (left-aligned
in the start-up warning) - the game's own lettering, nothing redrawn. Only what to cut is kept
(runtime/upload_replace_data.h: by the hash of each upload, rows and columns): upload_replace.c changes the game's
bytes as they are uploaded, so nothing of the game's is in the port.

    messages.py <disc image> [preview dir]

The pictures: DATA_USA.AFS entry 101 (#AMT, the 52 memory-card and controller messages, 4-bit, each with its own
palette) and entry 1528 at 946432 (the start-up warning, 504 x 256, 4-bit)."""
import os, struct, sys
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gshash import gshash

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
iso = sys.argv[1]
prev = sys.argv[2] if len(sys.argv) > 2 else None
f = open(iso, 'rb')

def iso_file(path):
    """(first sector, size) of a file in the ISO 9660 image (two levels: /USR/NAME;1)"""
    def dir_entries(sec, size):
        f.seek(sec * 2048)
        d = f.read(size)
        out, i = {}, 0
        while i < len(d):
            l = d[i]
            if l == 0:
                i = (i // 2048 + 1) * 2048
                continue
            ext, sz = struct.unpack_from('<I', d, i + 2)[0], struct.unpack_from('<I', d, i + 10)[0]
            nl = d[i + 32]
            name = d[i + 33:i + 33 + nl].decode('latin1').split(';')[0]
            out[name] = (ext, sz)
            i += l
        return out
    f.seek(16 * 2048)
    pvd = f.read(2048)
    rsec, rsize = struct.unpack_from('<I', pvd, 156 + 2)[0], struct.unpack_from('<I', pvd, 156 + 10)[0]
    ents = dir_entries(rsec, rsize)
    parts = path.strip('/').split('/')
    for p in parts[:-1]:
        ents = dir_entries(*ents[p])
    return ents[parts[-1]]

def afs_entry(afs_path, e):
    sec, _ = iso_file(afs_path)
    base = sec * 2048
    f.seek(base + 8 + 8 * e)
    o, s = struct.unpack('<2I', f.read(8))
    f.seek(base + o)
    return f.read(s)

def unpack4(b, w, h):
    a = np.frombuffer(b, dtype=np.uint8)
    px = np.empty(a.size * 2, dtype=np.uint8)
    px[0::2] = a & 15
    px[1::2] = a >> 4
    return px[:w * h].reshape(h, w).copy()

def pack4(px):
    p = px.reshape(-1)
    return ((p[0::2] & 15) | (p[1::2] << 4)).astype(np.uint8).tobytes()

def lines_of(opaque):
    """the text lines: runs of rows with something in them"""
    rows = opaque.any(1)
    out, y = [], 0
    while y < len(rows):
        if rows[y]:
            y0 = y
            while y < len(rows) and rows[y]:
                y += 1
            out.append((y0, y))
        else:
            y += 1
    return out

def runs_of(cols):
    out, x = [], 0
    while x < len(cols):
        if cols[x]:
            x0 = x
            while x < len(cols) and cols[x]:
                x += 1
            out.append((x0, x))
        else:
            x += 1
    return out

def cut(px, opaque, y0, y1, x0, x1, bg, centre, ops):
    """columns x0..x1 of rows y0..y1 taken out, the rows closed up (bg after); with centre the rows then moved right
    by what puts the line's drawing back where its middle was. Recorded in ops (y0, y1, x0, x1, shift): what
    upload_replace.c does to the game's bytes."""
    w = px.shape[1]
    seg, op = px[y0:y1], opaque[y0:y1]
    keep = np.r_[0:x0, x1:w]
    nseg = np.full_like(seg, bg)
    nop = np.zeros_like(op)
    k = len(keep)
    nseg[:, :k] = seg[:, keep]
    nop[:, :k] = op[:, keep]
    shift = 0
    if centre:
        xs = np.nonzero(nop.any(0))[0]
        oxs = np.nonzero(op.any(0))[0]
        if len(xs):
            mid = (oxs[0] + oxs[-1] + 1) / 2.0   # (the line's old centre)
            shift = int(round(mid - (xs[0] + xs[-1] + 1) / 2.0))
            out = np.full_like(seg, bg)
            outo = np.zeros_like(op)
            if shift >= 0:
                out[:, shift:] = nseg[:, :w - shift]
                outo[:, shift:] = nop[:, :w - shift]
            else:
                out[:, :w + shift] = nseg[:, -shift:]
                outo[:, :w + shift] = nop[:, -shift:]
            nseg, nop = out, outo
    px[y0:y1] = nseg
    opaque[y0:y1] = nop
    ops.append((y0, y1, x0, x1, shift))

def find_all(rgba, y0, y1, tmpl, tmask, scores=None):
    """the columns where the template (rows aligned to the line's top) matches: its lettering is drawn at a
    fraction of a pixel differently from picture to picture, so by the alpha's difference (the best match, under a
    twentieth of the template's own alpha; a true one is under 1%, the others 18% or more)"""
    th, tw = tmask.shape
    seg = rgba[y0:y0 + th, :, 3].astype(np.int32)
    if seg.shape[0] < th:
        return []
    t = tmpl[..., 3].astype(np.int32)
    tot = max(1, int(t.sum()))
    best, bx = None, -1
    for x in range(0, seg.shape[1] - tw + 1):
        e = int(np.abs(seg[:, x:x + tw] - t).sum())
        if best is None or e < best:
            best, bx = e, x
    if scores is not None:
        scores.append(best / tot)
    return [bx] if best is not None and best < tot * 0.05 else []

if prev:
    os.makedirs(prev, exist_ok=True)
    from PIL import Image
pics = []   # (hash of the game's upload, its length, width, height, bg index, ops, hash of the result)

def save(orig_bytes, new_bytes, name, w, h, bg, ops, px=None, pal=None):
    assert len(orig_bytes) == len(new_bytes)
    if orig_bytes == new_bytes:
        return
    pics.append((gshash(orig_bytes), len(orig_bytes), w, h, bg, list(ops), gshash(new_bytes), name))
    if prev and px is not None:
        if pal is not None:
            rgba = pal[px].copy()
            rgba[..., 3] = np.minimum(255, rgba[..., 3].astype(int) * 2)
            Image.fromarray(rgba, 'RGBA').save(os.path.join(prev, name + '.png'))
        else:
            Image.fromarray((px * 17).astype(np.uint8)).save(os.path.join(prev, name + '.png'))

# ---- the memory-card messages (#AMT)
d = afs_entry('/USR/DATA_USA.AFS', 101)
assert d[:4] == b'#AMT'
cnt = struct.unpack_from('<I', d, 0x10)[0]
offs = struct.unpack_from('<%dI' % cnt, d, 0x20)
imgs = []
for k, o in enumerate(offs):
    fl = struct.unpack_from('<3I4H7I', d, o)
    w, h, do, ds, co = fl[5], fl[6], fl[7], fl[8], fl[11]
    raw = d[do + 32:do + 32 + ds]
    pal = np.frombuffer(d[co + 32:co + 32 + 64], dtype=np.uint8).reshape(16, 4)
    imgs.append((raw, unpack4(raw, w, h), pal))

# "(PS2)": message 4's first line ("No memory card (PS2)"), its last word
_, px4, pal4 = imgs[4]
op4 = pal4[:, 3][px4] > 0
l4 = (3, 28)
r4 = runs_of(op4[l4[0]:l4[1]].any(0))
tx0, tx1 = r4[-1]
tmpl = pal4[px4][l4[0]:l4[1], tx0:tx1]
tmask = op4[l4[0]:l4[1], tx0:tx1]

words_out = {48: [(0, -1)], 51: [(0, -1), (2, -1)]}   # (line, word): "Playstation(R)2", "DUALSHOCK(R)2"
for k, (raw, px, pal) in enumerate(imgs):
    rgba = pal[px]
    bg = int(np.argmin(pal[:, 3]))
    opaque = pal[:, 3][px] > 0
    changed = False
    ops = []
    grid = [(3 + 26 * i, 28 + 26 * i) for i in range((px.shape[0] - 4) // 26)]   # (the lines: 26 rows apart)
    for li_, (y0, y1) in enumerate(grid):
        # words by name, last first (the runs move)
        for (li, wi) in words_out.get(k, []):
            if li != li_:
                continue
            rr = runs_of(opaque[y0:y1].any(0))
            a, b = rr[wi]
            prev_end = rr[wi - 1][1] if (wi % len(rr)) > 0 else a
            cut(px, opaque, y0, y1, prev_end, b, bg, True, ops)
            changed = True
        while True:
            rgba = pal[px]
            hits = find_all(rgba, y0, y1, tmpl, tmask)
            if not hits:
                break
            x = hits[0]
            rr = runs_of(opaque[y0:y1].any(0))
            prev_end = max([b for (a, b) in rr if b <= x] or [x])   # (the word before: the space goes too)
            cut(px, opaque, y0, y1, prev_end, x + (tx1 - tx0), bg, True, ops)
            changed = True
    if changed:
        save(raw, pack4(px), 'msg%02d' % k, px.shape[1], px.shape[0], bg, ops, px, pal)

# ---- the start-up warning (left-aligned: the lines closed up, not centred)
e = afs_entry('/USR/DATA_USA.AFS', 1528)
W, H = 504, 256
raw = e[946432:946432 + W * H // 2]
px = unpack4(raw, W, H)
bg = int(np.bincount(px.reshape(-1)).argmax())
opaque = px != bg
lines = lines_of(opaque)
# its "(PS2)": the last word of the line "Insertion of a memory card (PS2)" (the third)
y0, y1 = lines[2]
rr = runs_of(opaque[y0:y1].any(0))
wx0, wx1 = rr[-1]
wt = px[y0:y1, wx0:wx1].copy()
wm = opaque[y0:y1, wx0:wx1].copy()
ws = []
ops = []
for (y0, y1) in lines:
    while True:
        # (by the drawn pixels' difference, as find_all: the line "card (PS2), ..." has it a fraction of a pixel off)
        th_, tw_ = wt.shape
        seg = opaque[y0:y0 + th_].astype(np.int32)
        if seg.shape[0] < th_:
            break
        tm = wm.astype(np.int32)
        best, x = None, -1
        for xx in range(0, W - tw_ + 1):
            e = int(np.abs(seg[:, xx:xx + tw_] - tm).sum())
            if best is None or e < best:
                best, x = e, xx
        ws.append((y0, best / max(1, int(tm.sum()))))
        if best >= tm.sum() * 0.12:
            break
        rr = runs_of(opaque[y0:y1].any(0))
        prev_end = max([b for (a, b) in rr if b <= x] or [x])
        cut(px, opaque, y0, y1, prev_end, x + wt.shape[1], bg, False, ops)
save(raw, pack4(px), 'warning', W, H, bg, ops, px)
print('warning lines (top, best difference):', ' '.join('%d:%.2f' % w for w in ws))
# ---- the table: what to do to which upload (no picture data: the game's own bytes are changed as they come)
out = ['/* made by tools/replace/messages.py from the game\'s disc: do not edit. Each picture: the hash of the game\'s',
       '   upload, its length, width, height (4-bit), the index left where columns go, the hash of the result, and its',
       '   cuts (rows y0..y1: columns x0..x1 out, then the rows moved right by shift) */']
for i, (h, n, w, hh, bg, ops, nh, name) in enumerate(pics):
    out.append('static const RepCut k_cuts_%d[] = {%s};   /* %s */' % (i, ', '.join('{%d, %d, %d, %d, %d}' % o for o in ops), name))
out.append('static const Rep k_rep[] = {')
for i, (h, n, w, hh, bg, ops, nh, name) in enumerate(pics):
    out.append('    {0x%016xull, %d, %d, %d, %d, 0x%016xull, %d, k_cuts_%d},' % (h, n, w, hh, bg, nh, len(ops), i))
out.append('    {0, 0, 0, 0, 0, 0, 0, 0}};')
open(os.path.join(ROOT, 'runtime', 'upload_replace_data.h'), 'w').write('\n'.join(out) + '\n')
print(len(pics), 'pictures in runtime/upload_replace_data.h')
