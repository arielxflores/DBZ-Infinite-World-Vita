#!/usr/bin/env python3
"""A psp2prof capture (Grarak's psp2-tooling, profile/sampler) of the Infinite World port, as text: for each core,
the threads on it and where their samples fall, function by function.

    tools/prof/iwprof_report.py CAPTURE.p2pf iw-vita-N.elf [--top 30] [--module NAME]

The port's addresses are named from the ELF that ran (its symbols; vitaGL and the C library are linked into it);
other modules (SceGxm, SceLibKernel, the kernel) by their module name. A sample taken inside a system call also
counts for the port's function that made the call ("in system calls, called from"). The capture format is
psp2prof.c's (read here as profile/perf_data.py reads it): "P2PF", version, hz, core mask, auth, 3 reserved words,
then records tag / u32 size / payload padded to 4: SMPL (8 u32 a sample: time, pc, thid, pid, cpu, svc, user pc,
user lr), DROP, THRD (thid, pid, name[32]), MODL (pid, vaddr, memsz, perms | segment << 8, name[28]), END."""
import argparse
import bisect
import collections
import os
import struct
import subprocess
import sys
from pathlib import Path

KERNEL_PID = 0x10005
NM = os.path.join(os.environ.get('VITASDK', '/root/vita/sdk'), 'bin', 'arm-vita-eabi-nm')
if not os.path.exists(NM):   # (the PC's Ubuntu without the VitaSDK: llvm-nm or binutils' nm read the ELF's symbols too)
    import shutil
    NM = shutil.which('llvm-nm') or shutil.which('nm') or NM


