#!/usr/bin/env python3
"""gridblink.py LOG [T] [T2]: the flickering cells of IW_SCREEN_GRID's pictures (plat_vita.c / plat_host.c).

Each logged picture is a 32 x 18 grid of the screen's brightness (cells of 30 x 30 pixels). A cell blinks in a
picture when it differs from the picture before by more than T and from the one after by more than T, while the
pictures before and after are within T2 of each other (scrolling and animation change a cell steadily; a flicker
comes back). Prints the blinks per window of consecutive pictures and a map of how often each cell blinked
(. none, 1-9, # ten or more), the screen's top row first. Build 195d's grid lines also carry the draw thread's notes
for each picture (l lists, s target scenes, z the frame 070's scenes with depth loaded, f open scenes ended for the
arena, n draws left out as changing nothing, c depth clears, t the step when shown): with IW_NOTES=1 (or a fourth
argument, a row 0-17) the pictures whose cells in the bottom rows (or that row) blinked are listed with their
neighbours' notes, to compare."""
import re
import sys


NOTES = {}


def frames(path):
    part = {}
    out = []
    for line in open(path, errors='replace'):
        m = re.search(r'grid (\d+) (\d+) ([ab]) ([0-9a-f]{576})( l\S.*)?', line)
        if not m:
            continue
        key = (int(m.group(1)), int(m.group(2)))
        part.setdefault(key, {})[m.group(3)] = m.group(4)
        if m.group(5):
            NOTES[key] = m.group(5).strip()
        if len(part[key]) == 2:
            h = part.pop(key)
            s = h['a'] + h['b']
            out.append((key[0], key[1], [int(s[i:i + 2], 16) for i in range(0, len(s), 2)]))
    return out


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 1
    T = int(sys.argv[2]) if len(sys.argv) > 2 else 12
    T2 = int(sys.argv[3]) if len(sys.argv) > 3 else 4
    import os
    row = int(sys.argv[4]) if len(sys.argv) > 4 else (17 if os.environ.get('IW_NOTES') else -1)
    fr = frames(sys.argv[1])
    if len(fr) < 3:
        print('fewer than three pictures logged (%d)' % len(fr))
        return 1
    # windows: a jump in the step of more than 120 starts another
    wins, cur = [], [fr[0]]
    for f in fr[1:]:
        if f[1] - cur[-1][1] > 120:
            wins.append(cur)
            cur = []
        cur.append(f)
    wins.append(cur)
    count = [0] * 576
    for w in wins:
        n = 0
        cw = [0] * 576
        for i in range(1, len(w) - 1):
            a, b, c = w[i - 1][2], w[i][2], w[i + 1][2]
            for k in range(576):
                if abs(b[k] - a[k]) > T and abs(c[k] - b[k]) > T and abs(c[k] - a[k]) <= T2:
                    count[k] += 1
                    cw[k] += 1
                    n += 1
            if row >= 0 and any(abs(b[k] - a[k]) > T and abs(c[k] - b[k]) > T and abs(c[k] - a[k]) <= T2
                                for k in range(row * 32, row * 32 + 32)):
                key = lambda f: (f[0], f[1])
                print('  blink in row %d: picture %d step %d [%s]; before [%s]; after [%s]' % (
                    row, w[i][0], w[i][1], NOTES.get(key(w[i]), ''), NOTES.get(key(w[i - 1]), ''), NOTES.get(key(w[i + 1]), '')))
        steps = w[-1][1] - w[0][1]
        print('window: %d pictures, steps %d-%d (%.1f a second at 60 steps), %d cell blinks'
              % (len(w), w[0][1], w[-1][1], 60.0 * len(w) / max(steps, 1), n))
        if len(wins) > 1 and n:   # (build 194: each window's own map too)
            for y in range(18):
                line = ''.join('.' if cw[y * 32 + x] == 0 else ('#' if cw[y * 32 + x] >= 10 else str(cw[y * 32 + x])) for x in range(32))
                if line.strip('.'):
                    print('    y %3d-%3d  %s' % (y * 30, y * 30 + 29, line))
    print('cells that blinked (32 x 18, 30 x 30 pixels each; top row first):')
    for y in range(18):
        print('  ' + ''.join('.' if count[y * 32 + x] == 0 else ('#' if count[y * 32 + x] >= 10 else str(count[y * 32 + x]))
                             for x in range(32)))
    top = sorted(range(576), key=lambda k: -count[k])[:8]
    print('most: ' + ', '.join('x %d-%d y %d-%d: %d' % (k % 32 * 30, k % 32 * 30 + 29, k // 32 * 30, k // 32 * 30 + 29, count[k])
                               for k in top if count[k]))
    return 0


if __name__ == '__main__':
    sys.exit(main())
