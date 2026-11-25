#!/usr/bin/env python3
"""fnsum.py BIN ADDRS FN: FN's (innermost inlined frame) instructions summed by its caller frame and source line."""
import subprocess, sys, collections
binp, addrs, fn = sys.argv[1], sys.argv[2], sys.argv[3]
rows = []
for l in open(addrs):
    p = l.split()
    if len(p) >= 5:
        rows.append((int(p[0], 16), int(p[1]), int(p[2]), int(p[3]), int(p[4]), int(p[5]) if len(p) > 5 else 0))
out = subprocess.run(['/usr/bin/llvm-symbolizer-18', '--obj=' + binp, '--inlining', '--functions=short'], input=''.join('0x%x\n' % r[0] for r in rows), capture_output=True, text=True).stdout
by = collections.Counter(); ins = collections.Counter(); tot = 0
for r, b in zip(rows, out.strip('\n').split('\n\n')):
    ls = [x for x in b.split('\n') if x and not x.startswith('0x')]
    a, e, d, i, l2, uc = r
    cost = e + 20 * (d + i - l2) + 120 * l2 + uc; tot += cost
    if ls and ls[0] == fn:
        loc = ':'.join(ls[1].split('/')[-1].split(':')[:2])
        outer = (ls[2] + '@' + ':'.join(ls[3].split('/')[-1].split(':')[:2])) if len(ls) > 3 else '-'
        by[(outer, loc)] += cost; ins[(outer, loc)] += e
for k, v in sorted(by.items(), key=lambda x: -x[1])[:40]:
    print('%6.3f%% %10d instr  %-45s %s' % (100.0 * v / tot, ins[k], k[0], k[1]))
