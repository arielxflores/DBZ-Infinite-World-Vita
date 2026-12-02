#!/usr/bin/env python3
"""armmca.py BIN ADDRS [TOP] (build 225): the ARM model's per-instruction counts (armbench.sh / armgame.sh ADDRS=1:
addrs-TAG.txt, "addr execs l1d l1i l2 unc [walks]") put through llvm-mca's Cortex-A9 pipeline model, block by block:
what the cache model leaves out (one instruction a cycle there) -- the dual issue, the loads' and the multiplies'
latencies, the NEON pipe's, the dependency chains. Blocks: runs of consecutive executed instructions with the same
count, ended after a branch; each block timed alone (one pass: its chains' latencies, nothing overlapped with the code
before it) and in a loop (100 passes: its throughput), weighted by its count. The branches themselves counted a cycle.
Prints the functions' instructions, both estimates and the instructions a cycle, and the totals; the hottest TOP
functions (default 40) by the one-pass estimate."""
import bisect, collections, re, subprocess, sys

NM = '/root/llvm21/LLVM-21.1.8-Linux-X64/bin/llvm-nm'
OBJDUMP = '/root/llvm21/LLVM-21.1.8-Linux-X64/bin/llvm-objdump'
MCA = '/usr/bin/llvm-mca-18'
binp, addrs = sys.argv[1], sys.argv[2]
top = int(sys.argv[3]) if len(sys.argv) > 3 else 40

execs = {}
for l in open(addrs):
    p = l.split()
    if len(p) >= 2 and int(p[1]):
        execs[int(p[0], 16) & ~1] = int(p[1])
total_i = sum(execs.values())

syms = []
for line in subprocess.run([NM, '-S', '--defined-only', binp], capture_output=True, text=True).stdout.splitlines():
    p = line.split()
    if len(p) == 4 and p[2] in 'tTwW':
        syms.append((int(p[0], 16) & ~1, int(p[1], 16), p[3]))
syms.sort()
starts = [s[0] for s in syms]
byfn = collections.Counter()
fnof = {}
for a, e in execs.items():
    i = bisect.bisect_right(starts, a) - 1
    if i >= 0 and a < syms[i][0] + max(syms[i][1], 2):
        byfn[i] += e
        fnof[a] = i
# the functions covering 97% of the instructions
order = sorted(byfn.items(), key=lambda x: -x[1])
acc, fns = 0, []
for i, e in order:
    fns.append(i)
    acc += e
    if acc >= 0.97 * total_i:
        break

COND = re.compile(r'^(.+?)(eq|ne|cs|hs|cc|lo|mi|pl|vs|vc|hi|ls|ge|lt|gt|le|al)((?:\.\w+)*)$')
BR = re.compile(r'^(b|bl|blx|bx|cbz|cbnz|tbb|tbh)(eq|ne|cs|hs|cc|lo|mi|pl|vs|vc|hi|ls|ge|lt|gt|le|al)?(\.w|\.n)?$')
def is_branch(mn, ops):
    if BR.match(mn):
        return True
    if mn.startswith('pop') and 'pc' in ops:
        return True
    if mn.startswith('ldr') and ops.startswith('pc'):
        return True
    if mn.startswith('mov') and ops.startswith('pc'):
        return True
    return False

blocks = []   # (fn index, count, [instruction texts], branches)
for fi in fns:
    a0, sz, name = syms[fi]
    out = subprocess.run([OBJDUMP, '-d', '--no-show-raw-insn', '--start-address=0x%x' % a0, '--stop-address=0x%x' % (a0 + sz), binp],
                         capture_output=True, text=True).stdout
    cur, cur_n, cur_br, last_a = [], None, 0, None
    pred = 0
    def flush():
        global cur, cur_n, cur_br
        if cur or cur_br:
            blocks.append((fi, cur_n, cur, cur_br))
        cur, cur_n, cur_br = [], None, 0
    for line in out.splitlines():
        m = re.match(r'^\s*([0-9a-f]+):\s+(\S+)\s*(.*)$', line)
        if not m:
            continue
        a = int(m.group(1), 16)
        mn, ops = m.group(2), m.group(3).split('@')[0].split('<')[0].strip()
        n = execs.get(a, 0)
        if n == 0 or (cur_n is not None and n != cur_n):
            flush()
        if n == 0:
            continue
        cur_n = n
        if is_branch(mn, ops):
            cur_br += 1
            flush()
            continue
        if re.match(r'^it[te]{0,3}$', mn):
            # (llvm-mca has no IT: the instructions it makes conditional taken without their condition)
            pred = len(mn) - 1
            continue
        if mn in ('nop', 'nop.w'):
            continue
        if pred > 0:
            pred -= 1
            mm = COND.match(mn)
            if mm:
                mn = mm.group(1) + mm.group(3)
        ops = re.sub(r':(\d+)\]', r' :\1]', ops)
        cur.append(mn + ' ' + ops)
    flush()

