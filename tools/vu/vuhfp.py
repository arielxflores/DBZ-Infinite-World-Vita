"""The homogeneous fast path for tools/vu/vunative.py's batches: the GPU clips and divides.

A batch's native loop does what the VU program does: each vertex transformed, divided by w (FTOI4 of x / w ...),
its clipping flags worked out, triangles that leave the guard band handed to the program's clipper, triangles wholly
outside one plane dropped through the XYZ register's ADC bit. Then the GS thread turns the GIF packet's integers
back into floats for the GPU.

Here (IW_VU_HFP) the batch only works out what each vertex is: the position before the division (homogeneous x, y,
z, w), the ST and RGBA registers' values, the fog. They go to the GS thread as such (a block in the GIF stream that
the GS thread recognises), and the GPU does the division, the clipping (against the same view volume: the drawing
area and the depth range) and drops what is outside. Nothing falls back to the clipper. The results are not the
same to the bit (positions are not rounded to 1/16 pixel, depth not to an integer), the pictures are.

Only batches whose XYZ register is FTOI4(position * (1 / position.w)) and whose ADC bits come from the clipping test
alone are made this way; the rest keep their native loop.
"""
import os
import re
import vusoa

class HfpUnsup(Exception):
    pass

def _is(n, tmpl):
    return n.kind == 'op' and n.tmpl == tmpl

def clip_only(vn, c):
    """an integer worked out from clipping flags only (CLIPF, the flags register, constants)"""
    seen = set()
    def w(n):
        if n.i in seen:
            return True
        seen.add(n.i)
        if n.kind == 'op' and n.tmpl.startswith('CLIPF('):
            return True                         # (its vector arguments are the clipping test's)
        if n.kind == 'op':
            if 'MACF' in n.tmpl:
                return False                    # (a facing test reads the MAC flags)
            if n.typ != 'i':
                return False
            return all(w(a) for a in n.args)
        if n.kind == 'reg':
            return n.key == 'CH'
        return n.kind in ('cint', 'aff', 'hdr')
    return w(c)

class Facing:
    """an XYZ word whose ADC bit is the outlines' facing test (the sign flag of a cross product's z, through MACF):
    the word with the triangle drawn (the GPU culls by winding instead: the GS thread orients strips' triangles
    alike and the draw culls those wound clockwise, which is the triangles the test drops: checked against the
    test's own bits in tools/vu/vuharness.c's face mode)"""
    def __init__(self, node):
        self.node = node

def facing_free(vn, fog):
    uses = []
    seen = set()
    def w(n, parent):
        if n.i in seen:
            return
        seen.add(n.i)
        if n.kind == 'op' and n.tmpl.startswith('MACF('):
            uses.append((n, parent))
            return
        for a in n.args:
            w(a, n)
    w(fog, None)
    if not uses:
        return fog
    for m, par in uses:
        if not (par is not None and par.tmpl == '({0} & 0xFFFFu & {1})' and par.args[0] is m and par.args[1].kind == 'cint' and par.args[1].key == 32):
            raise HfpUnsup('MAC flags in the XYZ word other than the facing test')
    memo = {}
    def sub(n):
        r = memo.get(n.i)
        if r is not None:
            return r
        if n.kind == 'op' and n.tmpl.startswith('MACF('):
            r = vn.cint(0)        # (the sign flag of z clear)
        elif n.kind == 'op':
            r = vn.node('op', n.tmpl, [sub(a) for a in n.args], n.typ)
        else:
            r = n
        memo[n.i] = r
        return r
    # (the test toggles the ADC bit: the programs keep the strip's parity in it (odd vertices' words with the bit
    # set) and add 0x8000 when the sign flag is set, so drawn is the word with the bit cleared)
    return Facing(vn.op('({0} & 0x7FFFu)', (sub(fog),), 'i'))

def _find_div(n, seen=None):
    """the position whose 1 / w the XYZ value is scaled by (VDIV(VF0, 3, P, 3) in it), or None"""
    if seen is None:
        seen = set()
    if n.i in seen or n.kind != 'op':
        return None
    seen.add(n.i)
    if n.tmpl == 'VDIV({0}, 3, {1}, 3)' and n.args[0].kind == 'const' and n.args[0].tmpl == 'VF0':
        return n.args[1]
    for a in n.args:
        r = _find_div(a, seen)
        if r is not None:
            return r
    return None

def _divided(d, p):
    """d is P / P.w (as the programs divide: CL(MULS(P, VDIV(VF0, 3, P, 3))))"""
    return (_is(d, 'CL(MULS({0}, {1}))') and d.args[0] is p and _is(d.args[1], 'VDIV({0}, 3, {1}, 3)')
            and d.args[1].args[0].kind == 'const' and d.args[1].args[0].tmpl == 'VF0' and d.args[1].args[1] is p)

def div_lanes(vn, x, p):
    """for x y z of a scaled XYZ value: whether the lane is P's own divided by P.w (through selects), for which the
    GPU gets P's lane as it is (no division here, nor the multiplication back)"""
    out = []
    for c in range(3):
        y = x
        while y.kind == 'op' and vn.SELMASK.get(y.tmpl) is not None:
            y = y.args[0] if vn.SELMASK[y.tmpl] & (8 >> c) else y.args[1]
        out.append(_divided(y, p))
    return out

def st_undivided(vn, st, p):
    """S when an ST value's s t q are all S's divided by P.w, P the position the GPU gets (it interpolates S / w
    itself): the GPU gets S, no division here; None otherwise"""
    src = None
    for c in range(3):
        y = st
        while y.kind == 'op' and vn.SELMASK.get(y.tmpl) is not None:
            y = y.args[0] if vn.SELMASK[y.tmpl] & (8 >> c) else y.args[1]
        if not (_is(y, 'CL(MULS({0}, {1}))') and _is(y.args[1], 'VDIV({0}, 3, {1}, 3)') and y.args[1].args[0].kind == 'const'
                and y.args[1].args[0].tmpl == 'VF0' and y.args[1].args[1] is p):
            return None
        if src is not None and y.args[0] is not src:
            return None
        src = y.args[0]
    return src

