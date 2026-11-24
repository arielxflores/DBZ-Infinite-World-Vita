#!/usr/bin/env python3
"""ctree.py LOG [D|U] [maxdepth]: the call tree IW_CALLTRACE logged (calltrace.c), with the functions' names from
gen-usa's comments. Columns: ms a step (inclusive), calls a step."""
import re, glob, sys
names = {}
for f in glob.glob('/root/iwport/gen-usa/code_*.c'):
    for m in re.finditer(r'/\* (\S+)\s+([0-9a-f]{8})-[0-9a-f]{8} \*/\nvoid F_([0-9a-f]{8})\(', open(f).read()):
        names[int(m.group(3), 16)] = m.group(1)
tag = sys.argv[2] if len(sys.argv) > 2 else 'D'
maxd = int(sys.argv[3]) if len(sys.argv) > 3 else 99
for line in open(sys.argv[1], errors='replace'):
    m = re.match(r'ct: (\w) (\d+) ([0-9a-f]+) ([\d.]+) ([\d.]+)', line)
    if not m or m.group(1) != tag: continue
    d = int(m.group(2))
    if d > maxd: continue
    a = int(m.group(3), 16)
    print(f"{'  ' * (d - 1)}{float(m.group(4)):7.3f} ms {float(m.group(5)):8.1f}x  {a:06x} {names.get(a, '?')}")
