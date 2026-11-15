#!/usr/bin/env python3
"""gxpsweep.py: what the Vita's GPU runs for each of the port's GPU programs, measured without the Vita.

The game's programs are GLSL in runtime/gpu/gs_gles.c (k_vs, k_fs_var with #defines per variant, the blits). On the
Vita vitaGL turns them into Cg and the shader compiler (libshacccg.suprx) into GXP programs. A build with the shader
sweep (gs_gles.c shader_sweep, build 191 on; env.txt IW_SHADER_SWEEP=1) compiles every program listed in
ux0:data/iw/sweep/list.txt and writes each one's binary there; it runs in Vita3K with the user's libshacccg.suprx
(tools/vita/emu_iw.sh), so any source text can be measured with no Vita and no build of its own.

  gxpsweep.py gen DIR [--src gs_gles.c] [--prefix P] [--keys used|all|k1,k2,...] [--used FILE...] [--blits]
      writes DIR/<P><key>.vs / .fs and adds them to DIR/list.txt (the variants' sources exactly as the Vita build
      makes them: HALF 1, MIPB 1, MIPBIAS -1.00, no #extension). --used: host logs with IW_VAR_STATS lines (the keys
      and their pixel weights); --keys all: every key draw_list can make.
  gxpsweep.py stats DIR|LOG [--weights FILE...] [--csv OUT] [--prefix P]
      reads DIR/*.bin (or the sweep's lines in a log.txt): each program's vertex and fragment GXP (instructions the GPU runs a vertex / a pixel, the
      temporaries and registers that decide how many it keeps in flight, texture reads dependent or not); with
      --weights (IW_VAR_STATS logs) the pixels each variant drew and pixels x instructions, the share of the work.
  gxpsweep.py cmp DIR PREFIX_A PREFIX_B [--weights FILE...]
      the same key under two prefixes (a change to the sources): instructions before and after, weighted.

The GXP header is Vita3K's SceGxmProgram (vita3k/gxm/include/gxm/types.h).
"""
import os
import re
import struct
import sys

PV_TEX, PV_TFX, PV_TCC, PV_FOG, PV_ATE = 1, 2, 8, 16, 32
PV_BOX1, PV_BOX2, PV_BOX3, PV_FIX, PV_PREMUL, PV_SHARP = 64, 128, 192, 256, 512, 1024
HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, '..', '..', 'runtime', 'gpu', 'gs_gles.c')


def c_literals(path):
    """static const char *k_NAME = "..." "...";  ->  {NAME: text}"""
    text = open(path).read()
    out = {}
    for m in re.finditer(r'static const char \*(k_\w+)\s*=', text):
        p = m.end()
        end = text.index(';', p)
        while True:  # (a ';' inside a string)
            body = text[p:end]
            if body.count('"') % 2 == 0 or end == -1:
                break
            end = text.index(';', end + 1)
        body = text[p:end]
        parts = re.findall(r'"((?:[^"\\]|\\.)*)"', body)
        s = ''.join(parts)
        s = (s.replace('\\n', '\n').replace('\\t', '\t').replace('\\"', '"').replace('\\\\', '\\'))
        out[m.group(1)] = s
    return out


