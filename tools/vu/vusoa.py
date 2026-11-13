"""Four vertices at once for tools/vu/vunative.py's batch loops (structure of arrays).

vunative.py writes each batch's per-vertex code as one vertex's work on 128-bit vectors (x, y, z, w in the lanes):
a vertex is a chain of dependent multiply-adds, its clipping flags go to the integer side one vertex at a time,
and the Vita's Cortex-A9 waits on each step (~450 cycles a vertex). Here the loop's period is done for four
periods at once: lane l of every vector is the vertex P * l further on, a VU register becomes four vectors (its x
of the four vertices, its y, ...), the flags and decisions are integer vectors. Every lane does the operations the
one-vertex code does, in the same order (the same instructions: by-scalar multiply-adds, the VFP's division,
NEON's conversions), so the results are the same to the bit; what changes is that four vertices share each
instruction and the dependency chains of four vertices overlap.

The template language (the C the symbolic run leaves in each graph node: CLN(MADDB(...)), CLIPF, VDIV, integer
expressions) is parsed and evaluated lane-wise. Anything not understood raises vunative.Unsup and the batch keeps
the one-vertex loop only. The four-period loop runs first; the one-vertex loop does the rest.
"""
import re

class SoaUnsup(Exception):
    pass

# ------------------------------------------------------------------------------------------------ template parser
_TOK = re.compile(r'\s*(?:(\{\{)|(\}\})|\{(\d+)\}|(0x[0-9a-fA-F]+u?|\d+u?)|([A-Za-z_]\w*)|(\|\||&&|==|!=|<<|>>|<=|>=|[-+*/%&|^!~<>?:(),]))')
_TYPES = {'int16_t', 'v4su', 'v4sf', 'v4si', 'uint32_t', 'int32_t', 'float', 'uint16_t'}

def _tokens(s):
    out, i = [], 0
    while i < len(s):
        m = _TOK.match(s, i)
        if not m or m.end() == i:
            if s[i:].strip() == '':
                break
            raise SoaUnsup('token at %r' % s[i:i + 20])
        i = m.end()
        if m.group(1): out.append(('{', '{'))
        elif m.group(2): out.append(('}', '}'))
        elif m.group(3) is not None: out.append(('ph', int(m.group(3))))
        elif m.group(4): out.append(('num', m.group(4)))
        elif m.group(5): out.append(('id', m.group(5)))
        elif m.group(6): out.append(('op', m.group(6)))
    return out

class _P:
    BIN = [('||',), ('&&',), ('|',), ('^',), ('&',), ('==', '!='), ('<', '>', '<=', '>='), ('<<', '>>'), ('+', '-'), ('*', '/', '%')]

    def __init__(self, s):
        self.t = _tokens(s)
        self.i = 0

    def peek(self, k=0):
        return self.t[self.i + k] if self.i + k < len(self.t) else (None, None)

    def take(self, v=None):
        tk = self.peek()
        if v is not None and tk[1] != v:
            raise SoaUnsup('expected %r, got %r' % (v, tk))
        self.i += 1
        return tk

    def expr(self):
        c = self.binary(0)
        if self.peek()[1] == '?':
            self.take('?')
            a = self.expr()
            self.take(':')
            b = self.expr()
            return ('tern', c, a, b)
        return c

    def binary(self, lvl):
        if lvl == len(self.BIN):
            return self.unary()
        a = self.binary(lvl + 1)
        while self.peek()[0] == 'op' and self.peek()[1] in self.BIN[lvl]:
            o = self.take()[1]
            b = self.binary(lvl + 1)
            a = ('bin', o, a, b)
        return a

    def unary(self):
        k, v = self.peek()
        if k == 'op' and v in ('!', '~', '-'):
            self.take()
            return ('un', v, self.unary())
        if k == 'op' and v == '(' and self.peek(1)[0] == 'id' and self.peek(1)[1] in _TYPES and self.peek(2)[1] == ')':
            self.take('(')
            ty = self.take()[1]
            self.take(')')
            if self.peek()[0] == '{':      # a compound literal: (v4su){a, b, c, d}
                self.take()
                el = []
                while self.peek()[0] != '}':
                    el.append(self.expr())
                    if self.peek()[1] == ',':
                        self.take(',')
                self.take()
                return ('lit', ty, el)
            return ('cast', ty, self.unary())
        return self.primary()

    def primary(self):
        k, v = self.take()
        if k == 'ph':
            return ('ph', v)
        if k == 'num':
            return ('num', v)
        if k == 'id':
            if self.peek()[1] == '(':
                self.take('(')
                args = []
                while self.peek()[1] != ')':
                    args.append(self.expr())
                    if self.peek()[1] == ',':
                        self.take(',')
                self.take(')')
                return ('call', v, args)
            return ('id', v)
        if k == 'op' and v == '(':
            e = self.expr()
            self.take(')')
            return e
        raise SoaUnsup('unexpected %r' % ((k, v),))

_ptab = {}

def parse(tmpl):
    r = _ptab.get(tmpl)
    if r is None:
        p = _P(tmpl)
        r = p.expr()
        if p.i != len(p.t):
            raise SoaUnsup('trailing tokens in %r' % tmpl)
        _ptab[tmpl] = r
    return r

