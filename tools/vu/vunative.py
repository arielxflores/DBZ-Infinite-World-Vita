#!/usr/bin/env python3
"""VU1 programs to native code: the batch loops without the VU's software pipelining.

    python3 tools/vu/vunative.py SLUS_218.42 gen-usa/vu1_native.c [hash prefix ...]

The game's VU1 programs (the triangle strip / list family: transform, perspective, clipping flags, colour, fog,
toon shading, outlines) are written as software pipelines: one loop iteration finishes one vertex while it
transforms the next and loads the one after, with the clipping flags of the last three vertices on their way
through the flag pipeline. tools/vu/vurecomp.py turns that into C instruction by instruction: correct, but the
Vita's CPU then carries the pipeline (thirty vector registers, three flag transfers a vertex) and runs about
three hundred cycles a vertex.

Here a batch (one MSCNT: a header quadword at TOP, then the vertices) is executed symbolically, with the same
operations vurecomp emits (so the results are the same to the bit): the float registers become a graph of
vector operations, the integer registers stay numbers (or affine in TOP and the vertex count N, or graph nodes
when they come from data). Branches on data (the clipping tests, the outline's facing test) are explored both
ways and joined again with selects; a path into the clipper (a BAL) makes the batch fall back to the compiled
program. What each vertex stores is then one expression per output quadword, the same for every vertex: that
becomes a plain loop of native code (gen-usa/vu1_native.c), with the clipping decisions done ahead in a first
pass so that a batch that needs the clipper is handed to the compiled program before anything is written.

Only the batch continuations (MSCNT after an end) are made native; the set-up calls (MSCAL 0 / 8) stay with the
compiled programs.
"""
import os, re, sys
sys.path.insert(0, os.path.dirname(__file__))
import vurecomp
import vusoa
import vuhfp

class Unsup(Exception):
    pass

class NeedAssume(Exception):
    """a branch on batch-level data (the header's flags): the run needs to be told which way"""
    pass

# ------------------------------------------------------------------------------------------------ graph nodes
class Node:
    __slots__ = ('i', 'kind', 'tmpl', 'args', 'typ', 'key')
    def __repr__(self):
        return 'N%d' % self.i

_tab = {}
_all = []

def node(kind, tmpl, args=(), typ='v', key=None):
    k = (kind, tmpl, tuple(a.i for a in args), typ, key)
    n = _tab.get(k)
    if n is None:
        n = Node()
        n.i = len(_all); n.kind = kind; n.tmpl = tmpl; n.args = tuple(args); n.typ = typ; n.key = key
        _tab[k] = n
        _all.append(n)
    return n

SELMASK = {}   # SEL template -> lane mask (x = 8 ... w = 1)

def op(tmpl, args, typ='v'):
    # small simplifications
    m = SELMASK.get(tmpl)
    if m is not None:
        if m == 15:
            return args[0]
        if args[0] is args[1]:
            return args[0]
        inner = args[1]
        while True:
            if inner.kind == 'op' and SELMASK.get(inner.tmpl) is not None and (SELMASK[inner.tmpl] & ~m) == 0:
                inner = inner.args[1]      # lanes the outer select replaces anyway
                continue
            mv = re.match(r'^VSETU\(\{0\}, (\d), \{1\}\)$', inner.tmpl) if inner.kind == 'op' else None
            if mv:
                lb = 8 >> int(mv.group(1))
                if lb & m:
                    inner = inner.args[0]   # the lane set there is replaced too
                    continue
                # the lane stays: the select inside, the lane store outside
                return op(inner.tmpl, (op(tmpl, (args[0], inner.args[0]), typ), inner.args[1]), typ)
            break
        args = (args[0], inner)
    if tmpl == 'CSELV({0}, {1}, {2})' and args[1] is args[2]:
        return args[1]
    mm = re.match(r'^VSETU\(\{0\}, (\d), \{1\}\)$', tmpl)
    if mm:
        lb = 8 >> int(mm.group(1))
        v = args[0]
        while v.kind == 'op' and SELMASK.get(v.tmpl) is not None and (SELMASK[v.tmpl] | lb) == 15:
            v = v.args[0]      # the select's other lanes are all replaced
        args = (v, args[1])
    if tmpl == '(({0} + {1}) & 0xFFFFu)':
        if args[0].kind == 'cint' and args[0].key == 0 and args[1].typ == 'i':
            return args[1]
        if args[1].kind == 'cint' and args[1].key == 0 and args[0].typ == 'i':
            return args[0]
    return node('op', tmpl, args, typ)

def cint(v):
    return node('cint', None, (), 'i', v & 0xFFFFFFFF)

VF0 = node('const', 'VF0', (), 'v')
TRUE = cint(1)

# ------------------------------------------------------------------------------------------------ integers
TOP0, N0 = 600, 9   # the concrete TOP and vertex count of a run (values are kept affine in them)

class IV:
    """a VI register: concrete (val, and aff = (c, t, n): c + t TOP + n N) or a graph node"""
    __slots__ = ('val', 'aff', 'node')
    def __init__(self, val=None, aff=None, nd=None):
        self.val, self.aff, self.node = val, aff, nd
    def conc(self):
        return self.node is None
    def __eq__(self, o):
        return isinstance(o, IV) and self.val == o.val and self.aff == o.aff and self.node is o.node
    def __hash__(self):
        return hash((self.val, self.aff, self.node.i if self.node else -1))

def ivc(c, t=0, n=0):
    return IV((c + t * TOP0 + n * N0) & 0xFFFF, (c, t, n))

def ivnode(x):
    if x.node is not None:
        return x.node
    c, t, n = x.aff
    if t == 0 and n == 0:
        return cint(c & 0xFFFF)
    return node('aff', None, (), 'i', (c, t, n))

def ivfrom(n):
    if n.kind == 'aff':
        c, t, nn = n.key
        return ivc(c, t, nn)
    if n.kind == 'cint':
        return ivc(n.key & 0xFFFF)
    return IV(nd=n)

def iadd(a, b):
    if a.conc() and b.conc():
        return IV((a.val + b.val) & 0xFFFF, (a.aff[0] + b.aff[0], a.aff[1] + b.aff[1], a.aff[2] + b.aff[2]))
    return IV(nd=op('(({0} + {1}) & 0xFFFFu)', (ivnode(a), ivnode(b)), 'i'))

def isub(a, b):
    if a.conc() and b.conc():
        return IV((a.val - b.val) & 0xFFFF, (a.aff[0] - b.aff[0], a.aff[1] - b.aff[1], a.aff[2] - b.aff[2]))
    return IV(nd=op('(({0} - {1}) & 0xFFFFu)', (ivnode(a), ivnode(b)), 'i'))

def ibit(a, b, sym):
    if a.conc() and b.conc() and a.aff[1:] == (0, 0) and b.aff[1:] == (0, 0):
        v = (a.val & b.val) if sym == '&' else (a.val | b.val)
        return ivc(v)
    return IV(nd=op('({0} %s {1})' % sym, (ivnode(a), ivnode(b)), 'i'))

# ------------------------------------------------------------------------------------------------ state
class State:
    def __init__(self):
        self.vf = [None] * 32
        self.vi = [None] * 16
        self.acc = None
        self.I = None
        self.q = None
        self.qp = None
        self.qready = None
        self.clip = []          # (issue cycle, group node), newest last
        self.clip_init = None   # older history (24-bit node)
        self.mac = []           # (cycle, node)
        self.mac_init = None
        self.mem = {}
        self.cyc = 0
        self.pc = 0
        self.kicks = []         # (address key, number of stores before it)
        self.nstores = 0
        self.rc = TRUE          # the path's condition relative to the fork it came from
        self.ended = None       # the next entry after the end

    def copy(self):
        s = State.__new__(State)
        s.vf = list(self.vf); s.vi = list(self.vi); s.acc = self.acc; s.I = self.I
        s.q = self.q; s.qp = self.qp; s.qready = self.qready
        s.clip = list(self.clip); s.clip_init = self.clip_init
        s.mac = list(self.mac); s.mac_init = self.mac_init
        s.mem = dict(self.mem); s.cyc = self.cyc; s.pc = self.pc
        s.kicks = list(self.kicks); s.nstores = self.nstores; s.rc = self.rc; s.ended = self.ended
        return s

def initial_state(pc, flags, assume=None):
    s = State()
    s.vf[0] = VF0
    for r in range(1, 32):
        s.vf[r] = node('reg', 'V%d' % r, (), 'v', 'V%d' % r)
    s.vi[0] = ivc(0)
    for r in range(1, 16):
        s.vi[r] = ivc(assume[r]) if assume and r in assume else IV(nd=node('reg', 'i%d' % r, (), 'i', 'i%d' % r))
    s.acc = node('reg', 'ACC', (), 'v', 'ACC')
    s.I = node('reg', 'I', (), 'f', 'I')
    s.q = node('reg', 'Q', (), 'f', 'Q')
    s.clip_init = node('reg', 'CH', (), 'i', 'CH')
    s.mac_init = node('reg', 'MAC', (), 'i', 'MAC')
    s.pc = pc
    s.flags = flags
    return s

# memory: keys are (c, t, n): c + t TOP + n N (t = n = 0: absolute, c modulo 1024)
def mkey(x):
    if not x.conc():
        raise Unsup('address from data')
    c, t, n = x.aff
    if t == 0 and n == 0:
        return (c & 0x3FF, 0, 0)
    if t != 1:
        raise Unsup('address %s' % (x.aff,))
    return (c, t, n)

HEADER = (0, 1, 0)

def mread(s, k):
    v = s.mem.get(k)
    if v is None:
        v = node('mem', None, (), 'v', k)
    return v

