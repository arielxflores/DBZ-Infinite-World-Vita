#!/usr/bin/env python3
# fightstat.py LOG...: each run's fight periods (more than 2300 batches a picture in the lists): pictures a second,
# draw ms a picture, the threads' busy %, as median and mean, for comparing runs.
import re, sys, statistics as st
for path in sys.argv[1:]:
    rows = []
    for l in open(path, errors='replace'):
        m = re.search(r'([\d.]+) pictures/s.*?(\d+) in the lists\), VU1 \d+% \(([\d.]+) ms per picture.*?draw thread busy (\d+)%.*?gs thread busy (\d+)%.*?render thread busy (\d+)%', l)
        if m and int(m.group(2)) > 2300:
            rows.append(tuple(float(x) for x in m.groups()))
    if not rows:
        print(path, 'no fight periods'); continue
    out = ['%s: n=%d' % (path.split('/')[-1], len(rows))]
    for i, n in enumerate(['pics/s', 'batches', 'draw ms/pic', 'draw%', 'gs%', 'render%']):
        out.append('%s %.1f/%.1f' % (n, st.median(r[i] for r in rows), st.mean(r[i] for r in rows)))
    print('  '.join(out))
