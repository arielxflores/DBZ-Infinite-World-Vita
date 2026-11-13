#!/usr/bin/env python3
"""The timeline windows of a log (IW_TRACE_AT, runtime/trace.c): where a picture's time goes.

  timeline.py log.txt [--strip MS] [--from MS]

Per window: the EE's threads, the VIF1 transfers' chain (kick -> the draw thread takes it -> its end -> the game's DMA
handler -> the next kick), the draw thread's waits, and one line per picture. --strip draws MS milliseconds as text,
one column a millisecond (EE: 1 the game's main thread, o another thread, h a handler, . idle; draw: # at work, w
waiting, z asleep; render: L a list being drawn; V the vertical blanks, P a picture begun, p one skipped)."""
import sys, re, collections

Q_KIND = {1: 'vif1', 2: 'gif', 3: 'frame', 4: 'vif1ref', 5: 'gifref', 6: 'dmadone', 7: 'vif1pool'}


def windows(path):
    cur = None
    for line in open(path, errors='replace'):
        m = re.search(r'tr: window (\d+): (\d+) events in (\d+) ms', line)
        if m:
            if cur:
                yield cur
            cur = {'n': int(m.group(1)), 'ms': int(m.group(3)), 'ev': []}
            continue
        if cur is None:
            continue
        i = line.find('tr:')
        if i < 0:
            continue
        tok = line[i + 3:].split()
        if tok and tok[0] == 'window':
            continue
        for k in range(0, len(tok) - 2, 3):
            try:
                t = int(tok[k]); ty = tok[k + 1][0]; a = int(tok[k + 1][1:]); b = int(tok[k + 2])
            except ValueError:
                continue
            cur['ev'].append((t, ty, a, b))
    if cur:
        yield cur