def lane_int(s, k, lane):
    v = s.mem.get(k)
    if v is None:
        if k == HEADER:
            if lane == 1:
                return ivc(0, 0, 1)               # the vertex count
            if lane == 0:
                return IV(nd=node('hdr', None, (), 'i', 'x'))   # the flags (branches on them: assumptions)
        v = node('mem', None, (), 'v', k)
    # stores of integers into the lane: forward them
    w = v
    while w.kind == 'op' and w.tmpl.startswith('VSETU('):
        if w.tmpl == 'VSETU({0}, %d, {1})' % lane:
            return ivfrom(w.args[1])
        w = w.args[0]
    return IV(nd=op('(VLANEU({0}, %d) & 0xFFFFu)' % lane, (v,), 'i'))

MASKS = {m: vurecomp.mask_const(m).replace('{', '{{').replace('}', '}}') for m in range(16)}

def dsimp(v, d):
    """v where only the lanes in d (x = 8 ... w = 1) are used: selects and lane stores that do not reach them,
    skipped"""
    while v.kind == 'op':
        m = SELMASK.get(v.tmpl)
        if m is not None:
            if d & ~m == 0:
                v = v.args[0]
                continue
            if d & m == 0:
                v = v.args[1]
                continue
            break
        mv = re.match(r'^VSETU\(\{0\}, (\d), \{1\}\)$', v.tmpl)
        if mv and not (d & (8 >> int(mv.group(1)))):
            v = v.args[0]
            continue
        break
    return v
for _m in range(16):
    SELMASK['SEL(%s, {0}, {1})' % MASKS[_m]] = _m

def commit(old, new, m):
    if m == 15:
        return new
    if m == 0:
        return old
    return op('SEL(%s, {0}, {1})' % MASKS[m], (dsimp(new, m), dsimp(old, 15 & ~m)))

