#!/usr/bin/env python3
# pmonparse.py LOG [parity]: the "pmon draw:" / "pmon gs:" lines (IW_PMON) of a run's fight periods: each event's
# rate and share of the thread's cycles (event 11, the first), with the period's pictures/s and draw ms/picture;
# parity: split by the IW_AB period parity (period k even = the feature on, as abparse.py's parity mode).
import re, sys, statistics as st
NAMES = {0x86: 'DMB stall', 0x11: 'cycles', 0x61: 'dcache stall', 0x80: 'PLD stall', 0x81: 'write stall', 0x03: 'dcache refill',
         0x68: 'instr renamed', 0x67: 'issue empty', 0x66: 'issue no dispatch', 0x74: 'NEON instr', 0x50: 'coh LF miss',
         0x51: 'coh LF hit', 0x8B: 'NEON clock', 0x73: 'FP instr', 0x72: 'LS instr', 0x70: 'main pipe', 0x71: 'second pipe',
         0x04: 'dcache access', 0x01: 'icache miss', 0x60: 'icache stall', 0x65: 'evictions', 0x10: 'mispredict', 0x62: 'main TLB stall', 0x83: 'data TLB stall'}
L = open(sys.argv[1], errors='replace').read().splitlines()
mode = sys.argv[2] if len(sys.argv) > 2 else ''
rows, cur, k = [], None, 0
for l in L:
    if l.startswith('perf:'):
        if cur: rows.append(cur)
        m = re.search(r'([\d.]+) pictures/s', l)
        cur = {'pics': float(m.group(1)), 'k': k}; k += 1
        m = re.search(r'VU1 \d+% \(([\d.]+) ms per picture, [\d.]+ of it GS kicks, (\d+) calls per picture', l)
        if m: cur['vums'] = float(m.group(1)); cur['calls'] = int(m.group(2))
        m = re.search(r'\((\d+) KB queued per picture', l); cur['kb'] = int(m.group(1)) if m else 0
    elif l.startswith('pmon ') and cur is not None:
        m = re.match(r'pmon (\w+): (\d+) reads;(.*?)(\| per cycle|$)', l)
        if not m: continue
        ev = re.findall(r'([0-9a-f]{2}) ([\d.]+) M/s', m.group(3))
        cur[m.group(1)] = [(int(e, 16), float(v)) for e, v in ev]
if cur: rows.append(cur)
fight = [r for r in rows if r.get('calls', 0) > 1500 and r.get('kb', 0) > 150]
print('periods %d, fight %d' % (len(rows), len(fight)))
groups = [('all', fight)]
if mode == 'parity':
    groups = [('on', [r for r in fight if r['k'] % 2 == 0]), ('off', [r for r in fight if r['k'] % 2 == 1])]
for who in ('draw', 'gs'):
    for gname, g in groups:
        g = [r for r in g if who in r]
        if not g: continue
        evs = [e for e, _ in g[0][who]]
        print('%s %s: n=%d pics/s %.2f draw ms/pic %.1f' % (who, gname, len(g), st.mean(r['pics'] for r in g),
              st.mean(r.get('vums', 0) for r in g)))
        for i, e in enumerate(evs):
            v = st.mean(r[who][i][1] for r in g)
            share = st.mean(r[who][i][1] / r[who][0][1] for r in g if r[who][0][1]) if evs[0] == 0x11 else 0
            per_pic = st.mean(r[who][i][1] * 1e6 / r['pics'] for r in g if r['pics'])
            print('   %02x %-18s %9.2f M/s  %6.1f%% of cycles  %12.0f a picture' % (e, NAMES.get(e, '?'), v, 100 * share, per_pic))
