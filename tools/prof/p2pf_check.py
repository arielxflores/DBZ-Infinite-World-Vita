#!/usr/bin/env python3
"""p2pf_check.py CAPTURE.p2pf: is the port in this psp2prof capture? (build 194)

r168d's capture (3253 samples, 0 dropped, "done") held no sample of the game at all: core 1 idle 99%, no module
of the game's process listed, while the game's log shows the fight running all through it. Nothing said so, and its
build's ELF was gone by the time anyone looked. This reads a capture without any ELF and says, in one line, how
much of it is the port's threads (any process but the kernel's, threads not named Sce* or psp2prof), which threads,
and whether it is fit to read: exit status 0 when the port has 5% or more of the samples, 1 when not (or the capture
is unreadable). iwtest.sh runs it after a profiling round and writes the line to test-<name>/prof-check.txt.

The format is psp2prof.c's (as tools/prof/iwprof_report.py reads it): "P2PF", version, hz, core mask, auth,
3 reserved words, then records tag / u32 size / payload padded to 4: SMPL (8 u32 a sample: time, pc, thid, pid,
cpu, svc, user pc, user lr), DROP, THRD (thid, pid, name[32]), MODL (pid, vaddr, memsz, perms, name[28]), END."""
import collections
import struct
import sys

KERNEL_PID = 0x10005


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    try:
        data = open(sys.argv[1], 'rb').read()
    except OSError as e:
        print('prof-check: cannot read the capture (%s)' % e)
        return 1
    if len(data) < 32 or data[:4] != b'P2PF':
        print('prof-check: not a psp2prof capture')
        return 1
    _, version, hz, cores, _ = struct.unpack_from('<4sIIII', data)
    samples, threads, mods, dropped, done = [], {}, collections.defaultdict(list), 0, False
    at = 32
    while at + 8 <= len(data):
        tag, size = struct.unpack_from('<4sI', data, at)
        p = data[at + 8:at + 8 + size]
        at += 8 + size + (-size % 4)
        if tag == b'SMPL':
            samples.extend(struct.iter_unpack('<8I', p[:len(p) // 32 * 32]))
        elif tag == b'DROP':
            dropped += struct.unpack_from('<I', p)[0]
        elif tag == b'THRD':
            thid, pid = struct.unpack_from('<II', p)
            threads[thid] = (pid, p[8:40].split(b'\0')[0].decode(errors='replace'))
        elif tag == b'MODL':
            pid = struct.unpack_from('<I', p)[0]
            mods[pid].append(p[16:44].split(b'\0')[0].decode(errors='replace'))
        elif tag == b'END ':
            done = True
            break
    if not samples:
        print('prof-check: no samples in the capture (cores 0x%x)' % cores)
        return 1

    def ours(s):
        pid, name = threads.get(s[2], (s[3], ''))
        return pid not in (0, KERNEL_PID) and not name.startswith('Sce') and not name.startswith('psp2prof')

    port = [s for s in samples if ours(s)]
    span = (samples[-1][0] - samples[0][0]) / 1e6
    share = 100.0 * len(port) / len(samples)
    by = collections.Counter(threads.get(s[2], (0, '%x' % s[2]))[1] or '%x' % s[2] for s in port)
    procs = sorted(p for p in mods if p != KERNEL_PID)
    top = ', '.join('%s %.0f%%' % (n, 100.0 * c / len(samples)) for n, c in by.most_common(5))
    ok = share >= 5.0
    # (r194l / r194q: over Wi-Fi the game stops 3-4 s into a capture and runs again when it ends, the profiler's own
    #  stall, r117a's: each second's port share says where it stopped; only what comes before is the game's)
    t0 = samples[0][0]
    per = collections.defaultdict(lambda: [0, 0])
    for smp in samples:
        k = int((smp[0] - t0) / 1e6)
        per[k][0] += 1
        per[k][1] += ours(smp)
    secs = [100.0 * per[k][1] / per[k][0] for k in sorted(per) if per[k][0] >= 50]
    stop = None
    if secs and max(secs) >= 20.0:
        top_s = max(secs)
        for k in range(1, len(secs) - 2):
            if secs[k] < top_s / 8 and secs[k + 1] < top_s / 8 and secs[k + 2] < top_s / 8 and max(secs[:k]) >= 20.0:
                stop = k
                break
    note = ''
    if stop is not None:
        note = '; THE GAME STOPPED %d s INTO IT (the Wi-Fi profiler\'s stall): only its first %d s are the game\'s' % (stop, stop)
    print('prof-check: %s: %d samples over %.1f s (cores 0x%x, %d dropped%s), the port %.1f%%%s; %d processes with '
          'modules besides the kernel%s' % ('fit to read' if ok else 'THE PORT IS NOT IN THIS CAPTURE', len(samples), span,
                                            cores, dropped, '' if done else ', no END record', share,
                                            ' (' + top + ')' if top else '', len(procs), note))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
