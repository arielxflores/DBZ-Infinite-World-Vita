#!/usr/bin/env python3
"""Addresses of functions only reached through pointers: words in the data, and lui/addiu pairs in the code,
that point at a function prologue (addiu sp, sp, -n) and are not function starts yet.
   fnptrs.py <elf> <funcs.csv> <text end hex>   -> prints addresses (for config/entries)"""
import csv, struct, sys
elf = open(sys.argv[1], 'rb').read()
phoff, = struct.unpack_from('<I', elf, 28)
filesz = struct.unpack_from('<I', elf, phoff + 16)[0]
text_end = int(sys.argv[3], 16)
def word(a):
    return struct.unpack_from('<I', elf, a - 0x100000 + 0x80)[0]
rows = [(int(r['Start'], 16), int(r['End'], 16)) for r in csv.DictReader(open(sys.argv[2]))]
starts = {a for a, b in rows}
import bisect
rstarts = sorted(rows)
def func_of(a):
    k = bisect.bisect_right(rstarts, (a, 0xFFFFFFFF)) - 1
    return rstarts[k] if k >= 0 and rstarts[k][0] <= a < rstarts[k][1] else None
def prologue(a):
    if a < 0x100000 or a >= text_end or a & 3:
        return False
    w = word(a)
    if not ((w >> 16 == 0x27bd and (w & 0x8000)) or w == 0x03e00008):   # a prologue, or an empty function
        return False
    p = word(a - 4) if a > 0x100000 else 0
    p2 = word(a - 8) if a > 0x100004 else 0
    # after padding, or after the delay slot of a jr ra / j
    return p == 0 or p2 == 0x03e00008 or (p2 >> 26) == 2
def boundary(a):
    if a < 0x100008 or a >= text_end or a & 3:
        return False
    p, p2 = word(a - 4), word(a - 8)
    return p2 == 0x03e00008 or (p2 >> 26) == 2 or (p == 0 and p2 == 0)
found = set()
for a in range(text_end, 0x100000 + filesz, 4):
    v = word(a)
    if v not in starts and (prologue(v) or boundary(v)):
        found.add(v)
# tables of code addresses (switches and handler tables reached with lw + jr / jalr): every entry
def table_at(t):
    out = []
    while t + 4 <= 0x100000 + filesz and len(out) < 512:
        v = word(t)
        if not (0x100000 <= v < text_end) or v & 3:
            break
        out.append(v)
        t += 4
    return out
hi = {}
for a in range(0x100000, text_end, 4):
    w = word(a)
    op = w >> 26
    if op == 15:
        hi[(w >> 16) & 31] = (w & 0xFFFF) << 16
    elif op in (9, 13) and ((w >> 21) & 31) in hi:     # addiu / ori
        lo = w & 0xFFFF
        if op == 9 and lo & 0x8000:
            lo -= 0x10000
        v = (hi[(w >> 21) & 31] + lo) & 0xFFFFFFFF if op == 9 else hi[(w >> 21) & 31] | lo
        if v not in starts and prologue(v):
            found.add(v)
        if text_end <= v < 0x100000 + filesz:
            tab = table_at(v)
            f = func_of(a)
            if len(tab) >= 2:
                for t in tab:
                    # a switch's cases stay inside the function that uses the table; handlers elsewhere are entries
                    if t not in starts and not (f and f[0] <= t < f[1]):
                        found.add(t)
    if op in (2, 3) or w == 0x03e00008:
        hi = {}
for v in sorted(found):
    print('%08x' % v)
print('# %d' % len(found), file=sys.stderr)
