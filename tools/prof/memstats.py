#!/usr/bin/env python3
"""IW_MEMSTATS=1's log lines (plat_vita.c) with the call sites named: memcpy / memset / memmove by caller.

    tools/prof/memstats.py log-N.txt iw-vita-N.elf [--from LINE] [--to LINE]

Each "memstats:" line gives main's address on the Vita and, per site, c/s/o (copy, set, move), the return
address, KB and calls (and how many of those were 64 bytes or fewer); the ELF's address of a site is its address
minus main's there plus main's in the ELF. Sums every report between --from and --to (log line numbers)."""
import argparse, bisect, collections, re, subprocess, os

NM = os.path.join(os.environ.get('VITASDK', '/root/vita/sdk'), 'bin', 'arm-vita-eabi-nm')
ap = argparse.ArgumentParser()
ap.add_argument('log'); ap.add_argument('elf')
ap.add_argument('--from', dest='a', type=int, default=0); ap.add_argument('--to', dest='b', type=int, default=10**9)
args = ap.parse_args()
out = subprocess.run([NM, '--defined-only', '-n', args.elf], capture_output=True, text=True).stdout
addrs, names = [], []
main_elf = None
for l in out.splitlines():
    p = l.split(' ', 2)
    if len(p) == 3 and p[1] in 'tTwW' and not p[2].startswith('$'):
        addrs.append(int(p[0], 16) & ~1); names.append(p[2])
        if p[2] == 'main': main_elf = int(p[0], 16) & ~1
def name(a):
    i = bisect.bisect_right(addrs, a) - 1
    return f'{names[i]}+{a - addrs[i]:#x}' if i >= 0 else hex(a)
by_bytes = collections.Counter(); by_calls = collections.Counter(); small = collections.Counter(); reports = 0
seen_sites = {}
for n, l in enumerate(open(args.log, errors='replace'), 1):
    if not (args.a <= n <= args.b) or not l.startswith('memstats: main'):
        continue
    reports += 1
    m = re.match(r'memstats: main ([0-9a-f]+)', l)
    base = int(m.group(1), 16) & ~1
    for kind, ra, kb, calls, sm in re.findall(r' ([cso])([0-9a-f]{8}) (\d+)K/(\d+)\((\d+)\)', l):
        a = (int(ra, 16) & ~1) - base + main_elf - 2
        key = (kind, name(a))
        by_bytes[key] += int(kb); by_calls[key] += int(calls); small[key] += int(sm)
print(f'{reports} reports (10 s each); KB/s and calls/s')
for key, kb in by_bytes.most_common(40):
    print(f'  {kb / reports / 10:9.0f} KB/s {by_calls[key] / reports / 10:9.0f} calls/s ({small[key] * 100 // max(1, by_calls[key])}% <=64 B)  {"copy set move".split()["cso".index(key[0])]:4} {key[1]}')
