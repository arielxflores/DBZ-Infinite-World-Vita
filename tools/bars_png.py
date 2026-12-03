#!/usr/bin/env python3
"""Writes runtime/bars_png.h: the side border's two pictures (assets/bars/trim.png and fill.png, z3xox's gold border
from the PC Tenkaichi3Decomp) as bytes, so the program carries them and nothing ships beside it.
    python3 tools/bars_png.py"""
import os
root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
out = ['/* written by tools/bars_png.py from assets/bars (art by z3xox, Tenkaichi3Decomp): do not edit */']
for name, var in (('trim.png', 'k_bars_trim_png'), ('fill.png', 'k_bars_fill_png')):
    data = open(os.path.join(root, 'assets', 'bars', name), 'rb').read()
    out.append('static const unsigned char %s[%d] = {' % (var, len(data)))
    for i in range(0, len(data), 24):
        out.append('    ' + ','.join('%d' % b for b in data[i:i + 24]) + ',')
    out.append('};')
open(os.path.join(root, 'runtime', 'bars_png.h'), 'w').write('\n'.join(out) + '\n')
