import struct, sys
f = open(sys.argv[1], 'rb').read()
vusz = struct.unpack_from('<I', f, 8)[0]
pos = 16 + 32 + 4 + 4 + 0x100 + vusz
pics = []; cur = []
while pos + 16 <= len(f):
    op, n, ramoff, flags = struct.unpack_from('<IIII', f, pos); pos += 16
    nbytes = n*4 if op == 1 else n*16 if op == 2 else n
    pos += (nbytes + 15) & ~15
    if op == 3:
        pics.append(cur); cur = []; continue
    cur.append((op, ramoff, nbytes))
tot_all = 0; uniq_all = 0; inram_all = 0
for p in pics[:60]:
    lines = {}
    order = []
    tot = 0; inram = 0
    for op, ro, nb in p:
        tot += nb
        if ro == 0xffffffff or ro == 0: continue
        inram += nb
        for l in range(ro >> 5, (ro + nb + 31) >> 5):
            order.append(l)
    # reuse distance in lines (unique lines between uses), sampled
    last = {}
    import bisect
    dists = []
    for i, l in enumerate(order):
        if l in last: dists.append(i - last[l])
        last[l] = i
    uniq = len(last)
    tot_all += tot; uniq_all += uniq * 32; inram_all += inram
    if p is pics[10]:
        dists.sort()
        print('picture 10: %d KB in the runs, %d KB of them in RAM, %d KB unique lines; line reuses %d, median distance %d lines (%d KB)' % (tot >> 10, inram >> 10, uniq * 32 >> 10, len(dists), dists[len(dists)//2] if dists else 0, (dists[len(dists)//2] * 32 >> 10) if dists else 0))
        for q in (0.25, 0.75, 0.9):
            print('  reuse distance %.0f%%: %d KB' % (q*100, dists[int(len(dists)*q)] * 32 >> 10))
print('60 pictures: %.1f MB a picture in the runs, %.1f in RAM, %.2f MB unique a picture' % (tot_all/60/1e6, inram_all/60/1e6, uniq_all/60/1e6))