def read_p2pf(path):
    data = Path(path).read_bytes()
    magic, version, hz, cores, auth = struct.unpack_from('<4sIIII', data)
    if magic != b'P2PF' or version != 1:
        raise SystemExit(f'{path}: not a psp2prof capture')
    cap = dict(hz=hz, cores=cores, samples=[], threads={}, dropped=0, modules=collections.defaultdict(list),
               complete=False)
    at = 32
    while at + 8 <= len(data):
        tag, size = struct.unpack_from('<4sI', data, at)
        payload = data[at + 8:at + 8 + size]
        at += 8 + size + (-size % 4)
        if tag == b'SMPL':
            cap['samples'].extend(struct.iter_unpack('<8I', payload[:len(payload) // 32 * 32]))
        elif tag == b'DROP':
            cap['dropped'] += struct.unpack_from('<I', payload)[0]
        elif tag == b'THRD':
            thid, pid = struct.unpack_from('<II', payload)
            cap['threads'][thid] = (pid, payload[8:40].split(b'\0')[0].decode(errors='replace'))
        elif tag == b'MODL':
            pid, vaddr, memsz, perms = struct.unpack_from('<4I', payload)
            cap['modules'][pid].append((vaddr, memsz, perms, payload[16:44].split(b'\0')[0].decode(errors='replace')))
        elif tag == b'END ':
            cap['complete'] = True
            break
    return cap


def elf_symbols(elf):
    out = subprocess.run([NM, '--defined-only', '-n', str(elf)], capture_output=True, text=True, check=True).stdout
    addrs, names = [], []
    for line in out.splitlines():
        parts = line.split(' ', 2)
        if len(parts) == 3 and parts[1] in 'tTwW' and not parts[2].startswith('$'):
            addrs.append(int(parts[0], 16) & ~1)
            names.append(parts[2])
    return addrs, names


def elf_text_vaddr(elf):
    data = Path(elf).read_bytes()
    phoff, = struct.unpack_from('<I', data, 28)
    phnum, = struct.unpack_from('<H', data, 44)
    for i in range(phnum):
        p_type, _, vaddr, _, _, _, flags, _ = struct.unpack_from('<8I', data, phoff + i * 32)
        if p_type == 1 and flags & 1:
            return vaddr
    raise SystemExit(f'{elf}: no executable segment')


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('capture')
    ap.add_argument('elf')
    ap.add_argument('--module', help="the port's module name on the Vita (default: the largest non-Sce module)")
    ap.add_argument('--top', type=int, default=30)
    ap.add_argument('--min', type=float, default=0.3, help='leave out functions below this share of a core (%%)')
    ap.add_argument('--from', dest='t_from', type=float, default=0, help='seconds into the capture to start at')
    ap.add_argument('--to', dest='t_to', type=float, default=1e9, help='seconds into the capture to stop at')
    ap.add_argument('--timeline', type=float, default=0,
                    help='also: each thread\'s share of its core in slices of this many seconds')
    args = ap.parse_args()
    cap = read_p2pf(args.capture)
    addrs, names = elf_symbols(args.elf)
    linked = elf_text_vaddr(args.elf)
    hz = cap['hz']

    # the port's executable segment in each process
    app = {}
    for pid, mods in cap['modules'].items():
        ex = [(v, n, name) for v, n, p, name in mods if p & 1 and n]
        if args.module:
            ex = [m for m in ex if m[2] == args.module]
        else:
            ex = [m for m in ex if not m[2].startswith('Sce') and pid != KERNEL_PID]
        if ex:
            app[pid] = max(ex, key=lambda m: m[1])

    def where(pid, pc):
        if pid in app:
            v, n, _ = app[pid]
            if v <= pc < v + n:
                i = bisect.bisect_right(addrs, pc - v + linked) - 1
                return names[i] if i >= 0 else f'port+{pc - v:#x}'
        for v, n, p, name in cap['modules'].get(pid, []) + cap['modules'].get(KERNEL_PID, []):
            if p & 1 and v <= pc < v + n:
                return f'[{name}]'
        return '[?]'

    per = collections.defaultdict(collections.Counter)      # (core, thread) -> function -> samples
    callers = collections.defaultdict(collections.Counter)  # (core, thread) -> the port's caller of a syscall
    per_core = collections.Counter()
    unread = 0
    t0 = t1 = None
    start = next((s[0] for s in cap['samples'] if s[1] != 0xFFFFFFFF), 0)
    slices = collections.defaultdict(collections.Counter)   # slice -> (core, thread) -> samples
    slice_tot = collections.defaultdict(collections.Counter)
    for when, pc, thid, pid, cpu, svc, user_pc, user_lr in cap['samples']:
        if pc == 0xFFFFFFFF:
            unread += 1
            continue
        rel = ((when - start) & 0xFFFFFFFF) / 1e6
        if rel < args.t_from or rel >= args.t_to:
            continue
        t0 = when if t0 is None else t0
        t1 = when
        core = cpu & 3
        pid = KERNEL_PID if pid == 0xFFFFFFFF else pid
        ip = pc & ~1   # (the instruction the core was to run next: taking 4 or 8 off put a function's first samples in the one before)
        tname = cap['threads'].get(thid, (pid, ''))[1] or f'thread-{thid:x}'
        key = (core, tname)
        per_core[core] += 1
        per[key][where(pid, ip)] += 1
        if args.timeline:
            sl = int(rel // args.timeline)
            slices[sl][key] += 1
            slice_tot[sl][core] += 1
        if svc & 0x80000000 and user_lr >= 4:
            callers[key][where(pid, (user_lr & ~1) - (2 if user_lr & 1 else 4))] += 1

    secs = ((t1 - t0) & 0xFFFFFFFF) / 1e6 if t0 is not None else 0
    print(f'{Path(args.capture).name}: {sum(per_core.values())} samples, {hz} a second on cores '
          f'{sorted(per_core)} over {secs:.1f} s; {unread} unreadable, {cap["dropped"]} dropped'
          f'{"" if cap["complete"] else ", the capture is incomplete"}')
    print('the port: ' + (', '.join(f'{name} in process {pid:#x}' for pid, (_, _, name) in app.items()) or 'not found'))
    for core in sorted(per_core):
        tot = per_core[core]
        print(f'\ncore {core} ({tot} samples)')
        rows = sorted(((k, c) for k, c in per.items() if k[0] == core), key=lambda kc: -sum(kc[1].values()))
        for (c, tname), counts in rows:
            n = sum(counts.values())
            if n * 200 < tot:
                continue
            print(f'  {tname}: {n * 100 / tot:.1f}% of the core')
            for fn, k in counts.most_common(args.top):
                if k * 100 / tot < args.min:
                    break
                print(f'    {k * 100 / tot:5.1f}%  {fn}')
            if callers[(c, tname)]:
                print('    in system calls, called from:')
                for fn, k in callers[(c, tname)].most_common(10):
                    if k * 100 / tot < args.min:
                        break
                    print(f'      {k * 100 / tot:5.1f}%  {fn}')


    if args.timeline:
        keys = sorted({k for sl in slices.values() for k in sl}, key=lambda k: (k[0], k[1]))
        keys = [k for k in keys if sum(sl[k] for sl in slices.values()) * 100 >= sum(per_core.values()) // 4 * 1]
        print(f'\neach thread\'s share of its core, {args.timeline:g} s at a time')
        print('      s  ' + ' '.join(f'{k[1][:9]:>9}' for k in keys))
        for sl in sorted(slices):
            print(f'{sl * args.timeline:7.1f}  ' + ' '.join(
                f'{slices[sl][k] * 100 / max(1, slice_tot[sl][k[0]]):8.0f}%' for k in keys))


if __name__ == '__main__':
    main()
