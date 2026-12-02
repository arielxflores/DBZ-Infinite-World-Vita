#!/usr/bin/env python3
"""mkorder.py BIN OUT ADDRS[:WEIGHT] ... (build 223): a symbol ordering file for lld (--symbol-ordering-file) from
the ARM model's per-instruction counts (armbench.sh / armgame.sh ADDRS=1: addrs-TAG.txt, "addr execs l1d l1i l2 unc"),
the functions of BIN most executed first: the hot code of each thread together, so that it takes fewer of the L1
instruction cache's lines and sets (the draw thread's model touched 178 KB of code a picture, 90% of its instructions
in 37 KB, against a 32 KB cache: 37-55 K misses a picture, with the layout changing from build to build).
Each profile's functions in its own block, in the order given (the first thread's first), heaviest first; a function
already placed by an earlier profile stays there. Names as BIN has them (ThinLTO's local names carry .llvm.<hash>
suffixes: make the file from a profile of the same objects, or let mkorder match by the name before the suffix,
--base, for a link of other objects)."""
import bisect, subprocess, sys
NM = '/root/llvm21/LLVM-21.1.8-Linux-X64/bin/llvm-nm'
args = sys.argv[1:]
base_only = '--base' in args
args = [a for a in args if a != '--base']
binp, outp = args[0], args[1]
syms = []
for line in subprocess.run([NM, '-S', '--defined-only', binp], capture_output=True, text=True).stdout.splitlines():
    p = line.split()
    if len(p) == 4 and p[2] in 'tTwW':
        syms.append((int(p[0], 16) & ~1, int(p[1], 16), p[3]))
syms.sort()
starts = [s[0] for s in syms]
order, seen = [], set()
for spec in args[2:]:
    path, _, w = spec.partition(':')
    w = float(w or 1)
    cnt = {}
    for line in open(path):
        p = line.split()
        if len(p) < 2:
            continue
        a, e = int(p[0], 16) & ~1, int(p[1])
        i = bisect.bisect_right(starts, a) - 1
        if i < 0 or a >= syms[i][0] + max(syms[i][1], 2):
            continue
        cnt[syms[i][2]] = cnt.get(syms[i][2], 0) + e * w
    tot = sum(cnt.values()) or 1
    acc = 0
    for name, c in sorted(cnt.items(), key=lambda x: -x[1]):
        acc += c
        if name not in seen:
            seen.add(name)
            order.append(name.split('.llvm.')[0] if base_only else name)
        if acc >= 0.999 * tot:
            break
open(outp, 'w').write('\n'.join(order) + '\n')
print('%s: %d functions' % (outp, len(order)))
