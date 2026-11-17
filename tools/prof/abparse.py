import re, sys, statistics as st
# usage: abparse.py log [mode]   mode: strip (classify by strip count), parity (alternate, first vu1 period on)
L = open(sys.argv[1], errors='replace').read().splitlines()
mode = sys.argv[2] if len(sys.argv) > 2 else 'strip'
rows = []; cur = {}; k = 0
for l in L:
    if l.startswith('perf:'):
        m = re.search(r'([\d.]+) pictures/s', l); cur = {'pics': float(m.group(1))}
        m = re.search(r'\((\d+) KB queued per picture', l); cur['kb'] = int(m.group(1)) if m else 0
        m = re.search(r'VU1 \d+% \(([\d.]+) ms per picture, [\d.]+ of it GS kicks, (\d+) calls per picture', l)
        if m: cur['vums'] = float(m.group(1)); cur['calls'] = int(m.group(2))
    elif l.startswith('vu1:') and cur:
        m = re.search(r'([\d]+)/s of them in runs of strips', l); cur['strip'] = int(m.group(1)) if m else -1
        m = re.search(r'homogeneous fast path on: (\d+) batches/s, (\d+)/s of them on the worker', l)
        if m: cur['hfp'] = int(m.group(1)); cur['wk'] = int(m.group(2))
        cur['wkoff'] = '(off this period)' in l
        cur['k'] = k; k += 1
    elif l.startswith('cpu:') and cur and 'k' in cur:
        m = re.search(r'draw (\d+)%', l); cur['draw'] = int(m.group(1))
        m = re.search(r'game (\d+)%', l); cur['game'] = int(m.group(1))
        m = re.search(r'render (\d+)%', l); cur['render'] = int(m.group(1))
        m = re.search(r'gs (\d+)%', l); cur['gs'] = int(m.group(1))
        rows.append(cur); cur = {}
fight = [r for r in rows if r.get('calls', 0) > 1500 and r.get('kb', 0) > 150]
def cls(r):
    if mode == 'strip': return 'on' if r.get('strip', 0) > 1000 else 'off'
    if mode == 'wk': return 'off' if r.get('wkoff') else 'on'
    return 'on' if r['k'] % 2 == 0 else 'off'
for c in ('on', 'off'):
    g = [r for r in fight if cls(r) == c]
    if not g: print(c, 'none'); continue
    f = lambda key: st.mean(r[key] for r in g)
    # draw ms per KB: VU1 ms per picture / KB per picture
    eff = st.mean(r['vums'] / r['kb'] for r in g)
    print('%-3s n=%2d  pics/s %.1f  VU1 ms/pic %.1f  KB/pic %.0f  calls/pic %.0f  VU1 ms per 100 KB %.2f  draw %.0f%% game %.0f%% gs %.0f%% render %.0f%%' %
          (c, len(g), f('pics'), f('vums'), f('kb'), f('calls'), 100 * eff, f('draw'), f('game'), f('gs'), f('render')))