def pos_of(form):
    """the position node the GPU divides by its w, for an XYZ form (None: w = 1)"""
    return form[1] if form[0] == 'direct' else form[2] if form[0] == 'scaled' else None

def xyz_parts(vn, n):
    """an XYZ register value: (('direct', P) | ('scaled', X, P) | ('flat', X), fog integer node or None); None
    when it is not FTOI4 of something. direct: FTOI4(P / P.w) (the GPU gets P); scaled: FTOI4(X) with X made with
    1 / P.w somewhere (the GPU gets X * P.w, P.w); flat: no division (X, 1)."""
    if _is(n, 'CSELV({0}, {1}, {2})'):
        c, a, b = n.args
        if not clip_only(vn, c):
            raise HfpUnsup('ADC not from the clipping test alone')
        n = b
    fog = None
    if _is(n, 'VSETU({0}, 3, {1})'):
        n, fog = n.args
        fog = facing_free(vn, fog)
    if not _is(n, 'FTOI4({0})'):
        return None
    if fog is None:
        fog = ('lane3', n)    # (the XYZ word's w as FTOI4 left it: the fog byte)
    x = n.args[0]
    if _is(x, 'CL(MULS({0}, {1}))'):
        p, d = x.args
        if _is(d, 'VDIV({0}, 3, {1}, 3)') and d.args[0].kind == 'const' and d.args[0].tmpl == 'VF0' and d.args[1] is p:
            return ('direct', p), fog
    p = _find_div(x)
    if p is not None:
        if all(div_lanes(vn, x, p)):
            return ('direct', p), fog
        return ('scaled', x, p), fog
    return ('flat', x), fog

def roles(vn, bA, slots, kv, kick):
    """for one vertex: the packet's slots (after the tag at the kick address) with their roles ('st', 'rgba',
    'xyz') and nodes, and the other slots (stores into VU memory the batch makes besides: kept)"""
    packet = [b for b in slots if kick < b <= kick + 16]
    if packet != list(range(kick + 1, kick + 1 + len(packet))):
        raise HfpUnsup('packet slots %r' % packet)
    out = []
    for base in packet:
        n = bA.slots[base][kv]
        x = xyz_parts(vn, n) if base == packet[-1] else None
        if x is not None:
            out.append(('xyz', x))
        elif n.kind == 'op' and n.tmpl.startswith('FTOI0('):
            out.append(('rgba', n))
        else:
            out.append(('st', n))
    rs = [r for r, _ in out]
    if rs.count('xyz') != 1 or rs.count('rgba') != 1 or rs.count('st') > 1 or rs[-1] != 'xyz':
        raise HfpUnsup('slot roles %r' % rs)
    others = [b for b in slots if b not in packet]
    return out, others

# the layout word (gs_vu1.c's hv_tag_ok and the GS thread read it): bits 0-3 the register count, then 4 bits per
# register (the GIF tag's REGS nibbles expected: ST 2, RGBAQ 1, XYZF2 4)
REGID = {'st': 2, 'rgba': 1, 'xyz': 4}

def hfp_pattern(vn, bA, slots, kc, N, pat):
    """the fast path's own period and peeled vertices: what each vertex computes here (its position, registers and
    other stores, without the clipping decisions) repeats more simply than the native loop's work (a strip's first
    two vertices, which make no triangle, compute the same; a list's vertices all compute the same)"""
    seq = []
    try:
        for k in range(N):
            parts, others = roles(vn, bA, slots, k, kc)
            memo = {}
            t = []
            for role, x in parts:
                if role == 'xyz':
                    form, fg = x
                    if isinstance(fg, Facing):
                        fg = fg.node
                    fn_ = fg[1] if isinstance(fg, tuple) else fg
                    t.append(('xyz', form[0], isinstance(fg, tuple)) + tuple(vn.canon(nd, k, memo, N) for nd in form[1:] + (fn_,)))
                else:
                    t.append((role, vn.canon(x, k, memo, N)))
            for b in others:
                t.append(('other', b, vn.canon(bA.slots[b][k], k, memo, N)))
            seq.append(tuple(t))
    except HfpUnsup:
        return pat
    best = pat
    for P2 in (1, 2, 3):
        try:
            f, b = vn.pattern(seq, P2)
        except vn.Unsup:
            continue
        if N - f - b < 2 * P2:
            continue
        if f + b + P2 < best[1] + best[2] + best[0]:
            best = (P2, f, b)
    return best

