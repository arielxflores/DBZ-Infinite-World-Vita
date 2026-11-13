#!/usr/bin/env python3
"""Map addresses of the PAL executable (SLES_553.47) to the USA one (SLUS_218.42): the code is the same
program with things shifted, so instructions are compared with their address fields masked, unique
16-instruction windows become anchors, and the anchors' longest increasing chain gives the shift of each
region.   align.py <pal elf> <usa elf> <out.map>   (lines: pal_addr usa_addr, one per anchor run)"""
import struct, sys, bisect

TEXT = 0x100000

def load(p):
    b = open(p, 'rb').read()
    phoff, = struct.unpack_from('<I', b, 28)
    t, off, va, pa, fs, ms, fl, al = struct.unpack_from('<8I', b, phoff)
    return b[off:off + fs], va

def key(w):
    op = w >> 26
    if op in (2, 3):                 # j, jal: target differs
        return op << 26
    if op == 0:                      # SPECIAL: register forms, keep
        return w
    if op in (1, 4, 5, 6, 7, 20, 21, 22, 23):   # branches: relative, keep
        return w
    if op == 15:                     # lui: the high half of an address, mask
        return w & 0xFFFF0000
    if op in (8, 9, 10, 11, 12, 13, 14, 24, 25) or 32 <= op <= 63 or op in (26, 27, 30, 31):
        rs = (w >> 21) & 31
        if rs == 29:                 # sp-relative: keep
            return w
        return w & 0xFFFF0000        # an address's low half, or a constant: mask
    return w

def words(data):
    n = len(data) // 4
    return list(struct.unpack_from('<%dI' % n, data))

def main():
    pdata, pva = load(sys.argv[1])
    udata, uva = load(sys.argv[2])
    pw, uw = words(pdata), words(udata)
    pk = [key(w) for w in pw]
    uk = [key(w) for w in uw]
    K = 16
    def grams(k):
        d = {}
        for i in range(0, len(k) - K):
            g = hash(tuple(k[i:i + K]))
            d[g] = -1 if g in d else i
        return d
    gp, gu = grams(pk), grams(uk)
    pairs = sorted((i, gu[g]) for g, i in gp.items() if i >= 0 and gu.get(g, -1) >= 0)
    # longest increasing chain in the usa index (patience sorting)
    tails, tidx, prev = [], [], [None] * len(pairs)
    for n, (i, j) in enumerate(pairs):
        k = bisect.bisect_left(tails, j)
        if k == len(tails):
            tails.append(j); tidx.append(n)
        else:
            tails[k] = j; tidx[k] = n
        prev[n] = tidx[k - 1] if k else None
    chain = []
    n = tidx[-1]
    while n is not None:
        chain.append(pairs[n]); n = prev[n]
    chain.reverse()
    # runs of constant shift
    runs = []
    for i, j in chain:
        d = j - i
        if runs and runs[-1][2] == d:
            runs[-1][1] = i
        else:
            runs.append([i, i, d])
    with open(sys.argv[3], 'w') as f:
        for a, b, d in runs:
            f.write('%08x %08x %d\n' % (pva + a * 4, pva + b * 4 + K * 4, d * 4))
    covered = sum(b - a + K for a, b, d in runs)
    print('%d anchors, %d runs, %.1f%% of %d PAL words covered' % (len(chain), len(runs), 100.0 * covered / len(pw), len(pw)))
    for a, b, d in runs[:10]:
        print('  %08x-%08x shift %+x' % (pva + a * 4, pva + b * 4, d * 4))

main()