def analyse(w, strip_ms=0, strip_from=0):
    ev = sorted(w['ev'])
    if not ev:
        print('window %d: no events' % w['n']); return
    T = w['ms'] * 1000
    # the EE: who has it
    ee = []   # (t0, t1, who) who: thread id, 0 idle
    cur, t0 = None, 0
    for t, ty, a, b in ev:
        if ty == 'W':
            if cur is not None:
                ee.append((t0, t, cur))
            cur, t0 = a, t
        elif ty == 'I':
            if cur is not None:
                ee.append((t0, t, cur))
            cur, t0 = 0, t
    if cur is not None:
        ee.append((t0, T, cur))
    run = collections.Counter()
    for a0, a1, who in ee:
        run[who] += a1 - a0
    # the draw thread: at work from an entry taken till it waits ('w') or sleeps ('S')
    draw = []   # (t0, t1, state) state: '#', 'w', 'z'
    st, t0 = '#', 0
    for t, ty, a, b in ev:
        ns = None
        if ty == 'r':
            ns = '#'
        elif ty == 'w':
            ns = 'w'
        elif ty == 'S':
            ns = 'z'
        elif ty == 'A':
            ns = 'w'
        if ns is not None and ns != st:
            draw.append((t0, t, st)); st, t0 = ns, t
    draw.append((t0, T, st))
    dstate = collections.Counter()
    for a0, a1, s in draw:
        dstate[s] += a1 - a0
    # the VIF1 chain
    kicks = [(t, b) for t, ty, a, b in ev if ty == 'E' and a == 1]
    lat = collections.defaultdict(list)
    last_D = last_H = None
    pend_E = None
    for t, ty, a, b in ev:
        if ty == 'E' and a == 1 and b > 0:
            if last_H is not None:
                lat['handler->kick end'].append(t - last_H); last_H = None
            pend_E = t
        elif ty == 'r' and a in (1, 4) and pend_E is not None:
            lat['kick end->draw takes it'].append(t - pend_E); pend_E = None
        elif ty == 'D' and a == 1:
            last_D = t
        elif ty == 'H' and a == 1 and last_D is not None:
            lat['draw ends it->handler'].append(t - last_D); last_D = None; last_H = t
    pics = [(t, a, b) for t, ty, a, b in ev if ty == 'P']
    vbl = [t for t, ty, a, b in ev if ty == 'V']
    lists = [(t, a) for t, ty, a, b in ev if ty == 'L']
    nref = sum(1 for t, b in kicks if b > 0)
    print('== window %d: %d ms, %d events | %d vertical blanks, %d pictures (%d to skip), %d render lists' % (
        w['n'], w['ms'], len(ev), len(vbl), len(pics), sum(1 for p in pics if p[1]), len(lists)))
    print('EE: ' + ', '.join('%s %.1f ms' % ('idle' if k == 0 else 'thread %d' % k, v / 1000) for k, v in sorted(run.items())))
    print('draw thread: at work %.1f ms, waiting (spinning) %.1f ms, asleep %.1f ms' % (dstate['#'] / 1000, dstate['w'] / 1000, dstate['z'] / 1000))
    print('VIF1 transfers: %d ended on the game side (%d by reference: the draw thread ends them), %.0f a picture' % (
        len(kicks), nref, len(kicks) / max(1, len(pics))))
    for k, v in lat.items():
        v.sort()
        print('  %-24s n %5d  mean %6.1f us  median %6.1f  90%% %6.1f  sum %6.1f ms' % (
            k, len(v), sum(v) / len(v), v[len(v) // 2], v[int(len(v) * .9)], sum(v) / 1000))
    # handlers
    hs = collections.Counter((a) for t, ty, a, b in ev if ty == 'H')
    print('DMAC handlers by channel: ' + ', '.join('%d: %d' % kv for kv in sorted(hs.items())))
    # per picture
    print('pictures: start(ms) skip | game thread ran ms | draw at work / waiting / asleep ms | ch1 transfers | first kick, last end of ch1 (ms after start)')
    bounds = [p[0] for p in pics] + [T]
    for i, (t, sk, waited) in enumerate(pics):
        t1 = bounds[i + 1]
        g = sum(max(0, min(a1, t1) - max(a0, t)) for a0, a1, who in ee if who == 1)
        ds = collections.Counter()
        for a0, a1, s in draw:
            ds[s] += max(0, min(a1, t1) - max(a0, t))
        ks = [k for k in kicks if t <= k[0] < t1]
        Ds = [e[0] for e in ev if e[1] == 'D' and e[2] == 1 and t <= e[0] < t1]
        print('  %8.1f %s | %5.1f | %5.1f / %5.1f / %5.1f | %3d | %s %s  (waited %.1f ms)' % (
            t / 1000, 'skip' if sk else 'draw', g / 1000, ds['#'] / 1000, ds['w'] / 1000, ds['z'] / 1000, len(ks),
            '%.1f' % ((ks[0][0] - t) / 1000) if ks else '-', '%.1f' % ((Ds[-1] - t) / 1000) if Ds else '-', waited / 1000))
    if strip_ms:
        a = strip_from * 1000
        rows = {}
        for row in ('EE', 'draw', 'render', 'marks'):
            s = []
            for ms in range(strip_ms):
                c0, c1 = a + ms * 1000, a + ms * 1000 + 1000
                if row == 'EE':
                    best = collections.Counter()
                    for x0, x1, who in ee:
                        o = min(x1, c1) - max(x0, c0)
                        if o > 0: best[who] += o
                    hh = any(e[1] in 'Hh' and c0 <= e[0] < c1 for e in ev)
                    w_ = best.most_common(1)[0][0] if best else 0
                    s.append('h' if hh and w_ == 0 else '1' if w_ == 1 else 'o' if w_ else '.')
                elif row == 'draw':
                    best = collections.Counter()
                    for x0, x1, st in draw:
                        o = min(x1, c1) - max(x0, c0)
                        if o > 0: best[st] += o
                    s.append(best.most_common(1)[0][0] if best else ' ')
                elif row == 'render':
                    on = False
                    for t, ty, a_, b in ev:
                        if t >= c1: break
                        if ty == 'L': on = True
                        elif ty == 'l': on = False
                    s.append('L' if on else '.')
                else:
                    m = ' '
                    for t, ty, a_, b in ev:
                        if c0 <= t < c1:
                            if ty == 'V': m = 'V'
                            elif ty == 'P': m = 'p' if a_ else 'P'
                            elif ty == 'F' and m == ' ': m = 'F'
                    s.append(m)
            rows[row] = ''.join(s)
        for k in range(0, strip_ms, 100):
            for row in ('marks', 'EE', 'draw', 'render'):
                print('  %-6s %6d %s' % (row, strip_from + k, rows[row][k:k + 100]))
            print()


def main():
    args = sys.argv[1:]
    strip = 0; frm = 0
    if '--strip' in args:
        i = args.index('--strip'); strip = int(args[i + 1]); del args[i:i + 2]
    if '--from' in args:
        i = args.index('--from'); frm = int(args[i + 1]); del args[i:i + 2]
    for w in windows(args[0]):
        analyse(w, strip, frm)


if __name__ == '__main__':
    main()
