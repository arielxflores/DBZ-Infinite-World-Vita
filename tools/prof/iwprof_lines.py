#!/usr/bin/env python3
"""iwprof_lines.py CAPTURE.p2pf ELF-with-g THREAD [TOP] (build 230): a psp2prof capture's samples of one thread mapped to
source lines through an ELF built with -g whose .text is byte for byte the profiled build's (make the profiled build's
runtime objects again with VITA_EXTRA+=-g in a copy of its build folder and relink: the code does not change). Prints
the thread's samples by the innermost inlined function, by its source line, and by the outermost function of the
port's own code. llvm-symbolizer --inlining."""
import sys, os, collections, bisect, subprocess
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import iwprof_report as R
cap_p, elf, thread = sys.argv[1], sys.argv[2], sys.argv[3]
top = int(sys.argv[4]) if len(sys.argv) > 4 else 40
cap = R.read_p2pf(cap_p)
linked = R.elf_text_vaddr(elf)
app = {}
for pid, mods in cap['modules'].items():
    ex = [(v, n, name) for v, n, p, name in mods if p & 1 and n and not name.startswith('Sce') and pid != R.KERNEL_PID]
    if ex: app[pid] = max(ex, key=lambda m: m[1])
pcs = collections.Counter(); tot = 0
for when, pc, thid, pid, cpu, svc, upc, ulr in cap['samples']:
    if pc == 0xFFFFFFFF: continue
    if cap['threads'].get(thid, (0, '?'))[1] != thread: continue
    tot += 1
    if pid in app:
        v, n, _ = app[pid]
        if v <= pc < v + n:
            pcs[(pc - v + linked) & ~1] += 1
addrs = sorted(pcs)
out = subprocess.run(['llvm-symbolizer', '--inlining', '--functions=linkage', '-e', elf] + ['0x%x' % (a | 1) for a in addrs],
                     capture_output=True, text=True).stdout.strip().split('\n\n')
byfn, byline, byouter = collections.Counter(), collections.Counter(), collections.Counter()
for a, blk in zip(addrs, out):
    l = [x for x in blk.split('\n') if x.strip()]
    frames = [(l[i], l[i + 1]) for i in range(0, len(l) - 1, 2)]
    if not frames: continue
    n = pcs[a]
    inner_fn, inner_ln = frames[0]
    byfn[inner_fn] += n
    byline[inner_ln.replace('/root/iwport/', '') + '  ' + inner_fn] += n
    byouter[frames[-1][0]] += n
port = sum(pcs.values())
print('%s: %d samples of thread %s, %d in the port\'s code' % (os.path.basename(cap_p), tot, thread, port))
for title, c in (('by the innermost function', byfn), ('by the line', byline), ('by the outermost function', byouter)):
    print('-- ' + title)
    for k, n in c.most_common(top):
        print('%6.2f%%  %s' % (100.0 * n / tot, k))
