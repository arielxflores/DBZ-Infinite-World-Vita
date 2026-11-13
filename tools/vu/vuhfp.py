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
    def kx(kind, kv, r):
        return ('%d' % kv) if kind == 'fix' else ('(k + %d)' % r if kind == 'loop' else '(n - %d)' % (back - r))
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
                    pos = 'hv_scaled(%s, %s)' % (xv, pv)
                else:
                    pos = 'VSETU(%s, 3, 0x3f800000u)' % gn.ex(form[1])
                fog = ('VLANEU(%s, 3)' % gn.ex(fg[1])) if isinstance(fg, tuple) else gn.ex(fg)
            elif role == 'rgba':
                rgba = gn.ex(x)
            else:
                st = gn.ex(x)
        if st is None:
            st = 'SPL(0.0f)'
        stores = ['STQ(VUMEM(top + %d + 3 * %s), %s);' % (b, gn.vk(0), gn.ex(bA.slots[b][kv])) for b in others]
        lines = gn.lines + stores + ['hv_put(out + 36 * %s, %s, %s, %s, %s);' % (gn.vk(0), pos, st, rgba, fog)]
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
                            pos = ['(%s * %s)' % (xv.comp(c), pv.comp(3)) for c in range(3)] + [pv.comp(3)]
                        else:
                            xv = sg.ex(form[1])
                            pos = [xv.comp(c) for c in range(3)] + ['SPL(1.0f)']
                        if isinstance(fg, tuple):
                            fog = '((v4su)%s)' % sg.ex(fg[1]).comp(3)
                        else:
                            fog = sg.ex(fg).vec()
                    elif role == 'rgba':
                        v = sg.ex(x)
                        rgba = [v.comp(c) for c in range(4)]
                    else:
                        v = sg.ex(x)
                        st = [v.comp(c) for c in range(3)]
                if st is None:
                    st = ['SPL(0.0f)'] * 3
                for b in others:
                    v = sg.ex(bA.slots[b][kv])
                    sg.store4(['(vb + 16u * (%d + 3 * %s))' % (b, sg.vidx(0, l)) for l in range(4)], v)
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
    L = []
    w = L.append
    w('static uint32_t %s(uint8_t *out) {' % name)
    w('    uint32_t top = gVu1.top & 0x3FFu;')
    w('    uint32_t n = ld32(VUMEM(top) + 4) & 0xFFFFu;')
    # (the native loop wants a whole period twice over, its clipping decisions read the vertices before; the fast
    # path only each vertex's own values: the first vertices and the last ones are enough)
    w('    if (n < %d || n > 96) return 0;' % max(front + back, 1))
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
    for r_, v in g['assume'].items():
        w('    if (gVu1.vi[%d] != %d) return 0;' % (r_, v))
    for l in pre_lines:
        w('    ' + l)
    ends = ['%d + 3 * n' % b for b in slots] + ['%d + 3 * n' % (1 + 3)]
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
    w('    if (!hv_tag_ok(%s, n, 0x%xu)) return 0;' % (tv, layout))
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
            if soa:
                w('    {')
                for l in soa[0]: w('    ' + l)
                w('    if (g_vu_soa && top + span <= 1024u)')
                w('    for (; k + %d <= n - %d; k += %d) {' % (4 * P, back, 4 * P))
                for l in soa[1]: w('        ' + l)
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
    for l in gf.lines + fl + gl.lines + ol:
        w('    ' + l)
    w('    return %du;' % g['next'])
    w('}')
    return name, L, layout

PRELUDE = r"""
/* ---- the homogeneous fast path (tools/vu/vuhfp.py): one vertex as the GS thread takes it (36 bytes: x y z w
   before the division, s t q, r g b a, fog) ---- */
int hv_tag_ok(v4sf tag, uint32_t n, uint32_t layout);   /* gs_vu1.c */
/* x y z of the XYZ register (some of them divided by w already), and w: what the GPU divides by w again */
static inline v4sf hv_scaled(v4sf x, v4sf p) {
    v4sf w = BC(p, 3);
    return VSETU(x * w, 3, ((v4su)p)[3]);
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
    memcpy(o + 32, &f[0], 4);
    memcpy(o + 32 + stride, &f[1], 4);
    memcpy(o + 32 + 2 * stride, &f[2], 4);
    memcpy(o + 32 + 3 * stride, &f[3], 4);
#endif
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