# llvm-mca over many blocks at once: one region a block
def mca(blocks_txt, iters):
    src = []
    for k, b in enumerate(blocks_txt):
        src.append('# LLVM-MCA-BEGIN r%d' % k)
        src.extend(b)
        src.append('# LLVM-MCA-END')
    r = subprocess.run([MCA, '-mtriple=thumbv7a-none-eabi', '-mcpu=cortex-a9', '-mattr=+neon,+vfp3', '-iterations=%d' % iters,
                        '-instruction-info=0', '-resource-pressure=0'], input='\n'.join(src) + '\n', capture_output=True, text=True)
    cyc = {}
    for m in re.finditer(r'\[(\d+)\] Code Region - r(\d+)\s+Iterations:\s+\d+\s+Instructions:\s+\d+\s+Total Cycles:\s+(\d+)', r.stdout):
        cyc[int(m.group(2))] = int(m.group(3))
    return cyc

real = [b for b in blocks if b[2]]
txt = [b[2] for b in real]
c1, c100 = {}, {}
nbad = [0]
def run(s, part):
    r1 = mca(part, 1)
    if len(r1) < len(part):   # (llvm-mca stops at the first line it cannot read: halves, down to the block)
        if len(part) == 1:
            nbad[0] += 1
            c1[s] = len(part[0])
            c100[s] = float(len(part[0]))
            return
        h = len(part) // 2
        run(s, part[:h])
        run(s + h, part[h:])
        return
    r100 = mca(part, 100)
    for k in range(len(part)):
        c1[s + k] = r1[k]
        c100[s + k] = r100.get(k, 100 * len(part[k])) / 100.0
CH = 400
for s in range(0, len(txt), CH):
    run(s, txt[s:s + CH])

f_i = collections.Counter(); f_1 = collections.Counter(); f_t = collections.Counter()
for k, (fi, n, ins, br) in enumerate(real):
    f_i[fi] += n * (len(ins) + br)
    f_1[fi] += n * (c1[k] + br)
    f_t[fi] += n * (c100[k] + br)
for fi, n, ins, br in blocks:
    if not ins:
        f_i[fi] += n * br; f_1[fi] += n * br; f_t[fi] += n * br
ti, t1, tt = sum(f_i.values()), sum(f_1.values()), sum(f_t.values())
print('%s: %.1f M instructions counted (of %.1f M); llvm-mca Cortex-A9: one pass a block %.1f M cycles (%.2f a cycle), '
      'looped %.1f M cycles (%.2f a cycle)' % (addrs.split('/')[-1], ti / 1e6, total_i / 1e6, t1 / 1e6, ti / t1, tt / 1e6, ti / tt))
print('(%d of %d blocks not taken by llvm-mca: a cycle an instruction)' % (nbad[0], len(real)))
print('%8s %8s %8s %6s %6s  %s' % ('instr M', 'pass M', 'loop M', 'ipc1', 'ipcL', 'function'))
for fi in sorted(f_1, key=lambda x: -f_1[x])[:top]:
    print('%8.2f %8.2f %8.2f %6.2f %6.2f  %s' % (f_i[fi] / 1e6, f_1[fi] / 1e6, f_t[fi] / 1e6, f_i[fi] / f_1[fi], f_i[fi] / f_t[fi], syms[fi][2]))