# ------------------------------------------------------------------------------------------------ the program
class Sym:
    def __init__(self, prog):
        self.p = prog
        prog.analyse()
        prog.pipelines()
        self.liveness()

    # ---- liveness (VI exact, VF whole registers, ACC): what a later instruction may read
    def du(self, pc):
        p = self.p
        lo, hi = p.at(pc)
        uf, df, ui, di = set(), set(), set(), set()
        uacc = dacc = False
        if hi != 0x2FF:
            dest = (hi >> 21) & 15
            ft, fs, fd = (hi >> 16) & 31, (hi >> 11) & 31, (hi >> 6) & 31
            opc, bc = hi & 0x3F, hi & 3
            uf |= {fs, ft}
            if opc < 0x3C:
                if opc in (0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x21, 0x23, 0x25, 0x27, 0x29, 0x2D, 0x2E):
                    uacc = True
                if dest:
                    if dest == 15:
                        df.add(fd)
                    else:
                        uf.add(fd)   # (partial writes keep the rest)
            else:
                sp = (fd << 2) | bc
                if sp in (0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x21, 0x23, 0x25, 0x27, 0x29, 0x2D):
                    uacc = True
                if 0x10 <= sp <= 0x17 or sp == 0x1D:
                    uf.discard(ft)
                    if dest == 15: df.add(ft)
                    else: uf.add(ft)
                elif sp not in (0x1F, 0x2F) and dest:
                    if dest == 15: dacc = True
                    else: uacc = True
        if not (hi & 0x80000000) and lo != 0x8000033C:
            lop = lo >> 25
            it, is_, id_ = (lo >> 16) & 31, (lo >> 11) & 31, (lo >> 6) & 31
            ld = (lo >> 21) & 15
            def wf(r):
                if ld == 15: df.add(r)
                else: uf.add(r)
            if lop == 0x00: ui.add(is_ & 15); wf(it)
            elif lop == 0x01: ui.add(it & 15); uf.add(is_)
            elif lop == 0x04: ui.add(is_ & 15); di.add(it & 15)
            elif lop == 0x05: ui |= {is_ & 15, it & 15}
            elif lop in (0x08, 0x09): ui.add(is_ & 15); di.add(it & 15)
            elif lop in (0x10, 0x12, 0x13): di.add(1)
            elif lop == 0x1C: di.add(it & 15)
            elif lop in (0x14, 0x16, 0x17): di.add(it & 15 if lop != 0x14 else 1)
            elif lop in (0x18, 0x1A, 0x1B): ui.add(is_ & 15); di.add(it & 15)
            elif lop == 0x21: di.add(it & 15)
            elif lop == 0x24: ui.add(is_ & 15)
            elif lop == 0x25: ui.add(is_ & 15); di.add(it & 15)
            elif lop in (0x28, 0x29): ui |= {it & 15, is_ & 15}
            elif lop in (0x2C, 0x2D, 0x2E, 0x2F): ui.add(is_ & 15)
            elif lop == 0x40:
                f = lo & 0x3F
                if f in (0x30, 0x31, 0x34, 0x35): ui |= {is_ & 15, it & 15}; di.add(id_ & 15)
                elif f == 0x32: ui.add(is_ & 15); di.add(it & 15)
                elif f >= 0x3C:
                    sp = (id_ << 2) | (lo & 3)
                    # (saves and restores through the stack register vi14 (the clipper's) are transparent: a
                    # save does not read what is saved, a restore does not make a new value)
                    if sp in (0x30, 0x31): uf.add(is_); wf(it)
                    elif sp in (0x34, 0x36):
                        ui.add(is_ & 15); di.add(is_ & 15)
                        if (is_ & 15) != 14: wf(it)
                    elif sp in (0x35, 0x37):
                        ui.add(it & 15); di.add(it & 15)
                        if (it & 15) != 14: uf.add(is_)
                    elif sp in (0x38, 0x3A): uf |= {is_, it}
                    elif sp == 0x39: uf.add(it)
                    elif sp == 0x3C: uf.add(is_); di.add(it & 15)
                    elif sp == 0x3D: ui.add(is_ & 15); wf(it)
                    elif sp == 0x3E:
                        ui.add(is_ & 15)
                        if (is_ & 15) != 14: di.add(it & 15)
                    elif sp == 0x3F:
                        ui.add(is_ & 15)
                        if (is_ & 15) != 14: ui.add(it & 15)
                    elif sp == 0x64: wf(it)
                    elif sp in (0x68, 0x69): di.add(it & 15)
                    elif sp == 0x6C: ui.add(is_ & 15)
        uf.discard(0); df.discard(0); ui.discard(0); di.discard(0)
        return uf, df, ui, di, uacc, dacc

    def liveness(self):
        p = self.p
        pcs = list(range(p.start, p.end()))
        entries = set(p.entries) | {p.start}
        # returns: a JR goes back to the BALs whose subroutine reaches it
        def lop(pc):
            lo, hi = p.at(pc)
            return None if hi & 0x80000000 else lo >> 25
        jr_rets = {}
        for b in pcs:
            if lop(b) != 0x21:
                continue
            k = p.lower_kind(b)
            todo, seen = [k[1]], set()
            while todo:
                x = todo.pop()
                if x in seen or not p.inside(x):
                    continue
                seen.add(x)
                o = lop(x)
                if o in (0x24, 0x25):
                    jr_rets.setdefault(x, set()).add(b + 2)
                    continue
                if p.at(x)[1] & 0x40000000:
                    continue
                kk = p.lower_kind(x)
                if o == 0x21:
                    todo.append(x + 2)          # (a nested call comes back after its delay slot)
                elif kk and kk[0] == 'branch':
                    todo.append(kk[1])          # (the delay slot is never a branch)
                    if not kk[3]:
                        todo.append(x + 2)
                else:
                    todo.append(x + 1)
        succ = {}
        for pc in pcs:
            lo, hi = p.at(pc)
            prev = pc - 1
            s = set()
            if hi & 0x40000000:
                s = {pc + 1}
            elif prev >= p.start and p.at(prev)[1] & 0x40000000:
                s = set(entries)     # after an end: any entry may come next
            elif prev >= p.start and not (p.at(prev)[1] & 0x80000000) and (p.at(prev)[0] >> 25) in (0x24, 0x25):
                s = set(jr_rets.get(prev, set()))
            else:
                k = p.lower_kind(prev) if prev >= p.start else None
                if k and k[0] == 'branch':
                    s.add(k[1])
                    if not k[3]:
                        s.add(pc + 1)
                else:
                    s.add(pc + 1)
            succ[pc] = {t for t in s if p.inside(t)}
        info = {pc: self.du(pc) for pc in pcs}
        livein = {pc: (frozenset(), frozenset(), False) for pc in pcs}
        changed = True
        while changed:
            changed = False
            for pc in reversed(pcs):
                lf, li, la = set(), set(), False
                for t in succ[pc]:
                    if t in livein:
                        a, b, c = livein[t]
                        lf |= a; li |= b; la = la or c
                uf, df, ui, di, uacc, dacc = info[pc]
                nf = frozenset((lf - df) | uf)
                ni = frozenset((li - di) | ui)
                na = (la and not dacc) or uacc
                if (nf, ni, na) != livein[pc]:
                    livein[pc] = (nf, ni, na)
                    changed = True
        self.livein = livein
        self.entry_live = (frozenset().union(*[livein[e][0] for e in entries if e in livein]),
                           frozenset().union(*[livein[e][1] for e in entries if e in livein]),
                           any(livein[e][2] for e in entries if e in livein))

    # ---- one instruction
    def step(self, s):
        """executes the instruction at s.pc (and, for a branch, its delay slot); returns None, or
        ('fork', cond, target) for a branch on data (the delay slot done), or 'end', or 'fallback'"""
        p = self.p
        pc = s.pc
        if not p.inside(pc):
            raise Unsup('outside the program at %d' % pc)
        lo, hi = p.at(pc)
        br = self.instr(s, pc)
        if hi & 0x40000000:    # end: the delay slot, then the next entry
            if br and br[0] == 'bal':
                raise Unsup('BAL with E')
            if p.inside(pc + 1):
                b2 = self.instr(s, pc + 1)
                if b2:
                    raise Unsup('branch after E')
            s.ended = (pc + 2) & 0x7FF
            return 'end'
        if not br:
            s.pc = pc + 1
            return None
        kind = br[0]
        if kind == 'bal':
            return 'fallback'
        # the delay slot
        if p.inside(pc + 1):
            lo2, hi2 = p.at(pc + 1)
            b2 = self.instr(s, pc + 1)
            if b2:
                raise Unsup('branch in a delay slot at %d' % (pc + 1))
            if hi2 & 0x40000000:
                raise Unsup('E in a delay slot')
        if kind == 'go':
            s.pc = br[1]
            return None
        if kind == 'cond':
            c, tgt = br[1], br[2]
            if isinstance(c, bool):
                s.pc = tgt if c else pc + 2
                return None
            return ('fork', c, tgt)
        raise Unsup(kind)

    def instr(self, s, pc):
        p = self.p
        lo, hi = p.at(pc)
        s.cyc += 1
        if s.qp is not None and s.qready is not None and s.cyc >= s.qready:
            s.q = s.qp
            s.qready = None
        if hi & 0x80000000:
            s.I = node('fconst', None, (), 'f', lo)
        # upper: its result, committed after the lower
        ucommit = self.upper(s, pc)
        br = self.lower(s, pc)
        if ucommit:
            name, val = ucommit
            if name == 'ACC':
                s.acc = val
            else:
                s.vf[int(name[1:])] = val
        return br

    TOK = re.compile(r'\b(V\d+|ACC|Q_|I)\b')

    def rd(self, s, name):
        if name == 'ACC': return s.acc
        if name == 'Q_': return s.q
        if name == 'I': return s.I
        r = int(name[1:])
        return s.vf[r]

    def templ(self, s, expr, extra=None):
        expr = expr.replace('{', '{{').replace('}', '}}')
        args = []
        def rep(m):
            nm = m.group(1)
            if nm == 'r' and extra is not None:
                args.append(extra)
            else:
                args.append(self.rd(s, nm))
            return '{%d}' % (len(args) - 1)
        t = self.TOK.sub(rep, expr)
        return t, args

    def upper(self, s, pc):
        p = self.p
        lo, hi = p.at(pc)
        if hi == 0x2FF:
            return None
        code, comm = p.upper(pc)
        r = None
        dest = (hi >> 21) & 15
        for line in code:
            if line.startswith('r = '):
                expr = line[4:-1]
                t, a = self.templ(s, expr)
                if 'SH(' not in expr and dest:
                    # lane-wise: each operand only matters in the lanes kept (a broadcast operand in its lane)
                    ex2 = expr.replace('{', '{{').replace('}', '}}')
                    dem = []
                    for mm in self.TOK.finditer(ex2):
                        tail = re.match(r', (\d)\)', ex2[mm.end():])
                        dem.append((8 >> int(tail.group(1))) if tail else dest)   # (a broadcast operand: its lane)
                    a = [dsimp(x, dm) if x.typ == 'v' else x for x, dm in zip(a, dem)]
                r = op(t, a)
            elif line.startswith('CH_ = CH_ << 6 | CLIPF('):
                m = re.match(r'CH_ = CH_ << 6 \| CLIPF\((\w+), (\w+)\);', line)
                g = op('CLIPF({0}, {1})', (self.rd(s, m.group(1)) if m.group(1) != 'VF0' else VF0,
                                           self.rd(s, m.group(2)) if m.group(2) != 'VF0' else VF0), 'i')
                s.clip.append((s.cyc, g))
            elif line.startswith('{ Reg t_;'):
                pass   # (MAC flags: below, for every flag-making instruction)
            else:
                raise Unsup('upper line %r' % line)
        if r is not None and p.is_fmac(pc):
            dest = (hi >> 21) & 15
            opc = hi & 0x3F
            sp = (((hi >> 6) & 31) << 2) | (hi & 3)
            m = 0xE if (opc == 0x2E or (opc >= 0x3C and sp == 0x2E)) else dest
            s.mac.append((s.cyc, op('MACF({0}, %d)' % m, (r,), 'i')))
        if not comm:
            return None
        if len(comm) != 1:
            raise Unsup('commits %r' % comm)
        mm = re.match(r'^(V\d+|ACC) = (.*);$', comm[0])
        if not mm:
            raise Unsup('commit %r' % comm[0])
        dst, rhs = mm.group(1), mm.group(2)
        if rhs == 'r':
            return (dst, r)
        args = []
        def rep(m2):
            nm = m2.group(1)
            args.append(r if nm == 'r' else self.rd(s, nm))
            return '{%d}' % (len(args) - 1)
        t = re.sub(r'\b(r|V\d+|ACC)\b', rep, rhs.replace('{', '{{').replace('}', '}}'))
        return (dst, op(t, args))

    # visible flags: the clipping groups issued at least four instructions ago (newest first)
    def clip_groups(self, s):
        vis = [g for (c, g) in s.clip if c <= s.cyc - 4]
        vis.reverse()
        out = vis[:4]
        k = 0
        while len(out) < 4:
            out.append(op('(({0} >> %d) & 0x3Fu)' % (6 * k), (s.clip_init,), 'i'))
            k += 1
        return out

    def clip_expr(self, s, need):
        g = self.clip_groups(s)
        parts, args = [], []
        for j in range(4):
            if j in need:
                args.append(g[j])
                parts.append('({%d} << %d)' % (len(args) - 1, 6 * j))
        if not parts:
            return '0u', args
        return '(' + ' | '.join(parts) + ')', args

    def mac_vis(self, s):
        vis = [g for (c, g) in s.mac if c <= s.cyc - 4]
        return vis[-1] if vis else s.mac_init

    def lower(self, s, pc):
        p = self.p
        lo, hi = p.at(pc)
        if hi & 0x80000000 or lo == 0x8000033C:
            return None
        lop = lo >> 25
        it, is_, id_ = (lo >> 16) & 31, (lo >> 11) & 31, (lo >> 6) & 31
        ld = (lo >> 21) & 15
        LD = [c for c in range(4) if (ld >> (3 - c)) & 1]
        imm11 = ((lo & 0x7FF) ^ 0x400) - 0x400
        imm15 = ((lo >> 10) & 0x7800) | (lo & 0x7FF)
        tgt = (pc + 1 + imm11) & 0x7FF
        link = (pc + 2) & 0x7FF
        vi = s.vi
        def setvi(r, v):
            if r & 15:
                vi[r & 15] = v
        def load_q(reg, k):
            if reg and ld:
                s.vf[reg] = commit(s.vf[reg], mread(s, k), ld)
        def store_q(reg, k):
            if not ld:
                return
            v = s.vf[reg]
            s.mem[k] = v if ld == 15 else op('SEL(%s, {0}, {1})' % MASKS[ld], (v, mread(s, k)))
            s.nstores += 1
        if lop == 0x00:
            load_q(it, mkey(iadd(vi[is_ & 15], ivc(imm11))))
        elif lop == 0x01:
            store_q(is_, mkey(iadd(vi[it & 15], ivc(imm11))))
        elif lop == 0x04:
            k = mkey(iadd(vi[is_ & 15], ivc(imm11)))
            for c in LD: setvi(it, lane_int(s, k, c))
        elif lop == 0x05:
            k = mkey(iadd(vi[is_ & 15], ivc(imm11)))
            for c in LD:
                s.mem[k] = op('VSETU({0}, %d, {1})' % c, (mread(s, k), ivnode(vi[it & 15])))
                s.nstores += 1
        elif lop == 0x08: setvi(it, iadd(vi[is_ & 15], ivc(imm15)))
        elif lop == 0x09: setvi(it, isub(vi[is_ & 15], ivc(imm15)))
        elif lop == 0x10:
            t, a = self.clip_expr(s, {0, 1, 2, 3})
            setvi(1, IV(nd=op('(%s == 0x%xu)' % (t, lo & 0xFFFFFF), a, 'i')))
        elif lop == 0x11:
            s.clip = []
            s.clip_init = cint(lo & 0xFFFFFF)
        elif lop == 0x12:
            m = lo & 0xFFFFFF
            need = {j for j in range(4) if (m >> (6 * j)) & 0x3F}
            t, a = self.clip_expr(s, need)
            setvi(1, IV(nd=op('((%s & 0x%xu) != 0)' % (t, m), a, 'i')))
        elif lop == 0x13:
            m = lo & 0xFFFFFF
            need = {j for j in range(4) if ((m >> (6 * j)) & 0x3F) != 0x3F}
            t, a = self.clip_expr(s, need)
            setvi(1, IV(nd=op('(((%s | 0x%xu) & 0xFFFFFFu) == 0xFFFFFFu)' % (t, m), a, 'i')))
        elif lop == 0x1C:
            t, a = self.clip_expr(s, {0, 1})
            setvi(it, IV(nd=op('(%s & 0xFFFu)' % t, a, 'i')))
        elif lop in (0x14, 0x15, 0x16, 0x17):
            raise Unsup('status flags at %d' % pc)
        elif lop in (0x18, 0x1A, 0x1B):
            mac = self.mac_vis(s)
            t = {0x18: '((({0} & 0xFFFFu) == {1}) ? 1u : 0u)', 0x1A: '({0} & 0xFFFFu & {1})', 0x1B: '(({0} & 0xFFFFu) | {1})'}[lop]
            setvi(it, IV(nd=op(t, (mac, ivnode(vi[is_ & 15])), 'i')))
        elif lop == 0x20: return ('go', tgt)
        elif lop == 0x21: return ('bal', tgt)
        elif lop in (0x24, 0x25): raise Unsup('jr at %d' % pc)
        elif lop in (0x28, 0x29, 0x2C, 0x2D, 0x2E, 0x2F):
            a = vi[it & 15] if lop in (0x28, 0x29) else None
            b = vi[is_ & 15]
            if (a is None or a.conc()) and b.conc():
                sb = b.val - 0x10000 if b.val & 0x8000 else b.val
                c = {0x28: lambda: a.val == b.val, 0x29: lambda: a.val != b.val, 0x2C: lambda: sb < 0,
                     0x2D: lambda: sb > 0, 0x2E: lambda: sb <= 0, 0x2F: lambda: sb >= 0}[lop]()
                return ('cond', bool(c), tgt)
            if lop in (0x28, 0x29):
                t = '({0} == {1})' if lop == 0x28 else '({0} != {1})'
                cn = op(t, (ivnode(a), ivnode(b)), 'i')
            else:
                t = {0x2C: '((int16_t){0} < 0)', 0x2D: '((int16_t){0} > 0)', 0x2E: '((int16_t){0} <= 0)', 0x2F: '((int16_t){0} >= 0)'}[lop]
                cn = op(t, (ivnode(b),), 'i')
            return ('cond', cn, tgt)
        elif lop == 0x40:
            f = lo & 0x3F
            if f < 0x3C:
                if f == 0x30: setvi(id_, iadd(vi[is_ & 15], vi[it & 15]))
                elif f == 0x31: setvi(id_, isub(vi[is_ & 15], vi[it & 15]))
                elif f == 0x32:
                    imm5 = (((lo >> 6) & 31) ^ 16) - 16
                    setvi(it, iadd(vi[is_ & 15], ivc(imm5)))
                elif f == 0x34: setvi(id_, ibit(vi[is_ & 15], vi[it & 15], '&'))
                elif f == 0x35: setvi(id_, ibit(vi[is_ & 15], vi[it & 15], '|'))
                else: raise Unsup('lower 40/%02x' % f)
            else:
                sp = (id_ << 2) | (lo & 3)
                fsf, ftf = (lo >> 21) & 3, (lo >> 23) & 3
                if sp == 0x30:
                    if it and ld: s.vf[it] = commit(s.vf[it], s.vf[is_], ld)
                elif sp == 0x31:
                    if it and ld: s.vf[it] = commit(s.vf[it], op('SH({0}, 1, 2, 3, 0)', (s.vf[is_],)), ld)
                elif sp == 0x34:
                    load_q(it, mkey(vi[is_ & 15])); setvi(is_, iadd(vi[is_ & 15], ivc(1)))
                elif sp == 0x35:
                    store_q(is_, mkey(vi[it & 15])); setvi(it, iadd(vi[it & 15], ivc(1)))
                elif sp == 0x36:
                    setvi(is_, isub(vi[is_ & 15], ivc(1))); load_q(it, mkey(vi[is_ & 15]))
                elif sp == 0x37:
                    setvi(it, isub(vi[it & 15], ivc(1))); store_q(is_, mkey(vi[it & 15]))
                elif sp == 0x38:
                    s.qp = op('VDIV({0}, %d, {1}, %d)' % (fsf, ftf), (s.vf[is_], s.vf[it]), 'f'); s.qready = s.cyc + 7
                elif sp == 0x39:
                    s.qp = op('sqrtf(fabsf(({0})[%d]))' % ftf, (s.vf[it],), 'f'); s.qready = s.cyc + 7
                elif sp == 0x3A:
                    s.qp = op('VRSQRT({0}, %d, {1}, %d)' % (fsf, ftf), (s.vf[is_], s.vf[it]), 'f'); s.qready = s.cyc + 13
                elif sp == 0x3B:
                    if s.qp is not None:
                        s.q = s.qp
                    s.qready = None
                elif sp == 0x3C:
                    setvi(it, IV(nd=op('(f2u(({0})[%d]) & 0xFFFFu)' % fsf, (s.vf[is_],), 'i')))
                elif sp == 0x3D:
                    if it and ld:
                        v = op('((v4sf)(v4si){{(int16_t){0}, (int16_t){0}, (int16_t){0}, (int16_t){0}}})', (ivnode(vi[is_ & 15]),))
                        s.vf[it] = commit(s.vf[it], v, ld)
                elif sp == 0x3E:
                    k = mkey(vi[is_ & 15])
                    for c in LD: setvi(it, lane_int(s, k, c))
                elif sp == 0x3F:
                    k = mkey(vi[is_ & 15])
                    for c in LD:
                        s.mem[k] = op('VSETU({0}, %d, {1})' % c, (mread(s, k), ivnode(vi[it & 15])))
                        s.nstores += 1
                elif sp == 0x68: setvi(it, ivc(0, 1, 0))
                elif sp == 0x6C:
                    s.kicks.append((mkey(vi[is_ & 15]), s.nstores))
                elif sp == 0x7B: pass
                else:
                    raise Unsup('lower special %02x at %d' % (sp, pc))
        else:
            raise Unsup('lower %02x at %d' % (lop, pc))
        return None

    # ---- runs
    def run_future(self, s, limit=160):
        """the pcs a path goes through (from s, not changing it) until a branch on data, an end or a fallback"""
        t = s.copy()
        out = []
        for _ in range(limit):
            out.append(t.pc)
            r = self.step(t)
            if r is None:
                continue
            if r == 'end':
                out.append(('end',))
            break
        return out

    def explore(self, s, stop, fallbacks, budget=None, depth=0):
        """runs s until a pc in stop; forks on data; returns the paths that got there"""
        if budget is None:
            budget = [600]
        if depth > 12:
            raise Unsup('side paths branch too deep')
        while True:
            budget[0] -= 1
            if budget[0] < 0:
                raise Unsup('side paths too long')
            if s.pc in stop:
                return [s]
            r = self.step(s)
            if r is None:
                continue
            if r == 'fallback':
                fallbacks.append(s.rc)
                return []
            if r == 'end':
                raise Unsup('end inside a side path')
            _, c, tgt = r
            a = s.copy(); a.pc = tgt; a.rc = andc(s.rc, c)
            b = s; b.pc = s.pc + 2; b.rc = andc(s.rc, notc(c))
            return self.explore(a, stop, fallbacks, budget, depth + 1) + self.explore(b, stop, fallbacks, budget, depth + 1)

    def run_batch(self, entry, flags, assume=None, branches=()):
        s = initial_state(entry, flags, assume)
        self.fallback = []       # conditions (with the path to them) under which the batch falls back
        self.preconds = []       # (condition, outcome) of the batch-level branches taken as given
        branches = list(branches)
        steps = 0
        while True:
            steps += 1
            if steps > 20000:
                raise Unsup('runaway')
            r = self.step(s)
            if r is None:
                continue
            if r == 'end':
                if branches:
                    raise Unsup('assumptions left over')
                return s
            if r == 'fallback':
                raise Unsup('BAL on the main path')
            _, c, tgt = r
            if batch_level(c):
                # a branch on the header or the registers alone: one way, checked at the start of the batch
                if not branches:
                    raise NeedAssume()
                b = branches.pop(0)
                self.preconds.append((c, b))
                s.pc = tgt if b else s.pc + 2
                continue
            main = s
            main.pc = s.pc + 2
            side = s.copy()
            side.pc = tgt
            side.rc = c
            fut = self.run_future(main)
            fpcs = [x for x in fut if not isinstance(x, tuple)]
            idx = {}
            for i, x in enumerate(fpcs):
                idx.setdefault(x, i)
            fb = []
            leaves = self.explore(side, set(idx), fb)
            for f in fb:
                self.fallback.append(f)
            if not leaves:
                # every way it went falls back: the main path goes on (under not c)
                continue
            last = max(idx[l.pc] for l in leaves)
            target_pc = fpcs[last]
            for _ in range(last):
                rr = self.step(main)
                if rr is not None:
                    raise Unsup('main path changed before the join')
            if main.pc != target_pc:
                raise Unsup('join')
            for l in leaves:
                n = 0
                while l.pc != target_pc:
                    rr = self.step(l)
                    n += 1
                    if rr is not None or n > 200:
                        raise Unsup('leaf to the join')
            s = self.join(main, leaves, target_pc)

    def join(self, main, leaves, pc):
        lf, li, la = self.livein[pc]
        # the paths that reach the join, grouped by what they leave
        groups = []
        for l in leaves:
            for g in groups:
                if self.same(g[0], l, lf, li, la):
                    g[1].append(l.rc)
                    break
            else:
                groups.append((l, [l.rc]))
        out = main
        for l, conds in reversed(groups):
            c = conds[0]
            for x in conds[1:]:
                c = orc(c, x)
            out = self.merge(out, l, c, lf, li, la)
        return out

    def same(self, a, b, lf, li, la):
        for r in lf:
            if a.vf[r] is not b.vf[r]: return False
        for r in li:
            if a.vi[r] != b.vi[r]: return False
        if la and a.acc is not b.acc: return False
        if a.mem.keys() != b.mem.keys(): return False
        for k in a.mem:
            if a.mem[k] is not b.mem[k]: return False
        if a.kicks != b.kicks: return False
        return True

    def merge(self, main, side, c, lf, li, la):
        """main where not c, side where c"""
        out = main.copy()
        for r in lf:
            if main.vf[r] is not side.vf[r]:
                out.vf[r] = op('CSELV({0}, {1}, {2})', (c, side.vf[r], main.vf[r]))
        for r in li:
            if main.vi[r] != side.vi[r]:
                out.vi[r] = IV(nd=op('({0} ? {1} : {2})', (c, ivnode(side.vi[r]), ivnode(main.vi[r])), 'i'))
        if la and main.acc is not side.acc:
            out.acc = op('CSELV({0}, {1}, {2})', (c, side.acc, main.acc))
        for k in set(main.mem) | set(side.mem):
            a, b = mread(main, k), mread(side, k)
            if a is not b:
                out.mem[k] = op('CSELV({0}, {1}, {2})', (c, b, a))
        if main.kicks != side.kicks:
            raise Unsup('kick on one path')
        # the pipelines: the side paths only read flags (they must leave them as the main path has them)
        if [g for _, g in side.clip] != [g for _, g in main.clip] or side.clip_init is not main.clip_init:
            raise Unsup('clipping flags made on a side path')
        if [g for _, g in side.mac] != [g for _, g in main.mac]:
            raise Unsup('MAC flags made on a side path')
        if side.qp is not main.qp or (side.qready is None) != (main.qready is None):
            raise Unsup('Q on a side path')
        return out

