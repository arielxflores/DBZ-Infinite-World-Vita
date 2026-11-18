#!/usr/bin/env python3
# abqueue.py LOG [gs|draw]: a run with IW_GQ_AB=1 / IW_DQ_AB=1 (the queue's two sizes by turns, a perf period each):
# its fight periods grouped by the size the vu1 line gives ("GS queue N KB", "draw queue N KB"): pictures a second,
# draw ms a picture, waits for the GS thread.
import re, sys, statistics as st
path = sys.argv[1]; which = sys.argv[2] if len(sys.argv) > 2 else 'gs'
key = 'GS queue' if which == 'gs' else 'draw queue'
rows, cur = [], None
for l in open(path, errors='replace'):
    if l.startswith('perf:'):
        if cur and 'kb' in cur: rows.append(cur)
        m = re.search(r'([\d.]+) pictures/s.*?(\d+) in the lists\), VU1 \d+% \(([\d.]+) ms per picture', l)
        cur = {'pics': float(m.group(1)), 'batches': int(m.group(2)), 'ms': float(m.group(3))} if m else None
    elif cur is not None and l.startswith('vu1:'):
        m = re.search(key + r' (\d+) KB', l)
        if m: cur['kb'] = int(m.group(1))
    elif cur is not None and l.startswith('waits:'):
        m = re.search(r'draw thread waiting for the GS thread ([\d.]+) ms/s', l)
        if m: cur['wgs'] = float(m.group(1))
if cur and 'kb' in cur: rows.append(cur)
fight = [r for r in rows if r['batches'] > 2300]
for kb in sorted(set(r['kb'] for r in fight)):
    g = [r for r in fight if r['kb'] == kb]
    print('%s %4d KB: n=%2d  pics/s %.2f (median %.2f)  draw ms/pic %.1f  waiting for the GS thread %.0f ms/s' % (
        key, kb, len(g), st.mean(r['pics'] for r in g), st.median(r['pics'] for r in g), st.mean(r['ms'] for r in g),
        st.mean(r.get('wgs', 0) for r in g)))
