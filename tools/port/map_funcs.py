#!/usr/bin/env python3
"""Carry the function list of the PAL executable over to the USA one through align.py's map.
   map_funcs.py <pal funcs.csv> <pal2usa.map> <usa elf> <text end (usa)> <out.csv>
A function keeps its name when its start and its last instruction fall in runs of the same shift; code the
map does not cover is split into gap_ functions after each jr ra (as the PAL list's gaps were)."""
import csv, struct, sys, bisect

def main():
    rows = list(csv.DictReader(open(sys.argv[1])))
    runs = []
    for line in open(sys.argv[2]):
        a, b, d = line.split()
        runs.append((int(a, 16), int(b, 16), int(d)))
    runs.sort()
    starts = [r[0] for r in runs]
    elf = open(sys.argv[3], 'rb').read()
    text_end = int(sys.argv[4], 16)
    def word(a):
        return struct.unpack_from('<I', elf, a - 0x100000 + 0x80)[0]
    def shift_of(a):
        k = bisect.bisect_right(starts, a) - 1
        if k >= 0 and runs[k][0] <= a < runs[k][1]:
            return runs[k][2]
        return None
    out = []
    lost = 0
    for r in rows:
        s, e = int(r['Start'], 16), int(r['End'], 16)
        ds = shift_of(s)
        de = shift_of(e - 4)
        if ds is not None and ds == de:
            out.append([r['Name'], s + ds, e + ds])
        elif ds is not None:
            out.append([r['Name'], s + ds, None])     # end decided below
        else:
            lost += 1
    out.sort(key=lambda x: x[1])
    # ends: up to the next function at most
    res = []
    for k, (n, s, e) in enumerate(out):
        nxt = out[k + 1][1] if k + 1 < len(out) else text_end
        if e is None or e > nxt:
            e = nxt
        if s < e and s < text_end:
            res.append([n, s, min(e, text_end)])
    # dedupe equal starts
    ded = {}
    for n, s, e in res:
        if s not in ded or e > ded[s][2]:
            ded[s] = [n, s, e]
    res = sorted(ded.values(), key=lambda x: x[1])
    # gaps
    gaps = []
    pos = 0x100000
    for n, s, e in res + [['end', text_end, text_end]]:
        if s > pos:
            a = pos
            while a < s and word(a) == 0:
                a += 4
            g0 = a
            while a < s:
                if word(a) == 0x03e00008 and a + 8 <= s:   # jr ra (+ delay slot)
                    a += 8
                    if g0 < a:
                        gaps.append(['gap_%08x' % g0, g0, a])
                    while a < s and word(a) == 0:
                        a += 4
                    g0 = a
                else:
                    a += 4
            if g0 < s:
                gaps.append(['gap_%08x' % g0, g0, s])
        pos = max(pos, e)
    allf = sorted(res + gaps, key=lambda x: x[1])
    with open(sys.argv[5], 'w', newline='') as f:
        w = csv.writer(f)
        w.writerow(['Name', 'Start', 'End', 'Size'])
        for n, s, e in allf:
            w.writerow([n, '0x%08X' % s, '0x%08X' % e, e - s])
    print('%d functions carried over, %d not, %d gap functions' % (len(res), lost, len(gaps)))

main()