def andc(a, b):
    if a is TRUE: return b
    if b is TRUE: return a
    return op('({0} && {1})', (a, b), 'i')

def orc(a, b):
    return op('({0} || {1})', (a, b), 'i')

def notc(a):
    return op('(!{0})', (a,), 'i')

# ------------------------------------------------------------------------------------------------ batches
# the list path's triangle counter (vi13) at a batch's start: tried as data first; when the run branches on it vertex
# after vertex, as one of the values it has in the game (3: whole triangles; some programs start at 1 or 0)
VI13_TRIES = (None, 3, 1, 2, 0)

# the vertex data's stride in quadwords (3 for most programs: position, normal or colour, texture coordinates; 2 for
# some: no normal); the packet the batch writes is three quadwords a vertex either way. main() tries 3, then 2 and 4.
IS = 3
OS = 3      # the packet's stride (quadwords a vertex: 3 with texture coordinates, 2 without)

def input_ref(n, N):
    """(vertex, slot) of a load of the batch's vertex data, or None"""
    if n.kind != 'mem':
        return None
    c, t, nn = n.key
    if t == 1 and nn == 0 and 1 <= c < 1 + IS * ((N or N0) + 1):
        return divmod(c - 1, IS)
    return None

_ctab = {}

def canon(n, k, memo, N):
    """a node relative to vertex k (its vertex inputs as offsets from k), as an interned number: equal numbers,
    the same computation"""
    r = memo.get(n.i)
    if r is not None:
        return r
    ir = input_ref(n, N)
    if ir is not None:
        key = ('IN', ir[0] - k, ir[1])
    elif n.kind == 'op':
        key = (n.tmpl, n.typ) + tuple(canon(x, k, memo, N) for x in n.args)
    else:
        key = (n.kind, n.tmpl, n.key)
    r = _ctab.get(key)
    if r is None:
        r = len(_ctab)
        _ctab[key] = r
    memo[n.i] = r
    return r

