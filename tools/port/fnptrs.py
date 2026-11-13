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
starts = {int(r['Start'], 16) for r in csv.DictReader(open(sys.argv[2]))}
def prologue(a):
    if a < 0x100000 or a >= text_end or a & 3:
        return False
    w = word(a)
    if w >> 16 != 0x27bd or not (w & 0x8000):
        return False
    p = word(a - 4) if a > 0x100000 else 0
    p2 = word(a - 8) if a > 0x100004 else 0
    # after padding, or after the delay slot of a jr ra / j
    return p == 0 or p2 == 0x03e00008 or (p2 >> 26) == 2
found = set()
for a in range(text_end, 0x100000 + filesz, 4):
    v = word(a)
    if v not in starts and prologue(v):
        found.add(v)
hi = {}
for a in range(0x100000, text_end, 4):
    w = word(a)
    op = w >> 26
    if op == 15:
        hi[(w >> 16) & 31] = (w & 0xFFFF) << 16
    elif op == 9 and ((w >> 21) & 31) in hi:
        v = (hi[(w >> 21) & 31] + ((w & 0xFFFF) - 0x10000 if w & 0x8000 else w & 0xFFFF)) & 0xFFFFFFFF
        if v not in starts and prologue(v):
            found.add(v)
    if op in (2, 3) or w == 0x03e00008:
        hi = {}
for v in sorted(found):
    print('%08x' % v)
print('# %d' % len(found), file=sys.stderr)