def _num(ast):
    if ast[0] != 'num':
        raise SoaUnsup('expected a number, got %r' % (ast,))
    v = ast[1].rstrip('u')
    return int(v, 16) if v.startswith('0x') else int(v)

# ------------------------------------------------------------------------------------------------ lane values
class Vec:
    """a VU vector over four vertices: comps[c] is the C text of a v4sf holding field c of the four vertices; or
    uniform (the same for every vertex): uni is the one-vertex v4sf text"""
    __slots__ = ('comps', 'uni')
    def __init__(self, comps=None, uni=None):
        self.comps, self.uni = comps, uni
    def comp(self, c):
        return self.comps[c] if self.comps is not None else 'BC(%s, %d)' % (self.uni, c)

class Lane:
    """a float ('f') or integer ('i') per vertex: text is a v4sf / v4su over the four (uni: a scalar C text);
    signed: a v4si (after an int16_t cast); mask: a truth value as all ones / zeros (C's 1 / 0 when used as a
    number); b01: known to be 0 or 1"""
    __slots__ = ('typ', 'text', 'uni', 'signed', 'mask', 'b01')
    def __init__(self, typ, text, uni=False, signed=False, mask=False, b01=False):
        self.typ, self.text, self.uni, self.signed, self.mask, self.b01 = typ, text, uni, signed, mask, b01
    def vec(self):
        """the C value (a mask as 0 / 1)"""
        if not self.uni:
            return '(%s & 1u)' % self.text if self.mask else self.text
        if self.typ == 'f':
            return 'SPL(%s)' % self.text
        return 'SPLU((uint32_t)(%s))' % self.text
    def ivec(self, signed=False):
        if self.typ != 'i':
            raise SoaUnsup('integer use of a float')
        v = self.vec()
        if signed and (self.uni or self.mask or not self.signed):
            return '((v4si)%s)' % v
        if not signed and self.signed and not self.uni:
            return '((v4su)%s)' % v
        return v
    def asmask(self):
        """all ones where the value is not zero"""
        if self.mask:
            return self.text
        if self.b01 and not self.uni:
            return '(-%s)' % self.text
        return '((v4su)(%s != SPLU(0u)))' % self.ivec()

_SIMPLE = re.compile(r'^(?:[A-Za-z_]\w*|BC\([A-Za-z_]\w*, \d\)|SPLU?\([^()]*\)|\(\(v4sf\)\(?[A-Za-z_]\w*\)?\))$')

def _istr(x):
    return x.text if x.uni else None