def emit_hfp(vn, h, entry, g, suffix=''):
    bA = g['bA']
    N = 9
    slots = sorted(bA.slots)
    P, front, back = hfp_pattern(vn, bA, slots, g['kick'][0], N, g['pat'])
    name = 'vh_%s_%d%s' % (h[:16], entry, suffix)
    # the SoA layout (period 1): the vertices in groups of four, field by field (x y z w s t q colour fog: 9 vectors,
    # 144 bytes), vertex v at slot v + soff so that the loop's groups are whole; the four at a time loop stores
    # whole vectors (the GS thread turns them round)
    soal = P == 1
    soff = (4 - front % 4) % 4
    plan = [('fix', k, k) for k in range(front)]
    plan += [('loop', front + P + r, r) for r in range(P)]
    plan += [('end', N - back + j, j) for j in range(back)]
    kc = g['kick'][0]
    rl = None
    for _, kv, _ in plan:
        r, _o = roles(vn, bA, slots, kv, kc)
        names = [x for x, _ in r]
        if rl is None:
            rl = names
        elif rl != names:
            raise HfpUnsup('slot roles differ between vertices')
    layout = len(rl) | sum(REGID[x] << (4 + 4 * i) for i, x in enumerate(rl))
    REGS, CONSTS = set(), set()
    facing = [False]
    def kx(kind, kv, r):
        return ('%d' % kv) if kind == 'fix' else ('(k + %d)' % r if kind == 'loop' else '(n - %d)' % (back - r))
    # s t q undivided (the GPU divides them by the position's w as it interpolates) when every vertex's are its
    # position's divided
    stsrc = {}
    for kind, kv, r in plan:
        parts, _o = roles(vn, bA, slots, kv, kc)
        form = [x for role, x in parts if role == 'xyz'][0][0]
        stn = [x for role, x in parts if role == 'st']
        p = pos_of(form)
        stsrc[kv] = st_undivided(vn, stn[0], p) if stn and p is not None else None
    stu = all(v is not None for v in stsrc.values())
    OTHERS = set()
    for kind, kv, r in plan:
        OTHERS |= set(roles(vn, bA, slots, kv, kc)[1])
    bodies = []
    for kind, kv, r in plan:
        gn = vn.Gen(N, kx(kind, kv, r), kv, {}, set())
        gn.regs, gn.consts = REGS, CONSTS
        parts, others = roles(vn, bA, slots, kv, kc)
        nodes = [bA.slots[b][kv] for b in others]
        for role, x in parts:
            if role == 'xyz':
                form, fog = x
                nodes += list(form[1:])
                if isinstance(fog, Facing):
                    facing[0] = True
                    fog = fog.node
                nodes.append(fog[1] if isinstance(fog, tuple) else fog)
            else:
                nodes.append(x)
        for x in nodes:
            gn.count(x)
        st = rgba = pos = fog = None
        for role, x in parts:
            if role == 'xyz':
                form, fg = x
                if form[0] == 'direct':
                    pos = gn.ex(form[1])
                elif form[0] == 'scaled':
                    xv, pv = gn.ex(form[1]), gn.ex(form[2])
                    dl = div_lanes(vn, form[1], form[2])
                    if any(dl):
                        m = sum(8 >> c for c in range(3) if dl[c])
                        pos = 'hv_scaled_sel(%s, %s, %s)' % (xv, pv, vn.vurecomp.mask_const(m))
                    else:
                        pos = 'hv_scaled(%s, %s)' % (xv, pv)
                else:
                    pos = 'VSETU(%s, 3, 0x3f800000u)' % gn.ex(form[1])
                if isinstance(fg, Facing):
                    fg = fg.node
                fog = ('VLANEU(%s, 3)' % gn.ex(fg[1])) if isinstance(fg, tuple) else gn.ex(fg)
            elif role == 'rgba':
                rgba = gn.ex(x)
            else:
                st = gn.ex(stsrc[kv] if stu else x)
        if st is None:
            st = 'SPL(0.0f)'
        stores = ['STQ(VUMEM(top + %d + %d * %s), %s);' % (b, vn.OS, gn.vk(0), gn.ex(bA.slots[b][kv])) for b in others]
        if soal:
            put = 'hv_puts(out, %s + %du, %s, %s, %s, %s);' % (gn.vk(0), soff, pos, st, rgba, fog)
        else:
            put = 'hv_put(out + 36 * %s, %s, %s, %s, %s);' % (gn.vk(0), pos, st, rgba, fog)
        lines = gn.lines + stores + [put]
        bodies.append((kind, lines))
    # the loop four periods at a time (tools/vu/vusoa.py), when it can be made
    def soa_body():
        if os.environ.get('VUSOA', '1') == '0':
            return None
        try:
            tmp = [0]
            ug = vn.Gen(N, 'k', -1, {}, set())
            ug.regs, ug.consts = REGS, CONSTS
            ug.ntmp = 10000
            lines = []
            for kind, kv, r in plan:
                if kind != 'loop':
                    continue
                sg = vusoa.Soa(vn, N, P, front, r, kv, {}, set(), ug, tmp, {}, set())
                parts, others = roles(vn, bA, slots, kv, kc)
                pos = st = rgba = None
                fog = 'SPLU(0u)'
                for role, x in parts:
                    if role == 'xyz':
                        form, fg = x
                        if form[0] == 'direct':
                            v = sg.ex(form[1])
                            pos = [v.comp(c) for c in range(4)]
                        elif form[0] == 'scaled':
                            xv, pv = sg.ex(form[1]), sg.ex(form[2])
                            dl = div_lanes(vn, form[1], form[2])
                            pos = [pv.comp(c) if dl[c] else '(%s * %s)' % (xv.comp(c), pv.comp(3)) for c in range(3)] + [pv.comp(3)]
                        else:
                            xv = sg.ex(form[1])
                            pos = [xv.comp(c) for c in range(3)] + ['SPL(1.0f)']
                        if isinstance(fg, Facing):
                            fg = fg.node
                        if isinstance(fg, tuple):
                            fog = '((v4su)%s)' % sg.ex(fg[1]).comp(3)
                        else:
                            fog = sg.ex(fg).vec()
                    elif role == 'rgba':
                        v = sg.ex(x)
                        rgba = [v.comp(c) for c in range(4)]
                    else:
                        v = sg.ex(stsrc[kv] if stu else x)
                        st = [v.comp(c) for c in range(3)]
                if st is None:
                    st = ['SPL(0.0f)'] * 3
                for b in others:
                    v = sg.ex(bA.slots[b][kv])
                    sg.store4s('(vb + 16u * (%d + %d * %s))' % (b, vn.OS, sg.vidx(0, 0)), 16 * vn.OS * P, v)
                if soal:
                    sg.lines.append('hv_put4s(out + 36 * (%s + %du), %s, %s, %s, %s);' % (sg.vidx(0, 0), soff, ', '.join(pos), ', '.join(st), ', '.join(rgba), fog))
                else:
                    sg.lines.append('hv_put4(out + 36 * %s, %d, %s, %s, %s, %s);' % (sg.vidx(0, 0), 36 * P, ', '.join(pos), ', '.join(st), ', '.join(rgba), fog))
                lines += sg.lines
            return list(ug.lines), lines
        except vusoa.SoaUnsup:
            return None
    soa = soa_body()
    # fixed stores (the GIF tag at the kick address and what follows the vertices) and the registers left
    gf = vn.Gen(N, 'n', -1, {}, set())
    gf.regs, gf.consts = REGS, CONSTS
    fl = []
    kt, kn = g['kick'][1], g['kick'][2]
    tag = None
    for (c, t, nn), v in g['fixed']:
        e = gf.ex(v)
        fl.append('STQ(VUMEM(%s%d + %d * n), %s);' % ('top + ' if t else '', c, nn, e))
        if t and c == kc and nn == 0:
            tag = e
    if tag is None:
        raise HfpUnsup('no tag stored at the kick address')
    gl = vn.Gen(N, '(n - 1)', N - 1, {}, set())
    gl.regs, gl.consts = REGS, CONSTS
    ol = []
    for kind, r, v in g['outs']:
        gl.count(v)
    for kind, r, v in g['outs']:
        e = gl.ex(v)
        if kind == 'vf': ol.append('STQ((uint8_t *)&gVu1.vf[%d], %s);' % (r, e))
        elif kind == 'acc': ol.append('STQ((uint8_t *)&gVu1.acc, %s);' % e)
        else: ol.append('gVu1.vi[%d] = (uint16_t)(%s);' % (r, e))
    gp = vn.Gen(N, 'n', -1, {}, set())
    gp.regs, gp.consts = REGS, CONSTS
    pre_lines = []
    for c, b in g.get('pre', []):
        e = gp.ex(c)
        pre_lines += gp.lines
        gp.lines = []
        pre_lines.append('if ((%s) %s 0) return 0;' % (e, '==' if b else '!='))
    # the tag, before anything is changed: the GS thread must be able to take the batch this way
    gt = vn.Gen(N, 'n', -1, {}, set())
    gt.regs, gt.consts = REGS, CONSTS
    tv = None
    for (c, t, nn), v in g['fixed']:
        if t and c == kc and nn == 0:
            tv = gt.ex(v)
    def regs_load(w):
        for rgn in sorted(REGS):
            if rgn.startswith('V'): w('    const v4sf R_%s = LDQ((const uint8_t *)&gVu1.vf[%s]);' % (rgn, rgn[1:]))
            elif rgn.startswith('i'): w('    const uint32_t R_%s = gVu1.vi[%s];' % (rgn, rgn[1:]))
            elif rgn == 'ACC': w('    const v4sf R_ACC = LDQ((const uint8_t *)&gVu1.acc);')
            elif rgn == 'I': w('    const float R_I = gVu1.i;')
            elif rgn == 'Q': w('    const float R_Q = gVu1.qReady ? gVu1.qPending : gVu1.q;')
            elif rgn == 'CH': w('    const uint32_t R_CH = gVu1.clipLatest;')
            elif rgn == 'MAC': w('    const uint32_t R_MAC = gVu1.mac;')
        for c in sorted(CONSTS):
            w('    const v4sf M%d = LDQ(VUMEM(%d));' % (c, c))
    def prologue(w):
        w('    uint32_t top = gVu1.top & 0x3FFu;')
        w('    uint32_t n = ld32(VUMEM(top) + 4) & 0xFFFFu;')
        # (the native loop wants a whole period twice over, its clipping decisions read the vertices before; the fast
        # path only each vertex's own values: the first vertices and the last ones are enough)
        w('    if (n < %d || n > 96) return 0;' % max(front + back, 1))
        regs_load(w)
        for r_, v in g['assume'].items():
            w('    if (gVu1.vi[%d] != %d) return 0;' % (r_, v))
        for l in pre_lines:
            w('    ' + l)
        ends = ['%d + %d * n' % (b, vn.OS) for b in slots] + ['%d + %d * n' % (1 + vn.IS, vn.IS)]
        ends += ['%d + %d * n' % (c + 1, nn) for (c, t, nn), _ in g['fixed'] if t]
        w('    uint32_t span = 0;')
        w('    {')
        for e in ends:
            w('        if (%s > span) span = %s;' % (e, e))
        for c in sorted(CONSTS):
            w('        if (((%du - top) & 0x3FFu) < span) return 0;' % c)
        for (c, t, nn), _ in g['fixed']:
            if not t:
                w('        if (((%du - top) & 0x3FFu) < span) return 0;' % c)
        w('    }')
        if soa:
            w('    uint8_t *const vb = gVu1.mem + 16u * top;')
            w('    (void)vb;')
        for l in gt.lines:
            w('    ' + l)
        # (the tag a constant's quadword with its NLOOP set: read where it lies, on the integer side, inline; the
        # call with the vector went through the stack, a NEON store read back by the integer side, each batch)
        mt = re.match(r'^VSETU\(M(\d+), 0, (.*)\)$', tv)
        if mt:
            w('    if (!hv_tag_okm(VUMEM(%s), %s, n, 0x%xu)) return 0;' % (mt.group(1), mt.group(2), layout))
        else:
            w('    if (!hv_tag_ok(%s, n, 0x%xu)) return 0;' % (tv, layout))
    def loops(w):
        i = 0
        while i < len(bodies):
            kind, lines = bodies[i]
            if kind == 'loop':
                body = []
                while i < len(bodies) and bodies[i][0] == 'loop':
                    body.append(bodies[i][1])
                    i += 1
                w('    {')
                w('    uint32_t k = %d;' % front)
                tailok = soa and soal and P == 1 and os.environ.get('VUSOA_TAIL', '1') != '0' and \
                    not any(x in l for l in soa[1] for x in ('soa_stu(', 'soa_stf(', 'STQ(', 'memcpy(', 'soa_st4(', 'hv_put4('))
                if soa and tailok and os.environ.get('VUSOA_UNIFIED', '1') != '0':
                    # one body for the whole groups and the last one (fewer than four: its VU memory stores masked,
                    # the lanes past the batch's end stored only into the vertex block's last group): the code a
                    # batch runs, once each time, half as long (the instruction cache: some 50 batch functions a
                    # picture, 2-4 KB each, against 32 KB)
                    ext = 4 * max(vn.IS, vn.OS)
                    w('    {')
                    for l in soa[0]: w('    ' + l)
                    w('    if (g_vu_soa && top + span + %du <= 1024u) {' % ext)
                    w('    for (; k < n - %d; k += 4) {' % back)
                    w('        const uint32_t rem_ = n - %d - k;' % back)
                    for l in soa[1]:
                        if l.startswith('soa_st4s(') and l.endswith(');'):
                            l = 'soa_st4s_m(' + l[len('soa_st4s('):-2] + ', rem_);'
                        w('        ' + l)
                    w('    }')
                    w('    k = n - %d;' % back)
                    w('    }')
                    w('    }')
                elif soa:
                    w('    {')
                    for l in soa[0]: w('    ' + l)
                    w('    if (g_vu_soa && top + span <= 1024u)')
                    w('    for (; k + %d <= n - %d; k += %d) {' % (4 * P, back, 4 * P))
                    for l in soa[1]: w('        ' + l)
                    w('    }')
                    # the last vertices, fewer than four, through the same body (VUSOA_TAIL=0: one at a time, below):
                    # the lanes past them read what lies beyond (within memory: ext) and are stored only into the
                    # vertex block's last group, which has room for them; the one at a time path was most of a
                    # batch's time (a lane at a time moved between the NEON and the integer side)
                    if soal and P == 1 and os.environ.get('VUSOA_TAIL', '1') != '0' and \
                            not any(x in l for l in soa[1] for x in ('soa_stu(', 'soa_stf(', 'STQ(', 'memcpy(', 'soa_st4(', 'hv_put4(')):
                        ext = 4 * max(vn.IS, vn.OS)
                        w('    if (g_vu_soa && !(g_ab_mask & 16u) && top + span + %du <= 1024u && k < n - %d) {' % (ext, back))
                        w('        const uint32_t rem_ = n - %d - k;' % back)
                        for l in soa[1]:
                            if l.startswith('soa_st4s(') and l.endswith(');'):
                                l = 'soa_st4s_n(' + l[len('soa_st4s('):-2] + ', rem_);'
                            w('        ' + l)
                        w('        k = n - %d;' % back)
                        w('    }')
                    w('    }')
                w('    for (; k + %d <= n - %d; k += %d) {' % (P, back, P))
                for b_ in body:
                    w('        {')
                    for l in b_: w('            ' + l)
                    w('        }')
                w('    }')
                for r_ in range(P - 1):
                    w('    if (k + %d < n - %d) {' % (r_, back))
                    for l in body[r_]: w('        ' + l)
                    w('    }')
                w('    }')
                continue
            w('    {')
            for l in lines: w('        ' + l)
            w('    }')
            i += 1
    # (bit 31 of what it returns: the GS thread culls clockwise triangles, the outlines' facing test; bit 30: s t q
    # undivided, the GPU divides them by w; bit 29: the SoA layout, bits 27-28 its slot offset)
    fl_ = (0x80000000 if facing[0] else 0) | (0x40000000 if stu else 0) | ((0x20000000 | soff << 27) if soal else 0)
    ret = '    return %du%s;' % (g['next'], (' | 0x%08xu' % fl_) if fl_ else '')
    L = []
    w = L.append
    w('static uint32_t %s(uint8_t *out) {' % name)
    prologue(w)
    loops(w)
    for l in gf.lines + fl + gl.lines + ol:
        w('    ' + l)
    w(ret)
    w('}')
    # the same in two (VuJob, gs_vu1.c's VU worker): vk_ the checks, a copy of the registers and constants the
    # vertices read, then what the batch leaves after them (its fixed stores, its registers); vl_ the vertices alone
    order = sorted(REGS) + ['M%d' % c for c in sorted(CONSTS)]
    if len(order) > 32:
        return name, L, layout, None   # (no worker split: more than the job holds)
    kname, lname = 'vk' + name[2:], 'vl' + name[2:]
    lend = 'lend_'
    nreg = layout & 15
    K = []
    w = K.append
    w('static uint32_t %s(const VuJob *j, uint8_t *out);' % lname)
    w('static uint32_t %s(VuJob *j) {' % kname)
    prologue(w)
    # (the quadwords from top the vertices read and write: the fixed stores and the packet's closing tags, done here
    # at once, must lie beyond them; and all of it before the end of memory)
    oth = max(OTHERS) if OTHERS else 0
    w('    uint32_t %s = %d + %d * n;' % (lend, vn.IS + 1, vn.IS))
    w('    if (%d + %d * n > %s) %s = %d + %d * n;' % (oth, vn.OS, lend, lend, oth, vn.OS))
    # (0xFFFFFFFF: this variant's batch, but not for the worker: hfn takes it then, nothing changed here)
    w('    if (top + span > 1024u || top + %s > 1024u) return 0xFFFFFFFFu;' % lend)
    for (c, t, nn), _ in g['fixed']:
        if t:
            w('    if (%d + %d * n < %s) return 0xFFFFFFFFu;' % (c, nn, lend))
    w('    if (%d + 1 + %d * n < %s || %d + 1 + %d * n + 16 > 1024u - top) return 0xFFFFFFFFu;' % (kc, nreg, lend, kc, nreg))
    w('    j->top = top; j->n = n; j->span = span; j->lend = %s; j->loop = %s;' % (lend, lname))
    w('    j->mem = gVu1.mem + 16u * top;')   # (where vl_ reads and writes the batch's quadwords: the VU worker's own copy instead)
    for idx, nm in enumerate(order):
        if nm.startswith('M') or nm.startswith('V') or nm == 'ACC':
            w('    STQ((uint8_t *)j->r[%d], %s);' % (idx, nm if nm.startswith('M') else 'R_' + nm))
        else:
            w('    memcpy(j->r[%d], &R_%s, 4);' % (idx, nm))
    for l in gf.lines + fl + gl.lines + ol:
        w('    ' + l)
    w(ret)
    w('}')
    LL = []
    w = LL.append
    w('static uint32_t %s(const VuJob *j, uint8_t *out) {' % lname)
    w('    const uint32_t top = j->top, n = j->n, span = j->span;')
    w('    (void)span;')
    for idx, nm in enumerate(order):
        if nm.startswith('M'):
            w('    const v4sf %s = LDQ((const uint8_t *)j->r[%d]);' % (nm, idx))
        elif nm.startswith('V') or nm == 'ACC':
            w('    const v4sf R_%s = LDQ((const uint8_t *)j->r[%d]);' % (nm, idx))
        elif nm in ('I', 'Q'):
            w('    float R_%s; memcpy(&R_%s, j->r[%d], 4);' % (nm, nm, idx))
        else:
            w('    uint32_t R_%s; memcpy(&R_%s, j->r[%d], 4);' % (nm, nm, idx))
    # (the batch's quadwords through j->mem: VU memory itself, or the VU worker's copy of them; every address the
    # vertices read or write is top + something below lend + ext, which vk_ made sure of)
    w('    uint8_t *const vb = j->mem;')
    w('    (void)vb; (void)top;')
    LB = []
    loops(LB.append)
    for l in LB:
        l2 = l.replace('VUMEM(top + ', 'VBQ(')
        if 'VUMEM(' in l2 or 'gVu1.mem' in l2:
            return name, L, layout, None   # (no worker split: its vertices read VU memory beyond the batch's)
        w(l2)
    w('    return 1;')
    w('}')
    # vd_ (gs_vu1.c's GsVu1_UnpackCont): vk_ for a batch whose quadwords are still where the UNPACK before its MSCNT
    # has them (src_, cnt_ of them), not copied into VU memory: what vk_ reads of the batch read there (VSQ: past
    # cnt_, VU memory as before), and vl_ reads its vertices there (j->mem). Only where the vertices store nothing
    # into VU memory, all n of them are in the unpack's data, and what vk_ stores lies past that data (a store read
    # back would be read from the data).
    dname, D = None, None
    # (the vertices' own stores into the batch's quadwords: dead (IW_VU_POISON=1 found nothing reading them later), and
    # here they would land in the game's data: a copy of vl_ without them, vm_, for vd_'s batches)
    STORE_RE = re.compile(r'^\s*(soa_st4s(_[mn])?|soa_st4|soa_stu|soa_stf)\((\(?vb\b|VBQ\()|^\s*STQ\((VBQ\(|VUMEM\(top \+ )')
    LBd = [l for l in LB if not STORE_RE.search(l)]
    mname = None
    if LBd != LB and not any(re.search(r'\b(STQ|memcpy|soa_st\w*)\(', l) for l in LBd) and \
            not any('VUMEM(' in l.replace('VUMEM(top + ', 'VBQ(') or 'gVu1.mem' in l for l in LBd):
        mname = 'vm' + name[2:]
        M = [LL[0].replace(lname, mname)]
        hdr_end = LL.index('    (void)vb; (void)top;') + 1
        M += LL[1:hdr_end]
        M += [l.replace('VUMEM(top + ', 'VBQ(') for l in LBd]
        M += ['    return 1;', '}']
        LL = LL + [''] + M
        LB = LBd
    if not any(re.search(r'\b(STQ|memcpy|soa_st\w*)\(', l) for l in LB):
        def tr(l):
            return l.replace('ld32(VUMEM(top)', 'ld32(src_').replace('LDQ(VUMEM(top + ', 'LDQ(VSQ(')
        def store_addrs(l):
            out_, at = [], 0
            while True:
                at = l.find('STQ(VUMEM(top + ', at)
                if at < 0:
                    return out_
                st_ = at + len('STQ(VUMEM(top + ')
                depth, e_ = 1, st_
                while depth:
                    ch = l[e_]
                    depth += ch == '('
                    depth -= ch == ')'
                    e_ += 1
                out_.append(l[st_:e_ - 1])
                at = e_
        PL = []
        prologue(PL.append)
        tail = gf.lines + fl + gl.lines + ol
        ok = True
        stores = []
        for l in PL:
            if 'VUMEM(top' in tr(l):
                ok = False
        for l in tail:
            l2 = tr(l)
            sa = store_addrs(l2)
            if l2.count('VUMEM(top') != len(sa):
                ok = False
            stores += sa
        if ok:
            dname = 'vd' + name[2:]
            D = []
            w = D.append
            w('static uint32_t %s(VuJob *j, const uint8_t *src_, uint32_t cnt_) {' % dname)
            for l in PL:
                w(tr(l))
            w('    uint32_t %s = %d + %d * n;' % (lend, vn.IS + 1, vn.IS))
            w('    if (%d + %d * n > %s) %s = %d + %d * n;' % (oth, vn.OS, lend, lend, oth, vn.OS))
            w('    if (top + span > 1024u || top + %s > 1024u) return 0xFFFFFFFFu;' % lend)
            for (c, t, nn), _ in g['fixed']:
                if t:
                    w('    if (%d + %d * n < %s) return 0xFFFFFFFFu;' % (c, nn, lend))
            w('    if (%d + 1 + %d * n < %s || %d + 1 + %d * n + 16 > 1024u - top) return 0xFFFFFFFFu;' % (kc, nreg, lend, kc, nreg))
            w('    if (cnt_ < 1u + %du * n) return 0xFFFFFFFFu;' % vn.IS)
            for e_ in sorted(set(stores)):
                w('    if (cnt_ > (uint32_t)(%s)) return 0xFFFFFFFFu;' % e_)
            w('    j->top = top; j->n = n; j->span = span; j->lend = %s; j->loop = %s;' % (lend, mname or lname))
            w('    j->mem = (uint8_t *)(uintptr_t)src_;')
            for idx, nm in enumerate(order):
                if nm.startswith('M') or nm.startswith('V') or nm == 'ACC':
                    w('    STQ((uint8_t *)j->r[%d], %s);' % (idx, nm if nm.startswith('M') else 'R_' + nm))
                else:
                    w('    memcpy(j->r[%d], &R_%s, 4);' % (idx, nm))
            for l in tail:
                w('    ' + tr(l))
            w(ret)
            w('}')
            # vf_ (build 197, gs_vu1.c's batches read where their unpack has them, on the draw thread): vd_ and its
            # loop in one: the checks, the vertices from the registers and constants just loaded (no copy of them
            # into a job and back), then what vd_ stores after them; 0 / 0xFFFFFFFF as vd_'s, nothing written then
            fname = 'vf' + name[2:]
            jt = next(k for k, l in enumerate(D) if l.startswith('    j->top = top;'))
            F = ['static uint32_t %s(const uint8_t *src_, uint32_t cnt_, uint8_t *out) {' % fname] + D[1:jt]
            w = F.append
            # (the loop before the closing stores: those come after the vertices in the program too)
            w('    {')
            w('    uint8_t *const vb = (uint8_t *)(uintptr_t)src_;')
            w('    (void)vb;')
            for l in LB:
                w(l.replace('VUMEM(top + ', 'VBQ('))
            w('    }')
            for l in tail:
                w('    ' + tr(l))
            w(ret)
            w('}')
            D = D + [''] + F
    return name, L, layout, (kname, K, lname, LL, dname, D)

