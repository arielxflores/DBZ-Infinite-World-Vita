#!/usr/bin/env python3
"""xjumps.py ELF CSV (build 220): branches and jumps (not calls) from one function of the map into another. The
recompiler makes each such jump a tail call (every live register stored into the CPU state and loaded again), so a
loop whose body a wrong boundary of the map splits pays that on each turn (FUN_001324a0's mesh loop: its tail ended
at 0x13274c, the loop's test lying in "gap_00132750"). Lists the pairs that jump both ways (a loop across the
boundary) and the adjacent ones where the second has no prologue, as candidates to merge."""
import sys, struct, csv, collections
sys.path.insert(0, __import__('os').path.dirname(__file__))
from r5900 import decode
elf, mp = sys.argv[1], sys.argv[2]
data = open(elf, 'rb').read()
def word(a): return struct.unpack_from('<I', data, a - 0x100000 + 0x80)[0]
fns = []
for r in csv.DictReader(open(mp)):
    s, e = int(r['Start'], 16), int(r['End'], 16)
    if e > s: fns.append((s, e, r['Name']))
fns.sort()
starts = [f[0] for f in fns]
import bisect
def owner(a):
    i = bisect.bisect_right(starts, a) - 1
    if i >= 0 and fns[i][0] <= a < fns[i][1]: return i
    return None
out = collections.defaultdict(set)
for i, (s, e, n) in enumerate(fns):
    for pc in range(s, e, 4):
        try: ins = decode(word(pc), pc)
        except Exception: continue
        t = None
        if ins.kind == 'branch': t = ins.branch_target
        elif ins.kind == 'jump' and not ins.link: t = ins.target
        if t is None or s <= t < e: continue
        j = owner(t)
        if j is not None: out[i].add(j)
both, adj = [], []
for i, js in out.items():
    for j in js:
        if i < j and i in out.get(j, ()): both.append((i, j))
        if j == i + 1:
            w = word(fns[j][0]); ins = decode(w, fns[j][0])
            prologue = ins.op == 'addiu' and ins.rt == 29 and ins.rs == 29 and ins.imm < 0
            adj.append((i, j, prologue))
print("loops across a boundary (jumps both ways): %d" % len(both))
for i, j in both[:400]:
    print("  %s %08x-%08x <-> %s %08x-%08x%s" % (fns[i][2], fns[i][0], fns[i][1], fns[j][2], fns[j][0], fns[j][1], "  (adjacent)" if j == i + 1 else ""))
print("jumps into the next function: %d (%d of them into one without a prologue)" % (len(adj), sum(1 for a in adj if not a[2])))