class Soa:
    """the four-period code of one plan vertex (residue r of the period P) of one pass"""
    def __init__(self, vn, N, P, front, r, kv, arrays, filled, ug, tmp, residue_filled, stored):
        self.vn, self.N, self.P, self.front, self.r, self.kv = vn, N, P, front, r, kv
        self.arrays, self.filled = arrays, filled
        self.ug = ug                    # one-vertex Gen for what is the same for every vertex
        self.tmp = tmp                  # [counter] shared by the residues of a loop
        self.lines = []
        self.done = {}
        self.hm, self.cm = {}, {}
        self.residue_filled = residue_filled
        self.prestore = False
        self.stored = stored            # (residue, array text): stored in this iteration so far (all residues)

    # names
    def new(self):
        self.tmp[0] += 1
        return 's%d' % self.tmp[0]

    def vidx(self, d, l):
        """the vertex of lane l, d vertices from this one"""
        o = self.r + d + self.P * l
        return '(k + %d)' % o if o >= 0 else '(k - %d)' % -o

    def rel(self, n):
        h = self.vn.home(n, self.hm, self.N)
        if h < 0:
            return h, None
        m = self.cm.setdefault(h, {})
        return h, self.vn.canon(n, h, m, self.N)

    # materialising
    def mat_vec(self, v):
        if v.comps is None:
            return v
        out = []
        for c in v.comps:
            if _SIMPLE.match(c):
                out.append(c)
            else:
                nm = self.new()
                self.lines.append('v4sf %s = %s;' % (nm, c))
                out.append(nm)
        return Vec(out)

    def mat_lane(self, x):
        if x.uni or _SIMPLE.match(x.text):
            return x
        nm = self.new()
        if x.signed:
            self.lines.append('v4si %s = %s;' % (nm, x.text))
        else:
            self.lines.append('%s %s = %s;' % ('v4sf' if x.typ == 'f' else 'v4su', nm, x.text))
        return Lane(x.typ, nm, False, x.signed, x.mask, x.b01)

    # memory
    def load4(self, addrs, typ_v=True):
        nm = self.new()
        self.lines.append('v4sf %s_0, %s_1, %s_2, %s_3;' % (nm, nm, nm, nm))
        self.lines.append('soa_ld4(%s, %s, %s, %s, &%s_0, &%s_1, &%s_2, &%s_3);' % (tuple(addrs) + (nm,) * 4))
        return Vec(['%s_%d' % (nm, c) for c in range(4)])

    def store4(self, addrs, v):
        self.lines.append('soa_st4(%s, %s, %s, %s, %s, %s, %s, %s);' % (tuple(addrs) + tuple(v.comp(c) for c in range(4))))

    def load4s(self, addr, stride):
        """four quadwords stride bytes apart from addr (the lanes' vertices, P apart)"""
        nm = self.new()
        self.lines.append('v4sf %s_0, %s_1, %s_2, %s_3;' % (nm, nm, nm, nm))
        self.lines.append('soa_ld4s(%s, %d, &%s_0, &%s_1, &%s_2, &%s_3);' % ((addr, stride) + (nm,) * 4))
        return Vec(['%s_%d' % (nm, c) for c in range(4)])

    def store4s(self, addr, stride, v):
        self.lines.append('soa_st4s(%s, %d, %s, %s, %s, %s);' % ((addr, stride) + tuple(v.comp(c) for c in range(4))))

    def in_load(self, j, d):
        IS = self.vn.IS
        return self.load4s('(vb + 16u * (%d + %d * %s))' % (1 + j, IS, self.vidx(d, 0)), 16 * IS * self.P)

    def arr_check(self, rt, d):
        """an array read of d vertices back: is every lane's vertex done by the time this code runs?"""
        P, r = self.P, self.r
        rs, po = (r + d) % P, (r + d) // P      # the source's residue and period (relative)
        if po >= 0 and d >= 0:
            # (this vertex itself: the pass 1 value)
            return
        # lanes l >= -po read a vertex of this iteration
        if -po > 3:
            return
        if rt in self.residue_filled.get(rs, ()):
            return                              # (pass 1's value, all done before this pass)
        if (rs, rt) in self.stored:
            return                              # (stored by this iteration already: every residue's array
                                                # values come first)
        if self.prestore:
            raise SoaUnsup('a vertex value made from an earlier one of the same four (a recurrence)')
        raise SoaUnsup('array value not stored in time')

    def arr_load(self, rt, d, typ):
        self.arr_check(rt, d)
        nm = self.arrays[rt][0]
        if typ == 'v':
            return self.load4(['(const uint8_t *)&%s[%s]' % (nm, self.vidx(d, l)) for l in range(4)])
        if self.P == 1:
            t = '%s(&%s[%s])' % ('soa_ldu' if typ == 'i' else 'soa_ldf', nm, self.vidx(d, 0))
        else:
            t = '((%s){%s})' % ('v4su' if typ == 'i' else 'v4sf', ', '.join('%s[%s]' % (nm, self.vidx(d, l)) for l in range(4)))
        return self.mat_lane(Lane(typ, t))

    def arr_store(self, rt, val, typ):
        nm = self.arrays[rt][0]
        if typ == 'v':
            self.store4(['(uint8_t *)&%s[%s]' % (nm, self.vidx(0, l)) for l in range(4)], val)
        else:
            t = val.vec()
            if self.P == 1:
                self.lines.append('%s(&%s[%s], %s);' % ('soa_stu' if typ == 'i' else 'soa_stf', nm, self.vidx(0, 0), t))
            else:
                v = self.mat_lane(Lane(typ, t)).text if not _SIMPLE.match(t) else t
                for l in range(4):
                    self.lines.append('%s[%s] = %s[%d];' % (nm, self.vidx(0, l), v, l))
        self.stored.add((self.r, rt))

    # nodes
    def ex(self, n):
        r = self.done.get(n.i)
        if r is not None:
            return r
        h, rt = self.rel(n)
        if h < 0:
            t = self.ug.ex(n)
            r = Vec(uni=t) if n.typ == 'v' else Lane(n.typ, t, True)
            self.done[n.i] = r
            return r
        if rt is not None and rt in self.arrays and n.kind == 'op':
            d = h - self.kv
            if d < 0 or (d == 0 and rt in self.filled):
                r = self.arr_load(rt, d, n.typ)
                self.done[n.i] = r
                return r
        ir = self.vn.input_ref(n, self.N)
        if ir is not None:
            vk, j = ir
            r = self.in_load(j, vk - self.kv)
        elif n.kind == 'op':
            args = [self.ex(x) for x in n.args]
            r = self.ev(parse(n.tmpl), args)
            if n.typ == 'v':
                if not isinstance(r, Vec):
                    raise SoaUnsup('vector node, not a vector')
                r = self.mat_vec(r) if r.comps is not None else r
            else:
                if not isinstance(r, Lane) or r.typ != n.typ:
                    if isinstance(r, Lane) and n.typ == 'i' and r.typ == 'i':
                        pass
                    else:
                        raise SoaUnsup('node type %s from %r' % (n.typ, n.tmpl))
                r = self.mat_lane(r)
            store = rt is not None and rt in self.arrays and h == self.kv and rt not in self.filled
            if store:
                self.arr_store(rt, r, n.typ)
        else:
            raise SoaUnsup('leaf %s of a vertex' % n.kind)
        self.done[n.i] = r
        return r

    def pre_stores(self, roots):
        """the values this residue keeps in arrays, first (lanes read each other's afterwards)"""
        seen = set()
        order = []
        def w(n):
            if n.i in seen:
                return
            seen.add(n.i)
            h, rt = self.rel(n)
            if h < 0:
                return
            for x in n.args:
                w(x)
            if rt is not None and rt in self.arrays and n.kind == 'op' and h == self.kv and rt not in self.filled:
                order.append(n)
        for x in roots:
            w(x)
        self.prestore = True
        for n in order:
            self.ex(n)
        self.prestore = False

    # template evaluation
    def ev(self, a, args):
        k = a[0]
        if k == 'ph':
            return args[a[1]]
        if k == 'num':
            return Lane('i', a[1], True)
        if k == 'id':
            if a[1] == 'VF0':
                return Vec(uni='VF0')
            raise SoaUnsup('identifier %s' % a[1])
        if k == 'call':
            return self.call(a[1], a[2], args)
        if k == 'bin':
            return self.binop(a[1], self.ev(a[2], args), self.ev(a[3], args))
        if k == 'un':
            x = self.ev(a[2], args)
            if not isinstance(x, Lane) or x.typ != 'i':
                raise SoaUnsup('unary %s on a vector' % a[1])
            if x.uni:
                return Lane('i', '(%s%s)' % (a[1], x.text), True)
            if a[1] == '!':
                return Lane('i', '(~%s)' % x.asmask(), mask=True)
            if a[1] == '~':
                return Lane('i', '(~%s)' % x.ivec())
            return Lane('i', '(-%s)' % x.ivec())
        if k == 'cast':
            x = self.ev(a[2], args)
            if not isinstance(x, Lane) or x.typ != 'i':
                raise SoaUnsup('cast of a vector')
            if x.uni:
                return Lane('i', '((%s)%s)' % (a[1], x.text), True)
            if a[1] == 'int16_t':
                return Lane('i', '(((v4si)(%s << 16)) >> 16)' % x.ivec(), False, True)
            if a[1] in ('uint32_t', 'int32_t'):
                return Lane('i', x.ivec(), False, a[1] == 'int32_t')
            if a[1] == 'uint16_t':
                return Lane('i', '(%s & 0xFFFFu)' % x.ivec())
            raise SoaUnsup('cast to %s' % a[1])
        if k == 'tern':
            c, x, y = self.ev(a[1], args), self.ev(a[2], args), self.ev(a[3], args)
            if not all(isinstance(v, Lane) and v.typ == 'i' for v in (c, x, y)):
                raise SoaUnsup('?: on vectors')
            if c.uni and x.uni and y.uni:
                return Lane('i', '(%s ? %s : %s)' % (c.text, x.text, y.text), True)
            m = self.mat_lane(Lane('i', c.asmask(), mask=True)).text
            if x.mask and y.mask:
                return Lane('i', '((%s & %s) | (%s & ~%s))' % (x.text, m, y.text, m), mask=True)
            return Lane('i', '((%s & %s) | (%s & ~%s))' % (x.ivec(), m, y.ivec(), m), b01=x.b01 and y.b01)
        raise SoaUnsup('node %s' % k)

    def binop(self, o, x, y):
        if isinstance(x, Vec) or isinstance(y, Vec):
            if not (isinstance(x, Vec) and isinstance(y, Vec)) or o not in '+-*':
                raise SoaUnsup('vector %s' % o)
            if x.uni is not None and y.uni is not None and x.comps is None and y.comps is None:
                return Vec(uni='(%s %s %s)' % (x.uni, o, y.uni))
            return Vec(['(%s %s %s)' % (x.comp(c), o, y.comp(c)) for c in range(4)])
        if x.typ != 'i' or y.typ != 'i':
            raise SoaUnsup('float %s' % o)
        if x.uni and y.uni:
            return Lane('i', '(%s %s %s)' % (x.text, o, y.text), True)
        if o in ('&', '|') and x.mask and y.mask:
            return Lane('i', '(%s %s %s)' % (x.text, o, y.text), mask=True)
        if o in ('+', '-', '*', '&', '|', '^', '<<', '>>'):
            sg = (x.signed and not x.uni) and o == '>>'
            if o == '<<' and y.uni and y.text in ('0', '0u'):
                return x
            b01 = o in ('&', '|') and (x.b01 or x.mask) and (y.b01 or y.mask)
            return Lane('i', '(%s %s %s)' % (x.ivec(sg), o, y.ivec(sg)), False, sg, b01=b01)
        if o in ('==', '!=') and y.uni and y.text in ('0', '0u') and (x.mask or x.b01):
            m = x.asmask()
            return Lane('i', m if o == '!=' else '(~%s)' % m, mask=True)
        if o in ('==', '!=', '<', '>', '<=', '>='):
            sg = (x.signed and not x.uni) or (y.signed and not y.uni)
            return Lane('i', '((v4su)(%s %s %s))' % (x.ivec(sg), o, y.ivec(sg)), mask=True)
        if o == '&&':
            return Lane('i', '(%s & %s)' % (x.asmask(), y.asmask()), mask=True)
        if o == '||':
            return Lane('i', '(%s | %s)' % (x.asmask(), y.asmask()), mask=True)
        raise SoaUnsup('integer %s' % o)

    def vecarg(self, a, args):
        v = self.ev(a, args)
        if not isinstance(v, Vec):
            raise SoaUnsup('expected a vector')
        return v

    def call(self, f, al, args):
        if f in ('CLN', 'CL', 'FTOI0', 'FTOI4', 'FTOI12', 'FTOI15', 'ITOF0', 'ITOF4', 'ITOF12', 'ITOF15'):
            x = self.vecarg(al[0], args)
            if x.comps is None:
                return Vec(uni='%s(%s)' % (f, x.uni))
            return Vec(['%s(%s)' % (f, c) for c in x.comps])
        if f in ('MADDB', 'MSUBB', 'MULB'):
            acc = self.vecarg(al[0], args) if f != 'MULB' else None
            a = self.vecarg(al[1 if acc else 0], args)
            b = self.vecarg(al[2 if acc else 1], args)
            n = _num(al[3 if acc else 2])
            if (acc is None or acc.comps is None) and a.comps is None and b.comps is None:
                if acc is None:
                    return Vec(uni='MULB(%s, %s, %d)' % (a.uni, b.uni, n))
                return Vec(uni='%s(%s, %s, %s, %d)' % (f, acc.uni, a.uni, b.uni, n))
            out = []
            for c in range(4):
                if a.comps is None and b.comps is not None:
                    # field c of the result: acc.c + b.n * a[c] (a by scalar)
                    if acc is None:
                        out.append('MULB(%s, %s, %d)' % (b.comps[n], a.uni, c))
                    else:
                        out.append('%s(%s, %s, %s, %d)' % (f, acc.comp(c), b.comps[n], a.uni, c))
                elif b.comps is None:
                    if acc is None:
                        out.append('MULB(%s, %s, %d)' % (a.comp(c), b.uni, n))
                    else:
                        out.append('%s(%s, %s, %s, %d)' % (f, acc.comp(c), a.comp(c), b.uni, n))
                else:
                    if acc is None:
                        out.append('VMULQ(%s, %s)' % (a.comp(c), b.comps[n]))
                    else:
                        out.append('%s(%s, %s, %s)' % ('VMLAQ' if f == 'MADDB' else 'VMLSQ', acc.comp(c), a.comp(c), b.comps[n]))
            return Vec(out)
        if f in ('MULS', 'MADDS', 'MSUBS'):
            acc = self.vecarg(al[0], args) if f != 'MULS' else None
            v = self.vecarg(al[1 if acc else 0], args)
            s = self.ev(al[2 if acc else 1], args)
            if not isinstance(s, Lane) or s.typ != 'f':
                raise SoaUnsup('MULS by a non-float')
            if v.comps is None and s.uni and (acc is None or acc.comps is None):
                return Vec(uni=('MULS(%s, %s)' % (v.uni, s.text)) if acc is None else '%s(%s, %s, %s)' % (f, acc.uni, v.uni, s.text))
            out = []
            for c in range(4):
                if s.uni:
                    out.append(('MULS(%s, %s)' % (v.comp(c), s.text)) if acc is None else '%s(%s, %s, %s)' % (f, acc.comp(c), v.comp(c), s.text))
                else:
                    out.append(('VMULQ(%s, %s)' % (v.comp(c), s.text)) if acc is None else '%s(%s, %s, %s)' % ('VMLAQ' if f == 'MADDS' else 'VMLSQ', acc.comp(c), v.comp(c), s.text))
            return Vec(out)
        if f == 'BC':
            v = self.vecarg(al[0], args)
            n = _num(al[1])
            if v.comps is None:
                return Vec(uni='BC(%s, %d)' % (v.uni, n))
            return Vec([v.comps[n]] * 4)
        if f == 'SH':
            v = self.vecarg(al[0], args)
            ix = [_num(x) for x in al[1:5]]
            if v.comps is None:
                return Vec(uni='SH(%s, %d, %d, %d, %d)' % ((v.uni,) + tuple(ix)))
            return Vec([v.comps[i] for i in ix])
        if f == 'SEL':
            m = al[0]
            if m[0] != 'lit' or m[1] != 'v4su' or len(m[2]) != 4:
                raise SoaUnsup('SEL mask')
            lanes = []
            for e in m[2]:
                if e == ('un', '~', ('num', '0u')):
                    lanes.append(True)
                elif e == ('num', '0u'):
                    lanes.append(False)
                else:
                    raise SoaUnsup('SEL mask lane %r' % (e,))
            x, y = self.vecarg(al[1], args), self.vecarg(al[2], args)
            if x.comps is None and y.comps is None:
                return Vec(uni='SEL(((v4su){%s}), %s, %s)' % (', '.join('~0u' if b else '0u' for b in lanes), x.uni, y.uni))
            return Vec([x.comp(c) if lanes[c] else y.comp(c) for c in range(4)])
        if f == 'VSETU':
            v = self.vecarg(al[0], args)
            l = _num(al[1])
            x = self.ev(al[2], args)
            if not isinstance(x, Lane) or x.typ != 'i':
                raise SoaUnsup('VSETU of a non-integer')
            if v.comps is None and x.uni:
                return Vec(uni='VSETU(%s, %d, %s)' % (v.uni, l, x.text))
            cs = [v.comp(c) for c in range(4)]
            cs[l] = '((v4sf)%s)' % x.ivec()
            return Vec(cs)
        if f == 'VLANEU':
            v = self.vecarg(al[0], args)
            l = _num(al[1])
            if v.comps is None:
                return Lane('i', 'VLANEU(%s, %d)' % (v.uni, l), True)
            return Lane('i', '((v4su)%s)' % v.comps[l])
        if f in ('VMAX', 'VMIN'):
            x, y = self.vecarg(al[0], args), self.vecarg(al[1], args)
            if x.comps is None and y.comps is None:
                return Vec(uni='%s(%s, %s)' % (f, x.uni, y.uni))
            return Vec(['%s(%s, %s)' % (f, x.comp(c), y.comp(c)) for c in range(4)])
        if f == 'CSELV':
            c = self.ev(al[0], args)
            x, y = self.vecarg(al[1], args), self.vecarg(al[2], args)
            if not isinstance(c, Lane) or c.typ != 'i':
                raise SoaUnsup('CSELV condition')
            if c.uni and x.comps is None and y.comps is None:
                return Vec(uni='CSELV(%s, %s, %s)' % (c.text, x.uni, y.uni))
            if c.uni:
                return Vec(['((%s) ? %s : %s)' % (c.text, x.comp(i), y.comp(i)) for i in range(4)])
            m = self.mat_lane(Lane('i', c.asmask(), mask=True)).text
            out = []
            for i in range(4):
                xa, ya = x.comp(i), y.comp(i)
                out.append(xa if xa == ya else 'SEL(%s, %s, %s)' % (m, xa, ya))
            return Vec(out)
        if f == 'VDIV' or f == 'VRSQRT':
            nv, cn, dv, cd = self.vecarg(al[0], args), _num(al[1]), self.vecarg(al[2], args), _num(al[3])
            if nv.comps is None and dv.comps is None:
                return Lane('f', '%s(%s, %d, %s, %d)' % (f, nv.uni, cn, dv.uni, cd), True)
            return Lane('f', '%s4(%s, %s)' % (f, nv.comp(cn), dv.comp(cd)))
        if f == 'CLIPF':
            x, y = self.vecarg(al[0], args), self.vecarg(al[1], args)
            if x.comps is None and y.comps is None:
                return Lane('i', 'CLIPF(%s, %s)' % (x.uni, y.uni), True)
            return Lane('i', 'CLIPF4(%s, %s, %s, %s)' % (x.comp(0), x.comp(1), x.comp(2), y.comp(3)))
        if f == 'MACF':
            v = self.vecarg(al[0], args)
            m = _num(al[1])
            if v.comps is None:
                return Lane('i', 'MACF(%s, %d)' % (v.uni, m), True)
            return Lane('i', 'MACF4(%s, %s, %s, %s, %d)' % (v.comp(0), v.comp(1), v.comp(2), v.comp(3), m))
        raise SoaUnsup('macro %s' % f)

