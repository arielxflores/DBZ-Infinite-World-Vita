#!/usr/bin/env python3
"""Mix instrumented profiles (llvm-profdata --text) for the Vita build.

pgomix.py stats  HOST.txt VITA.txt
pgomix.py mix    HOST.txt VITA.txt OUT.txt [--drop REGEX] [--weight W]

HOST.txt: the PC build's profile (x86: the same C, but every function whose code differs on the Vita has another
hash there). VITA.txt: a profile of the Vita build itself (Vita3K or the Vita). The mix keeps only the PC's records
whose name and hash the Vita build has (the rest would only raise the profile summary's hot threshold), takes the
Vita's records with --drop (the timing loops: their counts say how long a thread waited, not how the code runs)
zeroed, scales the Vita's counts by W (default: the PC's total over the Vita's, on the records both have), and sums.
"""
import re, sys

def load(path):
    recs, order = {}, []
    with open(path) as f:
        lines = [l.rstrip('\n') for l in f]
    i, hdr = 0, []
    while i < len(lines) and (lines[i].startswith(':') or not lines[i]):
        hdr.append(lines[i]); i += 1
    while i < len(lines):
        if not lines[i]:
            i += 1; continue
        name = lines[i]; assert lines[i+1] == '# Func Hash:', (path, i, lines[i+1])
        h = lines[i+2]; assert lines[i+3] == '# Num Counters:'
        n = int(lines[i+4]); assert lines[i+5] == '# Counter Values:'
        vals = [int(x) for x in lines[i+6:i+6+n]]
        i += 6 + n
        extra = []
        while i < len(lines) and lines[i]:
            extra.append(lines[i]); i += 1
        key = (name, h)
        recs[key] = (vals, extra); order.append(key)
    return hdr, recs, order

def tot(v): return sum(v)

def main():
    mode = sys.argv[1]
    hh, host, horder = load(sys.argv[2])
    vh, vita, vorder = load(sys.argv[3])
    drop, weight = None, None
    a = sys.argv[4:]
    out = a.pop(0) if mode == 'mix' else None
    while a:
        k = a.pop(0)
        if k == '--drop': drop = re.compile(a.pop(0))
        elif k == '--weight': weight = float(a.pop(0))
    vnames = {n for n, _ in vita}
    common = [k for k in host if k in vita]
    honly = [k for k in host if k not in vita]
    hmis = [k for k in honly if k[0] in vnames]
    vonly = [k for k in vita if k not in host]
    ht = sum(tot(host[k][0]) for k in host)
    hc = sum(tot(host[k][0]) for k in common)
    vt = sum(tot(vita[k][0]) for k in vita)
    dropped = [k for k in vita if drop and drop.search(k[0])]
    vd = sum(tot(vita[k][0]) for k in dropped)
    vc = sum(tot(vita[k][0]) for k in common if k not in dropped)
    print(f"PC: {len(host)} records, total {ht:.3e}; {len(common)} with the Vita's name and hash ({hc/ht*100:.1f}% of"
          f" the counts), {len(hmis)} with its name but another hash ({sum(tot(host[k][0]) for k in hmis)/ht*100:.1f}%),"
          f" {len(honly)-len(hmis)} not in the Vita build", file=sys.stderr)
    print(f"Vita: {len(vita)} records, total {vt:.3e}; {len(vonly)} not in the PC's ({sum(tot(vita[k][0]) for k in vonly)/vt*100:.1f}%"
          f" of the counts); dropped {len(dropped)} ({vd/vt*100:.1f}%)", file=sys.stderr)
    if weight is None:
        weight = hc / vc if vc else 1.0
    print(f"weight {weight:.1f}", file=sys.stderr)
    if mode != 'mix':
        return
    with open(out, 'w') as f:
        for l in vh: f.write(l + '\n')
        for k in vorder:
            vals, extra = vita[k]
            v = [0] * len(vals) if k in dropped else [int(round(x * weight)) for x in vals]
            if k in host and len(host[k][0]) == len(v):
                v = [x + y for x, y in zip(v, host[k][0])]
            f.write(f"{k[0]}\n# Func Hash:\n{k[1]}\n# Num Counters:\n{len(v)}\n# Counter Values:\n")
            f.write(''.join(f"{x}\n" for x in v))
            for l in extra: f.write(l + '\n')
            f.write('\n')

main()
