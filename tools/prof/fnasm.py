#!/usr/bin/env python3
"""fnasm.py BIN ADDRS FN [N]: the instructions whose innermost inlined frame is FN, with execs, misses and cost,
the top N by cost, with their disassembly and source line."""
import subprocess, sys, collections
binp, addrs, fn = sys.argv[1], sys.argv[2], sys.argv[3]
N = int(sys.argv[4]) if len(sys.argv) > 4 else 40
rows = []
for l in open(addrs):
    p = l.split()
    if len(p) >= 5:
        rows.append((int(p[0], 16), int(p[1]), int(p[2]), int(p[3]), int(p[4]), int(p[5]) if len(p) > 5 else 0))
inp = ''.join('0x%x\n' % r[0] for r in rows)
out = subprocess.run(['/usr/bin/llvm-symbolizer-18', '--obj=' + binp, '--inlining', '--functions=short'], input=inp, capture_output=True, text=True).stdout
blocks = out.strip('\n').split('\n\n')
sel = []
tot = 0
for r, b in zip(rows, blocks):
    ls = [x for x in b.split('\n') if x and not x.startswith('0x')]
    if not ls: continue
    a, e, d, i, l2, uc = r
    cost = e + 20 * (d + i - l2) + 120 * l2 + uc
    tot += cost
    if ls[0] == fn:
        loc = ':'.join(ls[1].split('/')[-1].split(':')[:2])
        outer = ls[2] if len(ls) > 2 else ''
        sel.append((cost, a, e, d, i, l2, loc, outer))
s = sum(x[0] for x in sel)
print('%s: %.2f%% of %.1f M cycles, %d instructions' % (fn, 100.0 * s / tot, tot / 1e6, len(sel)))
dis = {}
lo, hi = min(x[1] for x in sel), max(x[1] for x in sel)
o = subprocess.run(['llvm-objdump-18', '-d', '--no-show-raw-insn', '--start-address=0x%x' % lo, '--stop-address=0x%x' % (hi + 4), binp], capture_output=True, text=True).stdout
for l in o.split('\n'):
    l = l.strip()
    if ':' in l and l.split(':')[0].strip().isalnum():
        try: dis[int(l.split(':')[0], 16)] = l.split(':', 1)[1].strip()
        except ValueError: pass
mode = sys.argv[5] if len(sys.argv) > 5 else 'cost'
lst = sorted(sel, reverse=True)[:N] if mode == 'cost' else sorted(sel, key=lambda x: x[1])
for c, a, e, d, i, l2, loc, outer in lst:
    print('%6.3f%% %9d ex %6d d %5d i %5d l2  %08x %-40s %-18s %s' % (100.0 * c / tot, e, d, i, l2, a, dis.get(a, '?')[:40], loc, outer))
