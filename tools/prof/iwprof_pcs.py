#!/usr/bin/env python3
"""iwprof_pcs.py CAPTURE.p2pf ELF FUNCTION [--to S] [--thread NAME]: where a function's samples fall, instruction by
instruction (the ELF's disassembly beside each sampled address; build 197). With psp2prof a sample sits on the
instruction the core was to run next: a load that missed shows as the samples on the instruction after it."""
import sys, os, collections, bisect, subprocess, argparse
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import iwprof_report as R
ap = argparse.ArgumentParser()
ap.add_argument('capture'); ap.add_argument('elf'); ap.add_argument('func')
ap.add_argument('--to', type=float, default=1e9); ap.add_argument('--thread', default='draw')
ap.add_argument('--top', type=int, default=40)
a = ap.parse_args()
cap = R.read_p2pf(a.capture)
addrs, names = R.elf_symbols(a.elf)
linked = R.elf_text_vaddr(a.elf)
app = {}
for pid, mods in cap['modules'].items():
    ex = [(v, n, name) for v, n, p, name in mods if p & 1 and n and not name.startswith('Sce') and pid != R.KERNEL_PID]
    if ex: app[pid] = max(ex, key=lambda m: m[1])
fi = names.index(a.func); lo, hi = addrs[fi], addrs[fi + 1]
cnt = collections.Counter(); tot = 0; start = next((s[0] for s in cap['samples'] if s[1] != 0xFFFFFFFF), 0)
for when, pc, thid, pid, cpu, svc, upc, ulr in cap['samples']:
    if pc == 0xFFFFFFFF or ((when - start) & 0xFFFFFFFF) / 1e6 >= a.to: continue
    if cap['threads'].get(thid, (0, ''))[1] != a.thread or pid not in app: continue
    v, n, _ = app[pid]
    if not (v <= pc < v + n): continue
    ea = (pc & ~1) - v + linked; tot += 1
    if lo <= ea < hi: cnt[ea] += 1
fs = sum(cnt.values())
print('%s: %d of %d samples of %s (%.1f%%)' % (a.func, fs, tot, a.thread, 100.0 * fs / max(tot, 1)))
objdump = os.path.join(os.environ.get('VITASDK', '/root/vita/sdk'), 'bin', 'arm-vita-eabi-objdump')
dis = subprocess.run([objdump, '-d', '--no-show-raw-insn', '--start-address=%#x' % lo, '--stop-address=%#x' % hi, a.elf],
                     capture_output=True, text=True).stdout
lines = {}
for l in dis.splitlines():
    p = l.strip().split(':', 1)
    try: lines[int(p[0], 16)] = p[1].strip()
    except (ValueError, IndexError): pass
keys = sorted(lines)
for ea, c in cnt.most_common(a.top):
    i = bisect.bisect_left(keys, ea)
    prev = lines.get(keys[i - 1], '') if i > 0 else ''
    print('%5d %5.1f%%  %#x  %-40s  (before: %s)' % (c, 100.0 * c / max(fs, 1), ea, lines.get(ea, '?')[:40], prev[:40]))