PRELUDE = r"""
/* ---- four vertices at once (tools/vu/vusoa.py): field c of four vertices in one vector ---- */
#define SPLU(x) ((v4su){(x), (x), (x), (x)})
extern int g_vu_soa;
extern volatile uint32_t g_ab_mask;   /* (IW_AB=tail, bit 16: the last vertices one at a time) */   /* the four-period loops on (1) or off (0): gs_vu1.c (IW_VU_SOA) */
#if defined(__ARM_NEON)
/* four quadwords to four fields and back: a 4 x 4 transpose (two VTRNs, two VSWPs) */
#define SOA_T4(a, b, c, d) __asm__("vtrn.32 %q0, %q1\n\tvtrn.32 %q2, %q3\n\tvswp %f0, %e2\n\tvswp %f1, %e3" : "+w"(a), "+w"(b), "+w"(c), "+w"(d))
static inline __attribute__((always_inline)) void soa_ld4(const uint8_t *p0, const uint8_t *p1, const uint8_t *p2, const uint8_t *p3, v4sf *x, v4sf *y, v4sf *z, v4sf *w) {
    v4sf a = LDQ(p0), b = LDQ(p1), c = LDQ(p2), d = LDQ(p3);
    SOA_T4(a, b, c, d);
    *x = a; *y = b; *z = c; *w = d;
}
static inline __attribute__((always_inline)) void soa_st4(uint8_t *p0, uint8_t *p1, uint8_t *p2, uint8_t *p3, v4sf x, v4sf y, v4sf z, v4sf w) {
    SOA_T4(x, y, z, w);
    STQ(p0, x); STQ(p1, y); STQ(p2, z); STQ(p3, w);
}
/* the same with the four quadwords stride bytes apart: one pointer, stepped by the loads themselves (no address
   per lane to keep) */
static inline __attribute__((always_inline)) void soa_ld4s(const uint8_t *p, int stride, v4sf *x, v4sf *y, v4sf *z, v4sf *w) {
    v4sf a, b, c, d;
    __asm__("vld1.32 {%q0}, [%4], %5\n\tvld1.32 {%q1}, [%4], %5\n\tvld1.32 {%q2}, [%4], %5\n\tvld1.32 {%q3}, [%4]"
            : "=&w"(a), "=&w"(b), "=&w"(c), "=&w"(d), "+r"(p) : "r"(stride) : "memory");
    SOA_T4(a, b, c, d);
    *x = a; *y = b; *z = c; *w = d;
}
static inline __attribute__((always_inline)) void soa_st4s(uint8_t *p, int stride, v4sf x, v4sf y, v4sf z, v4sf w) {
    SOA_T4(x, y, z, w);
    __asm__ volatile("vst1.32 {%q1}, [%0], %5\n\tvst1.32 {%q2}, [%0], %5\n\tvst1.32 {%q3}, [%0], %5\n\tvst1.32 {%q4}, [%0]"
                     : "+r"(p) : "w"(x), "w"(y), "w"(z), "w"(w), "r"(stride) : "memory");
}
/* the same with only the first n (1-3) of the four stored: a batch's last vertices, fewer than four, through the
   four at a time loop (the lanes past them computed from whatever lies there, and not stored) */
static inline __attribute__((always_inline)) void soa_st4s_n(uint8_t *p, int stride, v4sf x, v4sf y, v4sf z, v4sf w, uint32_t n) {
    SOA_T4(x, y, z, w);
    STQ(p, x);
    if (n > 1) STQ(p + stride, y);
    if (n > 2) STQ(p + 2 * stride, z);
}
/* the first min(n, 4) of the four: the whole groups and the last one through one body (VUSOA_UNIFIED) */
static inline __attribute__((always_inline)) void soa_st4s_m(uint8_t *p, int stride, v4sf x, v4sf y, v4sf z, v4sf w, uint32_t n) {
    if (__builtin_expect(n >= 4, 1)) {
        soa_st4s(p, stride, x, y, z, w);
        return;
    }
    soa_st4s_n(p, stride, x, y, z, w, n);
}
#else
static inline __attribute__((always_inline)) void soa_ld4(const uint8_t *p0, const uint8_t *p1, const uint8_t *p2, const uint8_t *p3, v4sf *x, v4sf *y, v4sf *z, v4sf *w) {
    v4sf a = LDQ(p0), b = LDQ(p1), c = LDQ(p2), d = LDQ(p3);
    v4sf t0 = __builtin_shuffle(a, b, (v4si){0, 4, 1, 5}), t1 = __builtin_shuffle(a, b, (v4si){2, 6, 3, 7});
    v4sf t2 = __builtin_shuffle(c, d, (v4si){0, 4, 1, 5}), t3 = __builtin_shuffle(c, d, (v4si){2, 6, 3, 7});
    *x = __builtin_shuffle(t0, t2, (v4si){0, 1, 4, 5});
    *y = __builtin_shuffle(t0, t2, (v4si){2, 3, 6, 7});
    *z = __builtin_shuffle(t1, t3, (v4si){0, 1, 4, 5});
    *w = __builtin_shuffle(t1, t3, (v4si){2, 3, 6, 7});
}
static inline __attribute__((always_inline)) void soa_st4(uint8_t *p0, uint8_t *p1, uint8_t *p2, uint8_t *p3, v4sf x, v4sf y, v4sf z, v4sf w) {
    v4sf t0 = __builtin_shuffle(x, y, (v4si){0, 4, 1, 5}), t1 = __builtin_shuffle(x, y, (v4si){2, 6, 3, 7});
    v4sf t2 = __builtin_shuffle(z, w, (v4si){0, 4, 1, 5}), t3 = __builtin_shuffle(z, w, (v4si){2, 6, 3, 7});
    STQ(p0, __builtin_shuffle(t0, t2, (v4si){0, 1, 4, 5}));
    STQ(p1, __builtin_shuffle(t0, t2, (v4si){2, 3, 6, 7}));
    STQ(p2, __builtin_shuffle(t1, t3, (v4si){0, 1, 4, 5}));
    STQ(p3, __builtin_shuffle(t1, t3, (v4si){2, 3, 6, 7}));
}
static inline __attribute__((always_inline)) void soa_ld4s(const uint8_t *p, int stride, v4sf *x, v4sf *y, v4sf *z, v4sf *w) {
    soa_ld4(p, p + stride, p + 2 * stride, p + 3 * stride, x, y, z, w);
}
static inline __attribute__((always_inline)) void soa_st4s(uint8_t *p, int stride, v4sf x, v4sf y, v4sf z, v4sf w) {
    soa_st4(p, p + stride, p + 2 * stride, p + 3 * stride, x, y, z, w);
}
static inline __attribute__((always_inline)) void soa_st4s_n(uint8_t *p, int stride, v4sf x, v4sf y, v4sf z, v4sf w, uint32_t n) {
    v4sf t0 = __builtin_shuffle(x, y, (v4si){0, 4, 1, 5}), t1 = __builtin_shuffle(x, y, (v4si){2, 6, 3, 7});
    v4sf t2 = __builtin_shuffle(z, w, (v4si){0, 4, 1, 5}), t3 = __builtin_shuffle(z, w, (v4si){2, 6, 3, 7});
    STQ(p, __builtin_shuffle(t0, t2, (v4si){0, 1, 4, 5}));
    if (n > 1) STQ(p + stride, __builtin_shuffle(t0, t2, (v4si){2, 3, 6, 7}));
    if (n > 2) STQ(p + 2 * stride, __builtin_shuffle(t1, t3, (v4si){0, 1, 4, 5}));
}
static inline __attribute__((always_inline)) void soa_st4s_m(uint8_t *p, int stride, v4sf x, v4sf y, v4sf z, v4sf w, uint32_t n) {
    if (n >= 4) {
        soa_st4s(p, stride, x, y, z, w);
        return;
    }
    soa_st4s_n(p, stride, x, y, z, w, n);
}
#endif
static inline v4su soa_ldu(const uint32_t *p) { v4su v; memcpy(&v, p, 16); return v; }
static inline void soa_stu(uint32_t *p, v4su v) { memcpy(p, &v, 16); }
static inline v4sf soa_ldf(const float *p) { v4sf v; memcpy(&v, p, 16); return v; }
static inline void soa_stf(float *p, v4sf v) { memcpy(p, &v, 16); }
static inline uint32_t soa_any(v4su m) { return (m[0] | m[1] | m[2] | m[3]) != 0; }
/* CLIP of four vertices: the six flags each (x, y, z against |w|), as CLIPF one vertex */
static inline v4su CLIPF4(v4sf x, v4sf y, v4sf z, v4sf w) {
    v4sf aw = (v4sf)((v4su)w & 0x7FFFFFFFu), nw = -aw;
    return ((v4su)(x > aw) & 1u) | ((v4su)(x < nw) & 2u) | ((v4su)(y > aw) & 4u) | ((v4su)(y < nw) & 8u) |
           ((v4su)(z > aw) & 16u) | ((v4su)(z < nw) & 32u);
}
/* the MAC flags of four vertices (as MACF: zero and sign of the fields in m) */
static inline v4su MACF4(v4sf x, v4sf y, v4sf z, v4sf w, int m) {
    v4su f = SPLU(0u);
    v4sf c4[4] = {x, y, z, w};
    for (int c = 0; c < 4; c++)
        if ((m >> (3 - c)) & 1) {
            v4su u = (v4su)c4[c];
            f |= (v4su)((u & 0x7F800000u) == 0) & (1u << (3 - c));
            f |= (v4su)((v4si)u < 0) & (0x10u << (3 - c));
        }
    return f;
}
#if defined(__ARM_NEON)
#define VMULQ(a, b) ({ v4sf r_; __asm__("vmul.f32 %q0, %q1, %q2" : "=w"(r_) : "w"(a), "w"(b)); r_; })
#define VMLAQ(acc, a, b) ({ v4sf r_ = (acc); __asm__("vmla.f32 %q0, %q1, %q2" : "+w"(r_) : "w"(a), "w"(b)); r_; })
#define VMLSQ(acc, a, b) ({ v4sf r_ = (acc); __asm__("vmls.f32 %q0, %q1, %q2" : "+w"(r_) : "w"(a), "w"(b)); r_; })
/* DIV of four vertices: the VFP's division lane by lane (as vu_div), then vu_divsel's selects */
static inline v4sf VDIV4(v4sf n, v4sf d) {
    float q0, q1, q2, q3;
    __asm__("vdiv.f32 %0, %1, %2" : "=t"(q0) : "t"(n[0]), "t"(d[0]));
    __asm__("vdiv.f32 %0, %1, %2" : "=t"(q1) : "t"(n[1]), "t"(d[1]));
    __asm__("vdiv.f32 %0, %1, %2" : "=t"(q2) : "t"(n[2]), "t"(d[2]));
    __asm__("vdiv.f32 %0, %1, %2" : "=t"(q3) : "t"(n[3]), "t"(d[3]));
    v4sf qv = CL(((v4sf){q0, q1, q2, q3}));
    v4sf sp = SEL((v4su)(n < SPL(0.0f)), SPL(-VU_MAXF), SPL(VU_MAXF));
    return SEL((v4su)(d == SPL(0.0f)), sp, qv);
}
static inline v4sf VRSQRT4(v4sf n, v4sf d) {
    v4sf r;
    for (int i = 0; i < 4; i++) r[i] = vu_rsqrt(SPL(n[i]), 0, SPL(d[i]), 0);
    return r;
}
#else
#define VMULQ(a, b) ((a) * (b))
#define VMLAQ(acc, a, b) ((acc) + (a) * (b))
#define VMLSQ(acc, a, b) ((acc) - (a) * (b))
static inline v4sf VDIV4(v4sf n, v4sf d) {
    v4sf r;
    for (int i = 0; i < 4; i++) r[i] = vu_div(n[i], d[i]);
    return r;
}
static inline v4sf VRSQRT4(v4sf n, v4sf d) {
    v4sf r;
    for (int i = 0; i < 4; i++) r[i] = vu_rsqrt(n[i], d[i]);
    return r;
}
#endif
"""