_crev = None

def ctext(cid, limit=300):
    """a canonical number as text (debugging)"""
    global _crev
    if _crev is None or len(_crev) != len(_ctab):
        _crev = {v: k for k, v in _ctab.items()}
    out = []
    def w(c):
        if sum(len(x) for x in out) > limit:
            return
        key = _crev[c]
        if key[0] == 'IN':
            out.append('IN[%+d][%d]' % (key[1], key[2]))
        elif len(key) >= 2 and isinstance(key[0], str) and '{' in key[0]:
            parts = re.split(r'(\{\d+\})', key[0])
            for pt in parts:
                m = re.match(r'\{(\d+)\}', pt)
                if m:
                    w(key[2 + int(m.group(1))])
                else:
                    out.append(pt.replace('{{', '{').replace('}}', '}'))
        else:
            out.append(str(key[2]) if key[0] in ('cint', 'fconst', 'aff', 'mem') else str(key[1]))
    w(cid)
    return ''.join(out)[:limit]

def home(n, memo, N=0):
    """the last vertex a node reads (or -1)"""
    r = memo.get(n.i)
    if r is not None:
        return r
    ir = input_ref(n, N)
    if ir is not None:
        r = ir[0]
    else:
        r = max([home(a, memo, N) for a in n.args] + [-1])
    memo[n.i] = r
    return r

def batch_level(c):
    """a condition from the header, registers and constants only (no vertex data, no flags)"""
    seen = set()
    def w(n):
        if n.i in seen: return True
        seen.add(n.i)
        if input_ref(n, N0) is not None:
            return False
        if n.kind == 'mem' and n.key[1] == 1:
            return False
        if n.kind == 'reg' and n.key in ('CH', 'MAC'):
            return False
        if n.kind == 'op' and ('CLIPF' in n.tmpl or 'MACF' in n.tmpl):
            return False
        return all(w(a) for a in n.args)
    return w(c)

def run(sym, entry, N, branches=(), assume=None):
    global N0
    N0 = N
    st = sym.run_batch(entry, 0, assume, branches)
    return st, list(sym.fallback), list(sym.preconds)

class Batch:
    """a batch run, sorted out: the per-vertex output slots, the fixed stores, the fallback conditions"""
    def __init__(self, st, fb, N):
        self.st, self.N = st, N
        keys = sorted(k for k in st.mem)
        rel = [k for k in keys if k[1] == 1 and k[2] == 0]
        self.slots = {}      # base offset -> [node for k in 0..N-1]
        used = set()
        for r in range(OS):
            cs = sorted(k[0] for k in rel if k[0] % OS == r)
            i = 0
            while i < len(cs):
                j = i
                while j + 1 < len(cs) and cs[j + 1] == cs[j] + OS:
                    j += 1
                run_ = cs[i:j + 1]
                if len(run_) >= N:
                    # (a run longer than N: the N whose values read their own vertex are the vertices)
                    best, bs = None, -1
                    for w0 in range(len(run_) - N + 1):
                        hm = {}
                        sc = sum(1 for k in range(N) if home(st.mem[(run_[w0] + OS * k, 1, 0)], hm) in (k, -1))
                        sc2 = sum(1 for k in range(N) if home(st.mem[(run_[w0] + OS * k, 1, 0)], hm) == k)
                        if sc * 100 + sc2 > bs:
                            best, bs = w0, sc * 100 + sc2
                    base = run_[best]
                    self.slots[base] = [st.mem[(base + OS * k, 1, 0)] for k in range(N)]
                    used |= {base + OS * k for k in range(N)}
                i = j + 1
        self.fixed = [(k, st.mem[k]) for k in keys if not (k[1] == 1 and k[2] == 0 and k[0] in used)]
        hm = {}
        self.fb = {}
        for f in fb:
            k = home(f, hm)
            self.fb.setdefault(k, []).append(f)

def vtexts(b):
    """per vertex: the canonical texts of its outputs (by slot) and fallback conditions"""
    out = []
    for k in range(b.N):
        memo = {}
        t = tuple(canon(b.slots[base][k], k, memo, b.N) for base in sorted(b.slots))
        f = tuple(sorted(canon(x, k, memo, b.N) for x in b.fb.get(k, [])))
        out.append((t, f))
    return out

def pattern(seq, P):
    """(front, back) for period P: vertices front .. N - back - 1 repeat every P"""
    n = len(seq)
    best = None
    for f in range(0, n):
        for bk in range(0, n - f):
            if n - f - bk < 2 * P:
                break
            if all(seq[k] == seq[k + P] for k in range(f, n - bk - P)):
                if best is None or f + bk < best[0] + best[1]:
                    best = (f, bk)
                break
    if best is None:
        raise Unsup('no period %d pattern' % P)
    return best

class Gen:
    """C for node graphs of one vertex (or the batch's end): temporaries, the per-vertex arrays shared between
    vertices (a decision reads the flags of the two vertices before) and between the two passes"""
    def __init__(self, N, kexpr, kv, arrays, filled):
        self.N, self.kexpr, self.kv = N, kexpr, kv     # kv: the run's vertex this code is made from
        self.arrays, self.filled = arrays, filled      # rel text -> (name, typ); texts computed by pass 1
        self.lines = []
        self.done = {}
        self.regs = set()
        self.consts = set()
        self.ntmp = 0
        self.uses = {}
        self.hm = {}
        self.cm = {}

    def count(self, n):
        self.uses[n.i] = self.uses.get(n.i, 0) + 1
        if self.uses[n.i] == 1:
            for a in n.args:
                self.count(a)

    def rel(self, n):
        h = home(n, self.hm, self.N)
        if h < 0:
            return h, None
        m = self.cm.setdefault(h, {})
        return h, canon(n, h, m, self.N)

    def vk(self, d):
        return '(%s%s)' % (self.kexpr, ('%+d' % d) if d else '')

    def ex(self, n):
        r = self.done.get(n.i)
        if r is not None:
            return r
        h, rt = self.rel(n)
        if rt is not None and rt in self.arrays and n.kind == 'op':
            d = h - self.kv
            if d < 0 or (d == 0 and rt in self.filled):
                r = '%s[%s]' % (self.arrays[rt][0], self.vk(d))
                self.done[n.i] = r
                return r
        ir = input_ref(n, self.N)
        if ir is not None:
            vk, j = ir
            r = 'LDQ(VUMEM(top + %d + %d * %s))' % (1 + j, IS, self.vk(vk - self.kv))
        elif n.kind == 'mem':
            c, t, nn = n.key
            if t == 0 and nn == 0:
                self.consts.add(c)
                r = 'M%d' % c
            else:
                r = 'LDQ(VUMEM(%s%d + %d * n))' % ('top + ' if t else '', c, nn)
        elif n.kind == 'reg':
            self.regs.add(n.key)
            r = 'R_' + n.key
        elif n.kind == 'const':
            r = n.tmpl
        elif n.kind == 'cint':
            r = '%du' % n.key
        elif n.kind == 'fconst':
            r = 'u2f(0x%08xu)' % n.key
        elif n.kind == 'aff':
            c, t, nn = n.key
            r = '((uint32_t)(%d%s%s) & 0xFFFFu)' % (c, ' + top' if t else '', (' + %d * n' % nn) if nn else '')
        elif n.kind == 'hdr':
            r = '(ld32(VUMEM(top)) & 0xFFFFu)'
        else:
            a = [self.ex(x) for x in n.args]
            e = n.tmpl.format(*a)
            store = rt is not None and rt in self.arrays and h == self.kv and rt not in self.filled
            if self.uses.get(n.i, 0) > 1 or len(e) > 160 or store:
                t = {'v': 'v4sf', 'f': 'float', 'i': 'uint32_t'}[n.typ]
                nm = 't%d' % self.ntmp
                self.ntmp += 1
                self.lines.append('%s %s = %s;' % (t, nm, e))
                if store:
                    self.lines.append('%s[%s] = %s;' % (self.arrays[rt][0], self.kexpr, nm))
                r = nm
            else:
                r = e
        self.done[n.i] = r
        return r