def variant_src(L, key, half=1, mipbias=-1.0):
    box = 3 if (key & PV_BOX3) == PV_BOX3 else 1 if key & PV_BOX1 else 2 if key & PV_BOX2 else 0
    head = ('#define TEX %d\n#define TFX %d\n#define TCC %d\n#define FOG %d\n#define ATE %d\n#define BOX %d\n'
            '#define HALF %d\n#define FIX %d\n#define PREMUL %d\n#define SHARP %d\n#define MIPB %d\n#define MIPBIAS %.2f\n') % (
        1 if key & PV_TEX else 0, (key // PV_TFX) & 3, 1 if key & PV_TCC else 0, 1 if key & PV_FOG else 0,
        1 if key & PV_ATE else 0, box, half, 1 if key & PV_FIX else 0, 1 if key & PV_PREMUL else 0,
        1 if key & PV_SHARP else 0, 1 if mipbias != 0.0 else 0, mipbias)
    return head + L['k_fs_var']


def all_keys():
    keys = []
    for tex in (0, 1):
        for tfx in (range(4) if tex else (0,)):
            for tcc in ((0, 1) if tex else (0,)):
                for fog in (0, 1):
                    for ate in (0, 1):
                        for box in ((0, PV_BOX1, PV_BOX2, PV_BOX3) if tex else (0,)):
                            for fix in (0, 1):
                                for pre in (0, 1):
                                    for sharp in ((0, 1) if tex and box == PV_BOX1 else (0,)):
                                        k = (PV_TEX if tex else 0) | tfx * PV_TFX | (PV_TCC if tcc else 0) | \
                                            (PV_FOG if fog else 0) | (PV_ATE if ate else 0) | box | \
                                            (PV_FIX if fix else 0) | (PV_PREMUL if pre else 0) | (PV_SHARP if sharp else 0)
                                        keys.append(k)
    return keys


def read_weights(files):
    """IW_VAR_STATS lines: 'varstat: 0c9 draws 12 vertices 345 pixels 6789 (12.3%)' summed over the logs"""
    w = {}
    for f in files or []:
        for line in open(f, errors='replace'):
            m = re.search(r'varstat: ([0-9a-f]{3}) draws (\d+) vertices (\d+) pixels (\d+)', line)
            if m:
                k = int(m.group(1), 16)
                d = w.setdefault(k, [0, 0, 0])
                d[0] += int(m.group(2))
                d[1] += int(m.group(3))
                d[2] += int(m.group(4))
    return w


def gen(args):
    out = args[0]
    src = SRC
    prefix = 'v'
    keys = 'used'
    used = []
    blits = False
    host = False  # (--host: the PC's way, full precision and the derivatives' #extension, to check them with Mesa)
    i = 1
    while i < len(args):
        a = args[i]
        if a == '--src': src = args[i + 1]; i += 2
        elif a == '--prefix': prefix = args[i + 1]; i += 2
        elif a == '--keys': keys = args[i + 1]; i += 2
        elif a == '--used':
            i += 1
            while i < len(args) and not args[i].startswith('--'):
                used.append(args[i]); i += 1
        elif a == '--blits': blits = True; i += 1
        elif a == '--host': host = True; i += 1
        else: raise SystemExit('gen: what is ' + a)
    L = c_literals(src)
    if keys == 'all':
        klist = all_keys()
    elif keys == 'used':
        w = read_weights(used)
        klist = sorted(w, key=lambda k: -w[k][2])
    else:
        klist = [int(k, 16) for k in keys.split(',')]
    os.makedirs(out, exist_ok=True)
    names = []
    for k in klist:
        n = '%s%03x' % (prefix, k)
        vs = L['k_vs']
        if 'VTEX' in vs:  # (a vertex program made to fit the variant: only the varyings its fragment program reads)
            box = 3 if (k & PV_BOX3) == PV_BOX3 else 1 if k & PV_BOX1 else 2 if k & PV_BOX2 else 0
            tex = 1 if k & PV_TEX else 0
            vs = '#define VTEX %d\n#define VFOG %d\n#define VBOX %d\n' % (
                tex, 1 if k & PV_FOG else 0, 1 if tex and box in (0, 1) else 0) + vs
        open(os.path.join(out, n + '.vs'), 'w').write(vs)
        fs = variant_src(L, k, half=0 if host else 1)
        if host and k & PV_SHARP:
            fs = '#extension GL_OES_standard_derivatives : enable\n' + fs
        open(os.path.join(out, n + '.fs'), 'w').write(fs)
        names.append((n, 0))
    if blits:
        for n, fs in (('uber', None), ('blit', 'k_blit_fs'), ('copy', 'k_copy_fs'), ('grade', 'k_grade_fs'),
                      ('gradelin', 'k_grade_lin_fs')):
            vs = L['k_vs'] if fs is None else L['k_blit_vs']
            if fs is None and 'VTEX' in vs:  # (the general program: every varying)
                vs = '#define VTEX 1\n#define VFOG 1\n#define VBOX 1\n' + vs
            open(os.path.join(out, prefix + n + '.vs'), 'w').write(vs)
            open(os.path.join(out, prefix + n + '.fs'), 'w').write(L['k_fs'] if fs is None else L[fs])
            names.append((prefix + n, 0 if fs is None else 1))
    lp = os.path.join(out, 'list.txt')
    have = set()
    if os.path.exists(lp):
        have = {l.split()[0] for l in open(lp) if l.strip() and not l.startswith('#')}
    with open(lp, 'a') as f:
        for n, kind in names:
            if n not in have:
                f.write('%s %d\n' % (n, kind))
    print('%d programs written to %s (list: %s)' % (len(names), out, lp))


def gxp_fields(g):
    f = {}
    f['size'], = struct.unpack_from('<I', g, 8)
    f['flags'], = struct.unpack_from('<I', g, 20)
    tu0, tu1 = struct.unpack_from('<II', g, 28)
    nd = dep = 0
    for word in (tu0, tu1):
        for k in range(8):
            v = (word >> (4 * k)) & 0xF
            nd += 1 if v & 1 else 0
            dep += 1 if v & 2 else 0
    f['tex_nondep'], f['tex_dep'] = nd, dep
    f['pa'], f['sa'] = struct.unpack_from('<HH', g, 48)
    f['temps'], = struct.unpack_from('<I', g, 52)
    f['phases'], = struct.unpack_from('<H', g, 58)
    f['instr'], = struct.unpack_from('<I', g, 60)
    f['sec'], = struct.unpack_from('<I', g, 68)
    return f


def read_bin(path):
    d = open(path, 'rb').read()
    progs = []
    p = 0
    while True:
        p = d.find(b'GXP\x00', p)
        if p < 0:
            break
        progs.append(gxp_fields(d[p:]))
        p += 4
    return progs


def load_log(path):
    """the counts as the sweep logged them (gs_gles.c sweep_gxp_log): the Vita's own log, no files to fetch"""
    res = {}
    rx = re.compile(r'(vertex|fragment): (\d+) instructions, (\d+) temps, (\d+) PA, (\d+) SA, (\d+) secondary, '
                    r'(\d+) direct reads, (\d+) dependent reads')
    for line in open(path, errors='replace'):
        m = re.search(r'sweep: (\S+) vertex: ', line)
        if not m:
            continue
        progs = []
        for g in rx.finditer(line):
            progs.append(dict(instr=int(g.group(2)), temps=int(g.group(3)), pa=int(g.group(4)), sa=int(g.group(5)),
                              sec=int(g.group(6)), tex_nondep=int(g.group(7)),
                              tex_dep=int(g.group(8)), size=0))
        if len(progs) >= 2:
            res[m.group(1)] = progs[:2]
    return res


def load_dir(d):
    if os.path.isfile(d):
        return load_log(d)
    res = {}
    for fn in sorted(os.listdir(d)):
        if fn.endswith('.bin'):
            pr = read_bin(os.path.join(d, fn))
            if len(pr) >= 2:
                res[fn[:-4]] = pr[:2]
    return res


def key_of(name, prefix):
    if not name.startswith(prefix):
        return None
    try:
        return int(name[len(prefix):], 16)
    except ValueError:
        return None


def describe(k):
    if k is None:
        return ''
    s = []
    if k & PV_TEX:
        s.append('tex tfx%d%s' % ((k // PV_TFX) & 3, ' rgba' if k & PV_TCC else ' rgb'))
        b = (k & PV_BOX3)
        s.append({0: 'box+div', PV_BOX1: '2D box', PV_BOX2: '3D div', PV_BOX3: 'direct'}[b])
    else:
        s.append('colour')
    for bit, n in ((PV_FOG, 'fog'), (PV_ATE, 'alpha test'), (PV_FIX, 'fixed alpha'), (PV_PREMUL, 'premul'),
                   (PV_SHARP, 'sharp')):
        if k & bit:
            s.append(n)
    return ', '.join(s)


def stats(args):
    d = args[0]
    weights = []
    csv = None
    prefix = 'v'
    i = 1
    while i < len(args):
        if args[i] == '--weights':
            i += 1
            while i < len(args) and not args[i].startswith('--'):
                weights.append(args[i]); i += 1
        elif args[i] == '--csv': csv = args[i + 1]; i += 2
        elif args[i] == '--prefix': prefix = args[i + 1]; i += 2
        else: raise SystemExit('stats: what is ' + args[i])
    res = load_dir(d)
    w = read_weights(weights)
    tot = sum(v[2] * (res.get('%s%03x' % (prefix, k), [None, {'instr': 0}])[1]['instr']) for k, v in w.items())
    rows = []
    for n, (vs, fs) in res.items():
        k = key_of(n, prefix)
        px = w.get(k, [0, 0, 0])[2] if k is not None else 0
        verts = w.get(k, [0, 0, 0])[1] if k is not None else 0
        rows.append((n, k, vs, fs, px, verts))
    rows.sort(key=lambda r: (-(r[4] * r[3]['instr']), -r[3]['instr']))
    print('%-10s %-44s %5s %5s %5s %3s %3s  %5s %5s %4s %3s  %10s %8s' % (
        'program', 'variant', 'f.ins', 'f.tmp', 'f.sec', 'nd', 'dep', 'v.ins', 'v.tmp', 'v.pa', 'v.sa', 'pixels', 'share'))
    for n, k, vs, fs, px, verts in rows:
        share = 100.0 * px * fs['instr'] / tot if tot else 0.0
        print('%-10s %-44s %5d %5d %5d %3d %3d  %5d %5d %4d %3d  %10d %7.1f%%' % (
            n, describe(k)[:44], fs['instr'], fs['temps'], fs['sec'], fs['tex_nondep'], fs['tex_dep'],
            vs['instr'], vs['temps'], vs['pa'], vs['sa'], px, share))
    if csv:
        with open(csv, 'w') as o:
            o.write('program,key,variant,f_instr,f_temps,f_sec,f_tex_nondep,f_tex_dep,v_instr,v_temps,v_pa,v_sa,pixels,vertices\n')
            for n, k, vs, fs, px, verts in rows:
                o.write('%s,%s,"%s",%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d\n' % (
                    n, '' if k is None else '%03x' % k, describe(k), fs['instr'], fs['temps'], fs['sec'],
                    fs['tex_nondep'], fs['tex_dep'], vs['instr'], vs['temps'], vs['pa'], vs['sa'], px, verts))


def cmp(args):
    d, pa, pb = args[0], args[1], args[2]
    weights = []
    if '--weights' in args:
        weights = args[args.index('--weights') + 1:]
    res = load_dir(d)
    w = read_weights(weights)
    sa = sb = 0
    va = vb = 0
    print('%-6s %-44s %6s %6s %6s %6s %10s' % ('key', 'variant', 'f.A', 'f.B', 'v.A', 'v.B', 'pixels'))
    for n in sorted(res):
        k = key_of(n, pa)
        if k is None:
            continue
        nb = '%s%03x' % (pb, k)
        if nb not in res:
            continue
        a, b = res[n], res[nb]
        px, verts = w.get(k, [0, 0, 0])[2], w.get(k, [0, 0, 0])[1]
        sa += px * a[1]['instr']; sb += px * b[1]['instr']
        va += verts * a[0]['instr']; vb += verts * b[0]['instr']
        print('%03x    %-44s %6d %6d %6d %6d %10d' % (k, describe(k)[:44], a[1]['instr'], b[1]['instr'],
                                                     a[0]['instr'], b[0]['instr'], px))
    if sa:
        print('weighted fragment work: %s %.0f, %s %.0f (%+.1f%%)' % (pa, sa, pb, sb, 100.0 * (sb - sa) / sa))
    if va:
        print('weighted vertex work:   %s %.0f, %s %.0f (%+.1f%%)' % (pa, va, pb, vb, 100.0 * (vb - va) / va))


if __name__ == '__main__':
    if len(sys.argv) < 3:
        print(__doc__)
        sys.exit(1)
    {'gen': gen, 'stats': stats, 'cmp': cmp}[sys.argv[1]](sys.argv[2:])