PRELUDE = r"""
/* (vl_: quadword x of the batch, from top, in j->mem: VU memory or the VU worker's copy) */
#define VBQ(x) (vb + 16u * (uint32_t)(x))
/* (vd_: quadword x of the batch where the unpack's data has it, VU memory's past that data) */
#define VSQ(x) ((uint32_t)(x) < cnt_ ? src_ + 16u * (uint32_t)(x) : (const uint8_t *)VUMEM(top + (x)))
/* ---- the homogeneous fast path (tools/vu/vuhfp.py): one vertex as the GS thread takes it (36 bytes: x y z w
   before the division, s t q, r g b a, fog) ---- */
int hv_tag_ok(v4sf tag, uint32_t n, uint32_t layout);   /* gs_vu1.c */
/* the same for a tag that is quadword q with its first word (NLOOP and the rest) lane0: gs_vu1.c's checks */
static inline int hv_tag_okm(const uint8_t *q, uint32_t lane0, uint32_t n, uint32_t layout) {
    /* (build 198: read as words, volatile: clang took them from the NEON register it had loaded the same quadword
       into, a move from NEON to the core's registers, which on the Vita's cores waits for every NEON instruction
       before it: r194l's samples in the vertex functions sat on such moves) */
    const volatile uint32_t *qw = (const volatile uint32_t *)(const void *)q;
    uint32_t w1 = qw[1], w2 = qw[2], w3 = qw[3];
    uint64_t lo = (uint64_t)lane0 | (uint64_t)w1 << 32, hi = (uint64_t)w2 | (uint64_t)w3 << 32;
    if ((lo & 0x7FFF) != n || !((lo >> 46) & 1) || ((lo >> 58) & 3) != 0)
        return 0;
    uint32_t prim = (uint32_t)(lo >> 47) & 0x7FF, type = prim & 7;
    if (type < 3 || type > 5 || !((prim >> 3) & 1))
        return 0;
    uint32_t nreg = (uint32_t)(lo >> 60) & 15;
    if (nreg != (layout & 15))
        return 0;
    for (uint32_t i = 0; i < nreg; i++) {
        uint32_t r = (uint32_t)(hi >> (4 * i)) & 15, want = (layout >> (4 + 4 * i)) & 15;
        if (r != want && !(want == 4 && r == 5))
            return 0;
    }
    return 1;
}
/* x y z of the XYZ register (some of them divided by w already), and w: what the GPU divides by w again */
static inline v4sf hv_scaled(v4sf x, v4sf p) {
    v4sf w = BC(p, 3);
    return VSETU(x * w, 3, ((v4su)p)[3]);
}
/* the same with the lanes in m P's own (those the program divided by P.w: the GPU divides them) */
static inline v4sf hv_scaled_sel(v4sf x, v4sf p, v4su m) {
    v4sf w = BC(p, 3);
    return VSETU(SEL(m, p, x * w), 3, ((v4su)p)[3]);
}
/* four vertices (lane l: the one at o + l * stride) from their fields: x y z w, s t q, r g b a, the XYZ word's w */
static inline __attribute__((always_inline)) void hv_put4(uint8_t *o, int stride, v4sf px, v4sf py, v4sf pz, v4sf pw,
                                                           v4sf sx, v4sf sy, v4sf sz, v4sf cr, v4sf cg, v4sf cb,
                                                           v4sf ca, v4su fogw) {
    sz = SEL((v4su)(sz == SPL(0.0f)), SPL(1.0f), sz);
    v4su col = ((v4su)cr & 0xFFu) | (((v4su)cg & 0xFFu) << 8) | (((v4su)cb & 0xFFu) << 16) | ((v4su)ca << 24);
    v4su f = ((fogw >> 4) & 0xFFu) | (((fogw >> 15) & 1u) << 8);
    v4sf cf = (v4sf)col;
    soa_st4(o, o + stride, o + 2 * stride, o + 3 * stride, px, py, pz, pw);
    soa_st4(o + 16, o + 16 + stride, o + 16 + 2 * stride, o + 16 + 3 * stride, sx, sy, sz, cf);
#if defined(__ARM_NEON)
    vst1q_lane_u32((uint32_t *)(o + 32), (uint32x4_t)f, 0);
    vst1q_lane_u32((uint32_t *)(o + 32 + stride), (uint32x4_t)f, 1);
    vst1q_lane_u32((uint32_t *)(o + 32 + 2 * stride), (uint32x4_t)f, 2);
    vst1q_lane_u32((uint32_t *)(o + 32 + 3 * stride), (uint32x4_t)f, 3);
#else
    { __typeof__(f[0]) e_ = f[0]; memcpy(o + 32, &e_, 4); }
    { __typeof__(f[0]) e_ = f[1]; memcpy(o + 32 + stride, &e_, 4); }
    { __typeof__(f[0]) e_ = f[2]; memcpy(o + 32 + 2 * stride, &e_, 4); }
    { __typeof__(f[0]) e_ = f[3]; memcpy(o + 32 + 3 * stride, &e_, 4); }
#endif
}
/* the SoA layout: four vertices from their fields, as whole vectors (o: the group's start) */
static inline __attribute__((always_inline)) void hv_put4s(uint8_t *o, v4sf px, v4sf py, v4sf pz, v4sf pw,
                                                            v4sf sx, v4sf sy, v4sf sz, v4sf cr, v4sf cg, v4sf cb,
                                                            v4sf ca, v4su fogw) {
    if (g_hv_aos) {   /* (the draw thread asked for one vertex after another: no conversion on the GS thread) */
        hv_put4(o, 36, px, py, pz, pw, sx, sy, sz, cr, cg, cb, ca, fogw);
        return;
    }
    sz = SEL((v4su)(sz == SPL(0.0f)), SPL(1.0f), sz);
    v4su col = ((v4su)cr & 0xFFu) | (((v4su)cg & 0xFFu) << 8) | (((v4su)cb & 0xFFu) << 16) | ((v4su)ca << 24);
    v4su f = ((fogw >> 4) & 0xFFu) | (((fogw >> 15) & 1u) << 8);
#if defined(__ARM_NEON)
    /* (one pointer, stepped: no address per field) */
    __asm__ volatile("vst1.32 {%q1}, [%0]!\n\tvst1.32 {%q2}, [%0]!\n\tvst1.32 {%q3}, [%0]!\n\tvst1.32 {%q4}, [%0]!\n\t"
                     "vst1.32 {%q5}, [%0]!\n\tvst1.32 {%q6}, [%0]!\n\tvst1.32 {%q7}, [%0]!\n\tvst1.32 {%q8}, [%0]!\n\t"
                     "vst1.32 {%q9}, [%0]"
                     : "+r"(o) : "w"(px), "w"(py), "w"(pz), "w"(pw), "w"(sx), "w"(sy), "w"(sz), "w"(col), "w"(f) : "memory");
#else
    memcpy(o, &px, 16); memcpy(o + 16, &py, 16); memcpy(o + 32, &pz, 16); memcpy(o + 48, &pw, 16);
    memcpy(o + 64, &sx, 16); memcpy(o + 80, &sy, 16); memcpy(o + 96, &sz, 16); memcpy(o + 112, &col, 16);
    memcpy(o + 128, &f, 16);
#endif
}
/* the SoA layout: one vertex, at its slot */
static inline void hv_put(uint8_t *o, v4sf pos, v4sf st, v4sf rgba, uint32_t fogw);
static inline void hv_puts(uint8_t *out, uint32_t slot, v4sf pos, v4sf st, v4sf rgba, uint32_t fogw) {
    if (g_hv_aos) {
        hv_put(out + 36u * slot, pos, st, rgba, fogw);
        return;
    }
    uint8_t *b = out + 144u * (slot >> 2) + 4u * (slot & 3u);
    uint32_t f = ((fogw >> 4) & 0xFFu) | ((fogw >> 15) & 1u) << 8;
    st = SEL(((v4su)(st == SPL(0.0f)) & ((v4su){0u, 0u, ~0u, 0u})), SPL(1.0f), st);
#if defined(__ARM_NEON)
    /* (lane stores from the NEON registers, the colour narrowed there: each lane moved to the integer side first
       waits for the NEON pipeline, and the vertices after a batch's last group of four made eleven such moves each) */
    uint32x4_t c = vandq_u32(vreinterpretq_u32_f32((float32x4_t)rgba), vdupq_n_u32(0xFFu));
    uint16x4_t c16 = vmovn_u32(c);
    uint8x8_t c8 = vmovn_u16(vcombine_u16(c16, c16));
    uint8_t *p = b;
    __asm__ volatile("vst1.32 {%e1[0]}, [%0], %4\n\tvst1.32 {%e1[1]}, [%0], %4\n\tvst1.32 {%f1[0]}, [%0], %4\n\t"
                     "vst1.32 {%f1[1]}, [%0], %4\n\tvst1.32 {%e2[0]}, [%0], %4\n\tvst1.32 {%e2[1]}, [%0], %4\n\t"
                     "vst1.32 {%f2[0]}, [%0], %4\n\tvst1.32 {%P3[0]}, [%0]"
                     : "+r"(p) : "w"(pos), "w"(st), "w"(c8), "r"(16) : "memory");
#else
    v4su c = (v4su)rgba & 0xFFu;
    uint32_t col = c[0] | c[1] << 8 | c[2] << 16 | c[3] << 24;
    { __typeof__(pos[0]) e_ = pos[0]; memcpy(b, &e_, 4); } { __typeof__(pos[0]) e_ = pos[1]; memcpy(b + 16, &e_, 4); } { __typeof__(pos[0]) e_ = pos[2]; memcpy(b + 32, &e_, 4); } { __typeof__(pos[0]) e_ = pos[3]; memcpy(b + 48, &e_, 4); }
    { __typeof__(st[0]) e_ = st[0]; memcpy(b + 64, &e_, 4); } { __typeof__(st[0]) e_ = st[1]; memcpy(b + 80, &e_, 4); } { __typeof__(st[0]) e_ = st[2]; memcpy(b + 96, &e_, 4); }
    memcpy(b + 112, &col, 4);
#endif
    memcpy(b + 128, &f, 4);
}
static inline void hv_put(uint8_t *o, v4sf pos, v4sf st, v4sf rgba, uint32_t fogw) {
    uint32_t f = ((fogw >> 4) & 0xFFu) | ((fogw >> 15) & 1u) << 8;   /* fog; the ADC bit (no triangle drawn by this
                                                                         vertex: the outlines' facing test) */
    /* (a q of 0 taken as 1, as the GS thread's path) */
    st = SEL(((v4su)(st == SPL(0.0f)) & ((v4su){0u, 0u, ~0u, 0u})), SPL(1.0f), st);
#if defined(__ARM_NEON)
    /* (all on the NEON side: a lane moved to the integer side waits for the NEON pipeline) */
    uint32x4_t c = vandq_u32(vreinterpretq_u32_f32((float32x4_t)rgba), vdupq_n_u32(0xFFu));
    uint16x4_t c16 = vmovn_u32(c);
    uint8x8_t c8 = vmovn_u16(vcombine_u16(c16, c16));
    vst1q_f32((float *)o, (float32x4_t)pos);
    vst1_f32((float *)(o + 16), vget_low_f32((float32x4_t)st));
    vst1q_lane_f32((float *)(o + 24), (float32x4_t)st, 2);
    vst1_lane_u32((uint32_t *)(o + 28), vreinterpret_u32_u8(c8), 0);
#else
    v4su c = (v4su)rgba & 0xFFu;
    uint32_t col = c[0] | c[1] << 8 | c[2] << 16 | c[3] << 24;
    memcpy(o, &pos, 16);
    memcpy(o + 16, &st, 12);
    memcpy(o + 28, &col, 4);
#endif
    memcpy(o + 32, &f, 4);
}
"""