def gen_variants(sym, h, entry):
    """the batch entry's variants: one per way the batch-level branches (the header's flags) can go, and per value
    of the list counter when the batch depends on it"""
    best = None
    for v13 in VI13_TRIES:
        assume = None if v13 is None else {13: v13}
        out = []
        todo = [()]
        try:
            while todo:
                br = todo.pop(0)
                try:
                    g = gen_batch(sym, h, entry, br, assume)
                except NeedAssume:
                    if len(br) >= 3:
                        raise Unsup('too many batch-level branches')
                    todo += [br + (False,), br + (True,)]
                    continue
                except Unsup as e:
                    out.append((br, None, str(e)))
                    continue
                out.append((br, g, None))
        except Unsup as e:
            out = [((), None, str(e))]
        if v13 is None:
            if any(g for _, g, _ in out):
                return out
            best = out
            continue
        # (with the counter given: the values that work, all of them, tried in turn at run time)
        good = [x for x in out if x[1] is not None]
        if good:
            best = (best if best and any(g for _, g, _ in best) else []) + good
    return best or [((), None, 'nothing')]

def gen_batch(sym, h, entry, branches=(), assume=None):
    """the batch continuation at entry, worked out from two runs (9 and 12 vertices); raises Unsup"""
    sA, fA, pA = run(sym, entry, 9, branches, assume)
    bA = Batch(sA, fA, 9)
    sB, fB, pB = run(sym, entry, 12, branches, assume)
    bB = Batch(sB, fB, 12)
    if [(canon(c, 0, {}, 9), b) for c, b in pA] != [(canon(c, 0, {}, 12), b) for c, b in pB]:
        raise Unsup('batch-level branches differ between runs')
    if sorted(bA.slots) != sorted(bB.slots):
        raise Unsup('slots differ between runs')
    for fbk in (bA.fb, bB.fb):
        if set(fbk) - set(range(-1, 99)) or -1 in fbk:
            raise Unsup('fallback conditions that read no vertex')
    tA, tB = vtexts(bA), vtexts(bB)
    pat = None
    for P in (1, 2, 3):
        try:
            fa, ba = pattern(tA, P)
            fb_, bb = pattern(tB, P)
        except Unsup:
            continue
        f, bk = max(fa, fb_), max(ba, bb)
        if P == 3:
            f = -(-f // P) * P     # (lists: whole triangles from the start)
        ok = (9 - f - bk >= 2 * P and 12 - f - bk >= 2 * P and
              all(tA[k] == tB[k] for k in range(f + P)) and
              all(tA[9 - 1 - j] == tB[12 - 1 - j] for j in range(bk)) and
              all(tA[k] == tA[k + P] for k in range(f, 9 - bk - P)) and
              all(tB[k] == tB[k + P] for k in range(f, 12 - bk - P)))
        if ok:
            pat = (P, f, bk)
            break
    if pat is None:
        raise Unsup('no vertex pattern')
    # fixed stores: the same in both runs, at addresses affine in N
    if len(bA.fixed) != len(bB.fixed):
        raise Unsup('fixed stores differ')
    fixed = []
    for (kA, vA), (kB, vB) in zip(bA.fixed, bB.fixed):
        if kA[1] != kB[1]:
            raise Unsup('fixed store bases')
        dn = kB[0] - kA[0]
        if dn % 3:
            raise Unsup('fixed store address')
        per = dn // 3
        cA, cB = canon(vA, 0, {}, 9), canon(vB, 0, {}, 12)
        if cA != cB:
            raise Unsup('fixed store value %s / %s' % (ctext(cA, 80), ctext(cB, 80)))
        if home(vA, {}, 9) >= 0:
            raise Unsup('fixed store reads vertex data')
        fixed.append(((kA[0] - per * 9, kA[1], kA[2] + per), vA))
    if len(sA.kicks) != 1 or sA.kicks[0][1] != sA.nstores or len(sB.kicks) != 1:
        raise Unsup('kicks %r' % sA.kicks)
    kk = sA.kicks[0][0]
    if sB.kicks[0][0] != kk or kk[2] != 0:
        raise Unsup('kick address')
    # a load of memory the batch writes: the native order (vertex after vertex, each one's stores after its loads)
    # reads it as it was only where the vertex that writes it is the only one to read it
    stored = set(sA.mem)
    owner = {}
    for base, vs in bA.slots.items():
        for k in range(bA.N):
            owner[(base + OS * k, 1, 0)] = k
    def chk(n, v, seen):
        if n.i in seen: return
        seen.add(n.i)
        if n.kind == 'mem' and n.key in stored:
            if owner.get(n.key, -2) != v:
                raise Unsup('load of %r which the batch writes' % (n.key,))
        for a in n.args: chk(a, v, seen)
    for k in range(bA.N):
        seen = set()
        for base in bA.slots: chk(bA.slots[base][k], k, seen)
        for x in bA.fb.get(k, []): chk(x, k, seen)
    for _, v in bA.fixed: chk(v, -3, set())
    # the registers live at the next entry, as the compiled program leaves them
    lf, li, la = sym.entry_live
    outs = []
    for r in sorted(li):
        a, b = sA.vi[r], sB.vi[r]
        if a.node is not None and a.node.kind == 'reg' and a.node.key == 'i%d' % r:
            continue
        if a.conc() and b.conc():
            (ca, xa, na), (cb, xb, nb) = a.aff, b.aff
            if xa != xb or na != nb or (cb - ca) % 3:
                raise Unsup('live vi%d affine' % r)
            per = (cb - ca) // 3
            v = node('aff', None, (), 'i', (ca - per * 9, xa, na + per))
            if assume and (ca - per * 9, xa, na + per) == (assume.get(r), 0, 0):
                continue    # (as it was: the assumption holds again)
            outs.append(('vi', r, v))
            continue
        ta, tb = canon(ivnode(a), 8, {}, 9), canon(ivnode(b), 11, {}, 12)
        if ta != tb:
            raise Unsup('live vi%d' % r)
        outs.append(('vi', r, ivnode(a)))
    for r in sorted(lf):
        a, b = sA.vf[r], sB.vf[r]
        if a is node('reg', 'V%d' % r, (), 'v', 'V%d' % r):
            continue
        if canon(a, 8, {}, 9) != canon(b, 11, {}, 12):
            raise Unsup('live vf%d differs between runs' % r)
        outs.append(('vf', r, a))
    if la and sA.acc is not node('reg', 'ACC', (), 'v', 'ACC'):
        if canon(sA.acc, 8, {}, 9) != canon(sB.acc, 11, {}, 12):
            raise Unsup('live ACC')
        outs.append(('acc', 0, sA.acc))
    return dict(bA=bA, pat=pat, fixed=fixed, kick=kk, outs=outs, next=sA.ended, pre=pA, assume=assume or {})

SOA_LOG = []

def emit_batch(h, entry, g, suffix=''):
    bA = g['bA']
    N = 9
    P, front, back = g['pat']
    name = 'vn_%s_%d%s' % (h[:16], entry, suffix)
    slots = sorted(bA.slots)
    # the vertices the code is made from: the first ones as they are, the repeating ones (one period), the last
    plan = [('fix', k, k) for k in range(front)]
    plan += [('loop', front + P + r, r) for r in range(P)]
    plan += [('end', N - back + j, j) for j in range(back)]
    # the per-vertex arrays: what a vertex reads of an earlier one (when the code of that one computes it itself),
    # and the integers pass 2 reads of pass 1
    def plan_of(hv):
        """the plan vertex whose code computes run vertex hv"""
        if hv < front:
            return hv
        if hv >= N - back:
            return hv
        return front + P + (hv - front) % P
    def athome(roots, kv):
        hm, cm, seen, out = {}, {}, set(), set()
        def w(n):
            if n.i in seen: return
            seen.add(n.i)
            hh = home(n, hm, N)
            if n.kind == 'op' and hh == kv:
                out.add(canon(n, hh, cm.setdefault(hh, {}), N))
            for x in n.args: w(x)
        for x in roots: w(x)
        return out
    roots1 = {kv: list(bA.fb.get(kv, [])) for _, kv, _ in plan}
    roots2 = {kv: [bA.slots[base][kv] for base in slots] for _, kv, _ in plan}
    computed1 = {kv: athome(roots1[kv], kv) for _, kv, _ in plan}
    computed2 = {kv: athome(roots2[kv], kv) for _, kv, _ in plan}
    refs = {}       # rt -> list of (pass, home plan vertex)
    typs = {}
    def collect(roots, kv, ps):
        hm, cm, seen = {}, {}, set()
        def w(n):
            if n.i in seen: return
            seen.add(n.i)
            hh = home(n, hm, N)
            # (kept in arrays: values made from vector work, the integers that come out of it (flags); integer
            # combinations of them are cheaper made again)
            boundary = n.typ != 'i' or any(x.typ != 'i' for x in n.args)
            if n.kind == 'op' and hh >= 0 and boundary:
                rt = canon(n, hh, cm.setdefault(hh, {}), N)
                typs[rt] = n.typ
                if hh < kv:
                    refs.setdefault(rt, []).append((ps, plan_of(hh)))
                    return
                if ps == 2 and hh == kv and rt in computed1[kv] and n.typ == 'i':
                    refs.setdefault(rt, []).append((0, kv))
                    return
            for x in n.args: w(x)
        for x in roots: w(x)
    for _, kv, _ in plan:
        collect(roots1[kv], kv, 1)
        collect(roots2[kv], kv, 2)
    arrays, cnt = {}, [0]
    for rt, rl in refs.items():
        ok = True
        for ps, hv in rl:
            if ps == 1 and rt not in computed1.get(hv, ()): ok = False
            if ps == 2 and rt not in computed1.get(hv, ()) and rt not in computed2.get(hv, ()): ok = False
        if ok:
            arrays[rt] = ('A%d' % cnt[0], typs[rt])
            cnt[0] += 1
    # pass 1 (the fallback conditions) and pass 2 (the stores)
    def code_for(kexpr, kv, which, filled):
        gn = Gen(N, kexpr, kv, arrays, filled)
        gn.regs, gn.consts = REGS, CONSTS
        if which == 1:
            fs = bA.fb.get(kv, [])
            for x in fs: gn.count(x)
            conds = [gn.ex(x) for x in fs]
            # (every integer of this vertex that later code reads: computed now)
            return gn.lines + (['if (%s) return 0;' % ' || '.join(conds)] if conds else []), gn
        for base in slots:
            gn.count(bA.slots[base][kv])
        st = []
        for base in slots:
            e = gn.ex(bA.slots[base][kv])
            st.append('STQ(VUMEM(top + %d + %d * %s), %s);' % (base, OS, gn.vk(0), e))
        return gn.lines + st, gn
    REGS, CONSTS = set(), set()
    p1, p2 = [], []
    filled = set()
    def kx(kind, kv, r):
        return ('%d' % kv) if kind == 'fix' else ('(k + %d)' % r if kind == 'loop' else '(n - %d)' % (back - r))
    for kind, kv, r in plan:
        lines, gn = code_for(kx(kind, kv, r), kv, 1, set())
        p1.append((kind, lines))
        # the texts pass 1 stored for this vertex
        for l in lines:
            pass
    # what pass 1 has stored by the time pass 2 runs (per plan vertex: the texts it computes at home)
    filled = {kv: {rt for rt in computed1[kv] if rt in arrays} for _, kv, _ in plan}
    for kind, kv, r in plan:
        lines, gn = code_for(kx(kind, kv, r), kv, 2, filled[kv])
        p2.append((kind, lines))
    # the loop's four-period code (tools/vu/vusoa.py), per pass: (uniform lines, one body per residue) or None
    def soa_pass(which):
        if os.environ.get('VUSOA', '1') == '0':
            return None
        try:
            tmp = [0]
            ug = Gen(N, 'k', -1, {}, set())
            ug.regs, ug.consts = REGS, CONSTS
            ug.ntmp = 10000
            res_filled = {r: filled[kv] for kind, kv, r in plan if kind == 'loop'} if which == 2 else {}
            stored = set()
            gens = []
            # first every residue's array values (lanes read each other's: a strip's vertex reads the flags of the
            # two before it, which for P > 1 may belong to another residue), then each residue's work
            for kind, kv, r in plan:
                if kind != 'loop':
                    continue
                sg = vusoa.Soa(sys.modules[__name__], N, P, front, r, kv, arrays, filled[kv] if which == 2 else set(), ug, tmp, res_filled, stored)
                roots = list(bA.fb.get(kv, [])) if which == 1 else [bA.slots[base][kv] for base in slots]
                sg.pre_stores(roots)
                gens.append((sg, kv, roots, list(sg.lines)))
                sg.lines = []
            bodies = [pl for _, _, _, pl in gens]
            for sg, kv, roots, _ in gens:
                if which == 1:
                    for x in roots:
                        c = sg.ex(x)
                        if not isinstance(c, vusoa.Lane) or c.typ != 'i':
                            raise vusoa.SoaUnsup('fallback condition not an integer')
                        sg.lines.append('fb |= %s;' % c.vec())
                else:
                    vals = [sg.ex(x) for x in roots]
                    for base, v in zip(slots, vals):
                        if not isinstance(v, vusoa.Vec):
                            raise vusoa.SoaUnsup('slot value not a vector')
                        sg.store4s('(vb + 16u * (%d + %d * %s))' % (base, OS, sg.vidx(0, 0)), 16 * OS * P, v)
                bodies.append(sg.lines)
            return (list(ug.lines), bodies, which)
        except vusoa.SoaUnsup as e:
            SOA_LOG.append('%s pass %d: %s' % (name, which, e))
            return None
    soa1, soa2 = soa_pass(1), soa_pass(2)
    # an array value pass 2 reads of an earlier vertex that pass 1 never computed: not supported (rare)
    # fixed stores and the registers left
    gf = Gen(N, 'n', -1, {}, set())
    gf.regs, gf.consts = REGS, CONSTS
    fl = []
    for (c, t, nn), v in g['fixed']:
        e = gf.ex(v)
        fl.append('STQ(VUMEM(%s%d + %d * n), %s);' % ('top + ' if t else '', c, nn, e))
    gl = Gen(N, '(n - 1)', N - 1, {}, set())
    gl.regs, gl.consts = REGS, CONSTS
    ol = []
    for kind, r, v in g['outs']:
        gl.count(v)
    for kind, r, v in g['outs']:
        e = gl.ex(v)
        if kind == 'vf': ol.append('STQ((uint8_t *)&gVu1.vf[%d], %s);' % (r, e))
        elif kind == 'acc': ol.append('STQ((uint8_t *)&gVu1.acc, %s);' % e)
        else: ol.append('gVu1.vi[%d] = (uint16_t)(%s);' % (r, e))
    gp = Gen(N, 'n', -1, {}, set())
    gp.regs, gp.consts = REGS, CONSTS
    pre_lines = []
    for c, b in g.get('pre', []):
        e = gp.ex(c)
        pre_lines += gp.lines
        gp.lines = []
        pre_lines.append('if ((%s) %s 0) return 0;' % (e, '==' if b else '!='))
    L = []
    w = L.append
    w('static uint32_t %s(void) {' % name)
    w('    uint32_t top = gVu1.top & 0x3FFu;')
    w('    uint32_t n = ld32(VUMEM(top) + 4) & 0xFFFFu;')
    w('    if (n < %d || n > 96%s) return 0;' % (front + back + 2 * P, (' || n %% %d' % P) if P == 3 else ''))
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
    # what the batch reads and writes relative to TOP must not reach the constants (addresses wrap at 1024)
    ends = ['%d + %d * n' % (b, OS) for b in slots] + ['%d + %d * n' % (1 + IS, IS)]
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
    if soa1 or soa2:
        # (the four-period loops address VU memory from TOP without wrapping: only when the batch does not wrap)
        w('    uint8_t *const vb = gVu1.mem + 16u * top;')
        w('    (void)vb;')
    for a, (nm, typ) in sorted(arrays.items(), key=lambda x: x[1][0]):
        w('    %s %s[100];' % ({'v': 'v4sf', 'f': 'float', 'i': 'uint32_t'}[typ], nm))
    def put(parts, soa):
        i = 0
        while i < len(parts):
            kind, lines = parts[i]
            if kind == 'loop':
                body = []
                while i < len(parts) and parts[i][0] == 'loop':
                    body.append(parts[i][1])
                    i += 1
                w('    {')
                w('    uint32_t k = %d;' % front)
                if soa:
                    # four periods at a time first (lane l: the vertex P * l further on), then one at a time
                    ul, bodies, which = soa
                    w('    {')
                    for l in ul: w('    ' + l)
                    if which == 1: w('    v4su fb = SPLU(0u);')
                    w('    if (g_vu_soa && top + span <= 1024u)')
                    w('    for (; k + %d <= n - %d; k += %d) {' % (4 * P, back, 4 * P))
                    for b_ in bodies:
                        for l in b_: w('        ' + l)
                    w('    }')
                    if which == 1: w('    if (soa_any(fb)) return 0;')
                    w('    }')
                w('    for (; k + %d <= n - %d; k += %d) {' % (P, back, P))
                for b_ in body:
                    w('        {')
                    for l in b_: w('            ' + l)
                    w('        }')
                w('    }')
                # (the vertices left over when the period does not divide the count)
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
    put(p1, soa1)
    put(p2, soa2)
    for l in gf.lines + fl + gl.lines + ol:
        w('    ' + l)
    c, t, nn = g['kick']
    w('    GsVu1_Kick(top + %d);' % c)
    w('    return %du;' % g['next'])
    w('}')
    return name, L

PRELUDE_EXTRA = r"""
#define VLANEU(v, l) (((v4su)(v))[l])
static inline v4sf VSETU(v4sf v, int l, uint32_t x) { v4su u = (v4su)v; u[l] = x; return (v4sf)u; }
#define CSELV(c, a, b) ((c) ? (a) : (b))
static inline uint32_t MACF(v4sf r, int m) {
    v4su u = (v4su)r;
    uint32_t f = 0;
    for (int c = 0; c < 4; c++)
        if ((m >> (3 - c)) & 1) {
            if ((u[c] & 0x7F800000u) == 0) f |= 1u << (3 - c);
            if (u[c] & 0x80000000u) f |= 0x10u << (3 - c);
        }
    return f;
}
"""

def main():
    elf, out = sys.argv[1], sys.argv[2]
    pre = sys.argv[3:]
    progs = vurecomp.programs_from_elf(elf)
    funcs, table = [], []
    seen_progs = set()
    for pd in progs:
        h = '%016x' % vurecomp.fnv64(pd['words'])
        if pre and not any(h.startswith(x) for x in pre):
            continue
        if (pd['start'], h) in seen_progs:
            continue    # (the same program twice in the executable)
        seen_progs.add((pd['start'], h))
        p = vurecomp.Prog(pd['start'], pd['words'], h)
        try:
            sym = Sym(p)
        except (vurecomp.Unsupported, Unsup) as e:
            print(h[:8], 'unsupported:', e)
            continue
        ents = sorted(set(p.entries) - {p.start}) + ([p.start + 8] if p.inside(p.start + 8) and (p.start + 8) not in p.entries else [])
        for e in ents:
            global IS, OS
            try:
                for IS, OS in ((3, 3), (2, 3), (2, 2), (3, 2), (4, 3)):
                    vs = gen_variants(sym, h, e)
                    if any(g is not None for _, g, _ in vs):
                        break
                else:
                    IS, OS = 3, 3
                    vs = gen_variants(sym, h, e)
                if (IS, OS) != (3, 3):
                    print(h[:8], 'entry', e, 'vertex data %d quadwords a vertex, the packet %d' % (IS, OS))
                names, bodies, hnames, kicks, knames, dnames, fnames = [], [], [], set(), [], [], []
                for i, (br, g, err) in enumerate(vs):
                    if g is None:
                        print(h[:8], 'entry', e, 'branches', br, 'not native:', err)
                        continue
                    nm, L = emit_batch(h, e, g, '_v%d' % i if len(vs) > 1 else '')
                    print(h[:8], 'entry', e, 'branches', br, 'native (%d slots, period %d, peeled %d + %d, %d fixed stores, %d live registers)' %
                          ((len(g['bA'].slots),) + g['pat'] + (len(g['fixed']), len(g['outs']))))
                    names.append(nm)
                    bodies.append('\n'.join(L))
                    if os.environ.get('VUHFP', '1') != '0':
                        try:
                            hn, HL, lay, split = vuhfp.emit_hfp(sys.modules[__name__], h, e, g, '_v%d' % i if len(vs) > 1 else '')
                            hnames.append(hn)
                            bodies.append('\n'.join(HL))
                            if split:
                                kn, KL, ln, LLL, dn, DL = split
                                bodies.append('\n'.join(LLL))
                                bodies.append('\n'.join(KL))
                                if dn:
                                    bodies.append('\n'.join(DL))
                            knames.append(split[0] if split else None)
                            dnames.append(split[4] if split else None)
                            fnames.append(('vf' + split[4][2:]) if split and split[4] else None)
                            kicks.add(g['kick'][0])
                            print(h[:8], 'entry', e, 'branches', br, 'homogeneous fast path, layout %03x' % lay)
                        except (vuhfp.HfpUnsup, vusoa.SoaUnsup) as ex:
                            print(h[:8], 'entry', e, 'branches', br, 'no homogeneous fast path:', ex)
            except (Unsup, vurecomp.Unsupported) as ex:
                print(h[:8], 'entry', e, 'not native:', ex)
                continue
            except (RecursionError, KeyError, IndexError, ValueError, TypeError, AttributeError) as ex:
                print(h[:8], 'entry', e, 'not native (tool error):', type(ex).__name__, ex)
                continue
            if not names:
                continue
            funcs.append(None)      # (an entry's functions start here: the files are split between entries)
            funcs += bodies
            if len(vs) > 1:
                name = 'vn_%s_%d' % (h[:16], e)
                d = ['static uint32_t %s(void) {' % name, '    uint32_t r;']
                for nm in names:
                    d.append('    if ((r = %s()) != 0) return r;' % nm)
                d += ['    return 0;', '}']
                funcs.append('\n'.join(d))
            else:
                name = names[0]
            hname, hkick, kname, dname, fname = 'NULL', 0, 'NULL', 'NULL', 'NULL'
            if hnames and len(kicks) == 1:
                hkick = kicks.pop()
                if len(vs) > 1 or len(hnames) > 1:
                    hname = 'vh_%s_%d' % (h[:16], e)
                    d = ['static uint32_t %s(uint8_t *out) {' % hname, '    uint32_t r;']
                    for nm in hnames:
                        d.append('    if ((r = %s(out)) != 0) return r;' % nm)
                    d += ['    return 0;', '}']
                    funcs.append('\n'.join(d))
                if (len(vs) > 1 or len(hnames) > 1) and None not in knames:
                    # (the worker's split the same way: the first variant whose checks pass, as hfn would take)
                    kname = 'vk_%s_%d' % (h[:16], e)
                    d = ['static uint32_t %s(VuJob *j) {' % kname, '    uint32_t r;']
                    for nm in knames:
                        d.append('    if ((r = %s(j)) != 0) return r;' % nm)
                    d += ['    return 0;', '}']
                    funcs.append('\n'.join(d))
                    if None not in dnames:
                        # (the batch read where its unpack has it, the same way)
                        dname = 'vd_%s_%d' % (h[:16], e)
                        d = ['static uint32_t %s(VuJob *j, const uint8_t *src_, uint32_t cnt_) {' % dname, '    uint32_t r;']
                        for nm in dnames:
                            d.append('    if ((r = %s(j, src_, cnt_)) != 0) return r;' % nm)
                        d += ['    return 0;', '}']
                        funcs.append('\n'.join(d))
                        # (vd_ and its loop in one, the same way: build 197)
                        fname = 'vf_%s_%d' % (h[:16], e)
                        d = ['static uint32_t %s(const uint8_t *src_, uint32_t cnt_, uint8_t *out) {' % fname, '    uint32_t r;']
                        for nm in fnames:
                            d.append('    if ((r = %s(src_, cnt_, out)) != 0) return r;' % nm)
                        d += ['    return 0;', '}']
                        funcs.append('\n'.join(d))
                elif len(vs) <= 1 and len(hnames) <= 1:
                    hname = hnames[0]
                    kname = knames[0] or 'NULL'
                    dname = (dnames[0] if kname != 'NULL' else None) or 'NULL'
                    fname = (fnames[0] if dname != 'NULL' else None) or 'NULL'
            lf, li, la = sym.entry_live
            table.append((pd['start'], h, e, name, sum(1 << r for r in lf), sum(1 << r for r in li), hname, hkick, kname, dname, fname))
    # VUSPLIT=k: the functions in k more files beside out (out_p1.c ...: compiled in parallel), out keeping the table
    nsplit = int(os.environ.get('VUSPLIT', '0'))
    groups, cur = [], []
    for fx in funcs:
        if fx is None:
            if cur: groups.append(cur)
            cur = []
        else:
            cur.append(fx)
    if cur: groups.append(cur)
    # (build 198: a lane of a register made a splat through the core's registers, SPLU(VLANEU(v, l) & m): the same
    # in NEON alone, a broadcast and a mask; on the Vita's cores a move from NEON to the core waits for every NEON
    # instruction before it, ~20 cycles and more. VUNEON_SPLAT=0: as before)
    if os.environ.get('VUNEON_SPLAT', '1') != '0':
        rx = re.compile(r'SPLU\(\(uint32_t\)\(\(VLANEU\((\w+), ([0-3])\) & (0x[0-9A-Fa-f]+u)\)\)\)')
        groups = [[rx.sub(r'((v4su)BC(\1, \2) & \3)', fx) for fx in gr] for gr in groups]
    head = ('/* generated by tools/vu/vunative.py: the VU1 programs\' batch loops as native code */\n' + vurecomp.PRELUDE +
            PRELUDE_EXTRA + vusoa.PRELUDE + vuhfp.PRELUDE)
    import glob as _glob
    for old_part in _glob.glob(out[:-2] + '_p*.c'):
        os.remove(old_part)
    with open(out, 'w') as f:
        f.write(head)
        if nsplit > 0:
            parts = [[] for _ in range(nsplit)]
            sizes = [0] * nsplit
            for gr in groups:
                i = sizes.index(min(sizes))
                parts[i] += gr
                sizes[i] += sum(len(x) for x in gr)
            names = set()
            for i, pt in enumerate(parts):
                txt = '\n\n'.join(pt)
                txt = re.sub(r'^static uint32_t (v[nhkldmf]_\w+)\(', r'uint32_t \1(', txt, flags=re.M)
                names |= set(re.findall(r'^uint32_t (v[nhkldmf]_\w+)\((void|uint8_t \*out|VuJob \*j|const VuJob \*j, uint8_t \*out|VuJob \*j, const uint8_t \*src_, uint32_t cnt_|const uint8_t \*src_, uint32_t cnt_, uint8_t \*out)\)', txt, flags=re.M))
                with open('%s_p%d.c' % (out[:-2], i + 1), 'w') as g:
                    g.write(head)
                    g.write(txt)
                    g.write('\n')
            for nm, args in sorted(names):
                f.write('uint32_t %s(%s);\n' % (nm, args))
        else:
            f.write('\n\n'.join(x for gr in groups for x in gr))
        f.write('\n\nconst VuNativeProg gVu1Native[] = {\n')
        for st, h, e, name, mf, mi, hname, hkick, kname, dname, fname in table:
            f.write('    {0x%x, 0x%sull, %d, %s, 0x%08xu, 0x%04xu, %s, %du, %s, %s, %s},\n' % (st, h, e, name, mf, mi, hname, hkick, kname, dname, fname))
        f.write('};\nconst int gVu1NativeCount = %d;\n' % len(table))
    for l in SOA_LOG:
        print('one vertex at a time only:', l)

if __name__ == '__main__':
    main()
