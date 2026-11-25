#!/usr/bin/env python3
"""armlines.py BIN ADDRS [N] (build 207): the cache plugin's per-instruction counts (iwcache addrs=FILE: "addr execs
l1d l1i l2") by source line and by function as written (inlined code under its own name), through llvm-symbolizer
(the binary built with -g: make armrep ARM_EXTRA=-g). Cost as armbench.sh models it: instructions + 20 an L1 miss
+ 120 an L2 miss (cycles). Prints the top N lines and functions, and each function's share."""
import subprocess, sys, collections
binp, addrs = sys.argv[1], sys.argv[2]
N = int(sys.argv[3]) if len(sys.argv) > 3 else 40
SYM = '/usr/bin/llvm-symbolizer-18'
rows = []
for l in open(addrs):
    p = l.split()
    if len(p) >= 5:   # (a sixth column, build 208: the uncached accesses' modelled cycles)
        a, e, d, i, l2 = int(p[0], 16), int(p[1]), int(p[2]), int(p[3]), int(p[4])
        rows.append((a, e, d, i, l2, int(p[5]) if len(p) > 5 else 0))
inp = ''.join('0x%x\n' % r[0] for r in rows)
out = subprocess.run([SYM, '--obj=' + binp, '--inlining', '--functions=short'],
                     input=inp, capture_output=True, text=True).stdout
blocks = out.strip('\n').split('\n\n')
by_line, by_fn, by_pair = collections.Counter(), collections.Counter(), collections.Counter()
ins_fn = collections.Counter()
tot = 0
for r, b in zip(rows, blocks):
    a, e, d, i, l2, uc = r
    cost = e + 20 * (d + i - l2) + 120 * l2 + uc
    tot += cost
    ls = [x for x in b.split('\n') if x and not x.startswith('0x')]
    frames = [(ls[k], ls[k + 1]) for k in range(0, len(ls) - 1, 2)]
    if not frames:
        frames = [('?', '?')]
    fn, loc = frames[0]
    loc = '/'.join(loc.split('/')[-2:])
    loc = ':'.join(loc.split(':')[:2])
    by_line[(fn, loc)] += cost
    by_fn[fn] += cost
    ins_fn[fn] += e
    outer = frames[1][0] + ':' + ':'.join('/'.join(frames[1][1].split('/')[-1:]).split(':')[:2]) if len(frames) > 1 else frames[-1][0]
    by_pair[(outer, fn)] += cost
print('total cost %.1f M cycles' % (tot / 1e6))
print('\nby function as written (inlined code its own): cost %, instructions M')
for fn, c in by_fn.most_common(N):
    print('%6.2f%% %8.2f  %s' % (100.0 * c / tot, ins_fn[fn] / 1e6, fn))
print('\nby source line: cost %')
for (fn, loc), c in by_line.most_common(N):
    print('%6.2f%%  %-40s %s' % (100.0 * c / tot, loc, fn))
print('\nby (direct caller at its line, innermost) function: cost %')
for (o, fn), c in by_pair.most_common(N):
    print('%6.2f%%  %s <- %s' % (100.0 * c / tot, fn, o))
