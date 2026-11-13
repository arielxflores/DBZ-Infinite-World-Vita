#!/usr/bin/env python3
"""Dynamic instruction mix of the compiled VU1 programs on ARM, from a qemu trace, with a rough Cortex-A9 cycle
estimate (no Vita at hand: this compares code generation choices, it does not predict the Vita's time).

    qemu-arm -d in_asm,exec,nochain -D q.log build/vuharness/vuharness dump.bin 1
    python3 tools/vu/insmix.py build/vuharness/vuharness q.log [function prefix, default vp_]
"""
import collections, re, subprocess, sys

def main():
    binary, log = sys.argv[1], sys.argv[2]
    prefix = sys.argv[3] if len(sys.argv) > 3 else 'vp_'
    # the functions' instructions
    dis = subprocess.run(['arm-linux-gnueabihf-objdump', '-d', '--no-show-raw-insn', binary],
                         capture_output=True, text=True).stdout
    ins = {}
    cur = None
    for line in dis.splitlines():
        m = re.match(r'^([0-9a-f]+) <([^>]+)>:', line)
        if m:
            cur = m.group(2)
            continue
        m = re.match(r'^\s+([0-9a-f]+):\s+(\S+)\s*(.*)$', line)
        if m and cur and cur.startswith(prefix):
            ins[int(m.group(1), 16)] = (m.group(2), m.group(3), cur)
    addrs = sorted(ins)
    # translated blocks (start, bytes) and how often each ran
    tb = {}
    count = collections.Counter()
    start = None
    nbytes = 0
    with open(log, errors='replace') as f:
        for line in f:
            if line.startswith('Trace '):
                m = re.search(r'\[[0-9a-f]+/([0-9a-f]+)/', line)
                if m:
                    count[int(m.group(1), 16)] += 1
            elif line.startswith('IN:'):
                if start is not None:
                    tb[start] = nbytes
                start, nbytes = None, 0
            elif line.startswith('0x') and start is None and line.rstrip().endswith(':'):
                start = int(line.split(':')[0], 16)
            elif line.startswith('OBJD-T:'):
                nbytes += len(line.split(':', 1)[1].strip()) // 2
            elif not line.strip():
                if start is not None:
                    tb[start] = nbytes
                start = None
    if start is not None:
        tb[start] = nbytes
    import bisect
    mix = collections.Counter()
    per_fn = collections.Counter()
    cyc_fn = collections.Counter()
    total = 0
    cycles = 0.0
    for s, c in count.items():
        n = tb.get(s)
        if not n:
            continue
        i = bisect.bisect_left(addrs, s)
        while i < len(addrs) and addrs[i] < s + n:
            op, args, fn = ins[addrs[i]]
            k = cls(op, args)
            mix[k] += c
            per_fn[fn] += c
            cc = COST.get(k, 1.0) * c
            cyc_fn[fn] += cc
            cycles += cc
            total += c
            i += 1
    print('%d instructions in %s* (estimated %.0f A9 cycles)' % (total, prefix, cycles))
    for k, c in mix.most_common(40):
        print('  %-22s %10d  %5.1f%%   ~%5.1f%% of cycles' % (k, c, 100.0 * c / total, 100.0 * c * COST.get(k, 1.0) / cycles))
    print('by function (cycles):')
    for fn, c in cyc_fn.most_common(12):
        print('  %-30s %10.0f  %5.1f%%' % (fn, c, 100.0 * c / cycles))

def cls(op, args):
    q = 'q' in re.sub(r'\[.*?\]', '', args.split(',')[0]) if args else False
    o = op.split('.')[0]
    if op.startswith('vmrs'):
        return 'vmrs (stall)'
    if o == 'vmov':
        a = args.replace(' ', '').split(',')
        if a and re.match(r'^(r\d+|ip|lr|sl|fp|sb)$', a[0]):
            return 'vmov neon->arm'
        if len(a) > 1 and re.match(r'^(r\d+|ip|lr|sl|fp|sb)$', a[1]):
            return 'vmov arm->neon'
        return 'vmov neon' + (' q' if q else '')
    if o in ('vdiv', 'vsqrt'):
        return 'vdiv/vsqrt'
    if o in ('vld1', 'vst1', 'vldr', 'vstr', 'vldmia', 'vstmia', 'vldmdb', 'vstmdb', 'vpush', 'vpop', 'vld2', 'vst2'):
        return o
    if op.startswith('v'):
        if op.endswith('.f64') or '.f64' in op:
            return 'vfp f64'
        if re.search(r'\bs\d+', args) and not re.search(r'\b[dq]\d+', args):
            return 'vfp scalar'
        return 'neon ' + ('q' if q else 'd')
    if o in ('ldr', 'ldrb', 'ldrh', 'ldrsh', 'ldrd', 'ldm', 'ldmia', 'pop'):
        return 'load'
    if o in ('str', 'strb', 'strh', 'strd', 'stm', 'stmia', 'push'):
        return 'store'
    if o.startswith('b') and o not in ('bic', 'bics', 'bfi', 'bfc'):
        return 'branch'
    if o in ('cbz', 'cbnz', 'tbb', 'tbh'):
        return 'branch'
    if o in ('it', 'ite', 'itt', 'itee', 'ittt', 'itte', 'iteee', 'ittee', 'itet'):
        return 'it'
    return 'int'

# rough Cortex-A9 issue costs (NEON is 64 bits wide: a q register operation takes two cycles); a move from NEON to
# the integer side or a read of the VFP flags waits for the NEON / VFP pipeline
COST = {'int': 1.0, 'it': 0.5, 'load': 1.0, 'store': 1.0, 'branch': 1.0, 'neon q': 2.0, 'neon d': 1.0,
        'vld1': 2.0, 'vst1': 2.0, 'vldr': 1.0, 'vstr': 1.0, 'vldmia': 2.0, 'vstmia': 2.0, 'vpush': 4.0, 'vpop': 4.0,
        'vmov neon->arm': 12.0, 'vmov arm->neon': 2.0, 'vmov neon': 1.0, 'vmov neon q': 2.0, 'vmrs (stall)': 12.0,
        'vfp scalar': 1.5, 'vfp f64': 2.5, 'vdiv/vsqrt': 15.0}

if __name__ == '__main__':
    main()
