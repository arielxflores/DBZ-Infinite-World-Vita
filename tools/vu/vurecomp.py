#!/usr/bin/env python3
"""VU1 micro programs to C, ahead of time.

    python3 tools/vu/vurecomp.py SLUS_218.42 gen-usa/vu1_rec.c [extra program images ...]

The game uploads its VU1 programs from the executable (VIF MPG blocks in the data; grouped into programs here).
Each program becomes one C function that runs it from a given instruction until its end (E bit + the delay
slot), with the semantics of the interpreter in runtime/gsref/gs_vu1.c: the upper instruction's result is
committed after the lower one ran, branches and the end take effect one instruction later, the Q register, the
clipping flags and the MAC flags arrive through the same pipelines (vu1_state.h).

The registers live in locals of GCC's vector type (four floats: NEON on the Vita, SSE on the PC), so one VU
instruction is a handful of vector instructions; results are clamped like the interpreter's (no infinities, no
NaNs). MAC flags are only made by the instructions whose flags a flag instruction can see (see mac_relevant).

At run time (gs_vu1.c) a call goes to the compiled program whose image is in micro memory; anything else (an
entry point that was not compiled, a program that is not here) runs in the interpreter.

Extra program images (from IW_VU_DUMP on a host run) are files named vu1_<start hex>_<anything>.bin holding the
program's words from that instruction address.
"""
import os, re, struct, sys
sys.path.insert(0, os.path.dirname(__file__))
import vuscan
NO_SPEC = bool(os.environ.get('VUREC_NO_SPEC'))

COMP = 'xyzw'

def fnv64(words):
    h = 1469598103934665603
    for w in words:
        h = ((h ^ w) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return h

def programs_from_elf(path):
    b = open(path, 'rb').read()
    blocks = sorted(vuscan.find_mpg(vuscan.elf_segments(b)))
    progs = []
    for va, num, addr, words in blocks:
        if progs:
            p = progs[-1]
            if 0 <= va - p['vaend'] <= 64 and addr * 8 == p['end']:
                p['words'] += list(words); p['end'] += num * 8; p['vaend'] = va + 4 + num * 8
                continue
        progs.append(dict(start=addr * 8, end=addr * 8 + num * 8, words=list(words), vaend=va + 4 + num * 8))
    return progs

class Unsupported(Exception):
    pass

def V(n):
    return 'VF0' if n == 0 else 'V%d' % n

def lane(n, c):
    if n == 0:
        return '1.0f' if c == 3 else '0.0f'
    return 'V%d[%d]' % (n, c)

def vi(n):
    return '0u' if n == 0 else 'i%d' % n

def mask_const(m):
    """a field mask (x = 8 ... w = 1) as a vector constant"""
    return '((v4su){%s})' % ', '.join('~0u' if (m >> (3 - c)) & 1 else '0u' for c in range(4))

def commit_to(dst, val, m):
    if m == 15:
        return '%s = %s;' % (dst, val)
    return '%s = SEL(%s, %s, %s);' % (dst, mask_const(m), val, dst)

class Prog:
    def __init__(self, start, words, name):
        self.start = start // 8
        self.n = len(words) // 2
        self.name = name
        self.lo = [words[2 * k] for k in range(self.n)]
        self.hi = [words[2 * k + 1] for k in range(self.n)]

    def end(self):
        return self.start + self.n

    def inside(self, pc):
        return self.start <= pc < self.end()

    def at(self, pc):
        k = pc - self.start
        return self.lo[k], self.hi[k]

    # ---------------------------------------------------------------- analysis
    def lower_kind(self, pc):
        lo, hi = self.at(pc)
        if hi & 0x80000000:
            return None
        lop = lo >> 25
        is_ = (lo >> 11) & 31
        imm11 = ((lo & 0x7FF) ^ 0x400) - 0x400
        tgt = (pc + 1 + imm11) & 0x7FF
        if lop in (0x20, 0x21, 0x28, 0x29, 0x2C, 0x2D, 0x2E, 0x2F):
            return ('branch', tgt, lop == 0x21, lop in (0x20, 0x21))
        if lop in (0x24, 0x25):
            return ('jr', is_, lop == 0x25, True)
        return None

    def is_fmac(self, pc):
        """the upper instruction makes MAC flags (as the interpreter decides)"""
        lo, hi = self.at(pc)
        if hi == 0x2FF:
            return False
        dest = (hi >> 21) & 15
        op, fd, bc = hi & 0x3F, (hi >> 6) & 31, hi & 3
        if op < 0x3C:
            if op == 0x2E:
                return True     # OPMSUB: x, y, z whatever dest says
            if dest == 0 or (0x10 <= op <= 0x17) or op in (0x1D, 0x1F, 0x2B, 0x2F):
                return False
            return True
        sp = (fd << 2) | bc
        if sp in (0x2E,):
            return True     # OPMULA: x, y, z whatever dest says
        if dest == 0 or (0x10 <= sp <= 0x17) or sp in (0x1D, 0x1F, 0x2F):
            return False
        return True

    def reads_mac_at(self, pc):
        lo, hi = self.at(pc)
        return not (hi & 0x80000000) and (lo >> 25) in (0x14, 0x16, 0x17, 0x18, 0x1A, 0x1B)

    def analyse(self):
        labels = {self.start}
        for pc in range(self.start, self.end()):
            lo, hi = self.at(pc)
            k = self.lower_kind(pc)
            ebit = hi & 0x40000000
            if k:
                if pc + 1 < self.end():
                    if self.lower_kind(pc + 1):
                        raise Unsupported('branch in a branch delay slot at %d' % pc)
                    if self.at(pc + 1)[1] & 0x40000000 and not ebit:
                        raise Unsupported('end in a branch delay slot at %d' % pc)
                if k[0] == 'branch' and self.inside(k[1]):
                    labels.add(k[1])
                if k[2]:
                    labels.add(pc + 2)
            if ebit:
                labels.add(pc + 2)        # MSCNT continues there
        self.labels = set(l for l in labels if self.inside(l))
        self.reads_mac = any(self.reads_mac_at(pc) for pc in range(self.start, self.end()))
        self.mac_ops = self.mac_relevant() if self.reads_mac else set()

    def succ(self, pc):
        """instructions that can run right after pc (a superset)"""
        out = set()
        prev = pc - 1
        if prev >= self.start and self.at(prev)[1] & 0x40000000:
            return out     # the delay slot of the end
        if prev >= self.start:
            k = self.lower_kind(prev)
            if k:
                if k[0] == 'branch':
                    if self.inside(k[1]): out.add(k[1])
                else:
                    out |= self.labels
        if pc + 1 < self.end():
            out.add(pc + 1)
        return out

    def mac_relevant(self):
        """the flag-making instructions whose MAC flags a flag instruction may see: on every path to a reading
        instruction, the last one at least four instructions before it"""
        preds = {pc: set() for pc in range(self.start, self.end())}
        for pc in range(self.start, self.end()):
            for s in self.succ(pc):
                preds[s].add(pc)
        rel = set()
        for j in range(self.start, self.end()):
            if not self.reads_mac_at(j):
                continue
            seen = set()
            work = [(p, 1) for p in preds[j]]
            while work:
                p, d = work.pop()
                if (p, d) in seen:
                    continue
                seen.add((p, d))
                if d >= 4 and self.is_fmac(p):
                    rel.add(p)
                    continue
                for q in preds[p]:
                    work.append((q, min(d + 1, 4)))
        return rel

    # ---------------------------------------------------------------- the Q and clipping pipelines, at compile time
    def pipe_kind(self, pc):
        lo, hi = self.at(pc)
        r = set()
        if hi != 0x2FF:
            op, fd, bc = hi & 0x3F, (hi >> 6) & 31, hi & 3
            if op < 0x3C:
                if op in (0x1C, 0x20, 0x21, 0x24, 0x25): r.add('qread')
            else:
                sp = (fd << 2) | bc
                if sp in (0x1C, 0x20, 0x21, 0x24, 0x25): r.add('qread')
                if sp == 0x1F: r.add('clip')
        if not (hi & 0x80000000):
            lop = lo >> 25
            if lop in (0x10, 0x12, 0x13, 0x1C): r.add('cread')
            if lop == 0x11: r.add('cset')
            if lop == 0x40 and (lo & 0x3F) >= 0x3C:
                sp = (((lo >> 6) & 31) << 2) | (lo & 3)
                if sp in (0x38, 0x39): r.add('div')
                if sp == 0x3A: r.add('rsqrt')
                if sp == 0x3B: r.add('waitq')
        return r

    @staticmethod
    def q_next(k, st, commit):
        """Q state at the next instruction: (d, L, early) = the last DIV was d instructions before, latency L, and its
        result was already put in Q for another path's sake (commit: Q_ = QP_ at this instruction); (99, 0, False)
        settled"""
        if 'div' in k: return (1, 7, False)
        if 'rsqrt' in k: return (1, 13, False)
        if 'waitq' in k: return (99, 0, False)
        if st[0] < st[1]: return (st[0] + 1, st[1], st[2] or commit)
        return (99, 0, False)

    @staticmethod
    def c_next(k, st):
        """clipping state at the next instruction: the CLIPs of the last three instructions (bit 0 the latest)"""
        if 'cset' in k: return 0
        return ((st << 1) | (1 if 'clip' in k else 0)) & 7

    def pipelines(self):
        """The pipelines' states at the start of each instruction, over every path from the entry points (the start,
        and after an end: MSCNT). At an entry both are settled (the prologue settles what the previous program left:
        nothing reads Q or the flags early enough for that to show). Each state must be the same on every path where
        it matters: a read, a DIV, an end; else the program is left to the interpreter."""
        n = self.end()
        self.pk = {pc: self.pipe_kind(pc) for pc in range(self.start, n)}
        self.entries = {self.start} | {pc + 2 for pc in range(self.start, n) if self.at(pc)[1] & 0x40000000 and self.inside(pc + 2)}
        qin = {pc: set() for pc in range(self.start, n)}
        cin = {pc: set() for pc in range(self.start, n)}
        for e in self.entries:
            qin[e].add((99, 0, False)); cin[e].add(0)
        commit = lambda pc: any(x[0] == x[1] for x in qin[pc])
        work = list(self.entries)
        while work:
            pc = work.pop()
            for t in self.succ_all(pc):
                qn = {self.q_next(self.pk[pc], x, commit(pc)) for x in qin[pc]}
                cn = {self.c_next(self.pk[pc], x) for x in cin[pc]}
                if not (qn <= qin[t] and cn <= cin[t]):
                    qin[t] |= qn; cin[t] |= cn
                    work.append(t)
        self.qin, self.cin = qin, cin
        for pc in range(self.start, n):
            k, Q, C = self.pk[pc], qin[pc], cin[pc]
            if not Q:
                continue
            settled = {x[0] >= x[1] for x in Q}
            # (a result arriving on one path and not yet on another is put in Q for both: no one may look before
            # the other's arrives)
            early = any(x[0] < x[1] and (x[2] or commit(pc)) for x in Q)
            if k & {'qread', 'div', 'rsqrt'} and (len(settled) > 1 or early):
                raise Unsupported('Q differs by path at %d' % pc)
            if 'cread' in k and len({bin(x).count('1') for x in C}) > 1:
                raise Unsupported('clipping flags differ by path at %d' % pc)

    def succ_all(self, pc):
        """the instructions that can run right after pc (in the program; an end goes nowhere)"""
        out = set()
        if self.at(pc)[1] & 0x40000000:
            if pc + 1 < self.end():
                out.add(pc + 1)    # the end's delay slot
            return out
        prev = pc - 1
        if prev >= self.start and self.at(prev)[1] & 0x40000000:
            return out     # the delay slot of the end
        if prev >= self.start:
            k = self.lower_kind(prev)
            if k:
                if k[0] == 'branch':
                    if self.inside(k[1]): out.add(k[1])
                    if not k[3] and pc + 1 < self.end(): out.add(pc + 1)
                else:
                    out |= self.labels
                return out
        if pc + 1 < self.end():
            out.add(pc + 1)
        return out

    def exit_state(self, last):
        """(Q ready in how many cycles after the last one, or 0; the clipping results still on their way, bit d = d
        instructions before the last) when the program stops after instruction last"""
        cm = any(x[0] == x[1] for x in self.qin[last])
        Q = {self.q_next(self.pk[last], x, cm) for x in self.qin[last]}
        C = {((x << 1) | (1 if 'clip' in self.pk[last] else 0)) & 15 for x in self.cin[last]}
        qr = {(x[1] + 1 - x[0]) if x[0] <= x[1] else 0 for x in Q}
        if len(qr) > 1 or len(C) > 1 or any(x[2] for x in Q if x[0] <= x[1]):
            raise Unsupported('pipeline state at the end differs by path (after %d)' % last)
        return (qr.pop() if qr else 0), (C.pop() if C else 0)

    def exit_code(self, last):
        qr, cp = self.exit_state(last)
        return 'QRX_ = %du; CPX_ = %du;' % (qr, cp)

    # ---------------------------------------------------------------- upper instruction
    def upper(self, pc):
        """(code computing r, commit statements)"""
        lo, hi = self.at(pc)
        if hi == 0x000002FF:
            return [], []
        dest = (hi >> 21) & 15
        ft, fs, fd = (hi >> 16) & 31, (hi >> 11) & 31, (hi >> 6) & 31
        op, bc = hi & 0x3F, hi & 3
        A, B = V(fs), V(ft)
        BCv = 'BC(%s, %d)' % (B, bc)
        Q, I = 'SPL(Q_)', 'SPL(I)'
        reads_q = False
        target = None
        m = dest
        expr = None
        code = []
        if op < 0x3C:
            target = 'fd'
            g = op >> 2
            if op < 0x1C:
                expr = ['CLN(%s + %s)' % (A, BCv), 'CLN(%s - %s)' % (A, BCv), 'CLN(MADDB(ACC, %s, %s, %d))' % (A, B, bc),
                        'CLN(MSUBB(ACC, %s, %s, %d))' % (A, B, bc), 'VMAX(%s, %s)' % (A, BCv), 'VMIN(%s, %s)' % (A, BCv),
                        'CLN(MULB(%s, %s, %d))' % (A, B, bc)][g]
            elif op == 0x2E:
                expr = 'CLN(ACC - SH(%s, 1, 2, 0, 3) * SH(%s, 2, 0, 1, 3))' % (A, B)
                m = 0xE
            else:
                if op in (0x1C, 0x20, 0x21, 0x24, 0x25):
                    reads_q = True
                t = {0x1C: 'CL(MULS(%s, Q_))' % A, 0x1D: 'VMAX(%s, %s)' % (A, I), 0x1E: 'CL(MULS(%s, I))' % A,
                     0x1F: 'VMIN(%s, %s)' % (A, I), 0x20: 'CL(%s + %s)' % (A, Q), 0x21: 'CL(MADDS(ACC, %s, Q_))' % A,
                     0x22: 'CL(%s + %s)' % (A, I), 0x23: 'CL(MADDS(ACC, %s, I))' % A, 0x24: 'CL(%s - %s)' % (A, Q),
                     0x25: 'CL(MSUBS(ACC, %s, Q_))' % A, 0x26: 'CL(%s - %s)' % (A, I), 0x27: 'CL(MSUBS(ACC, %s, I))' % A,
                     0x28: 'CLN(%s + %s)' % (A, B), 0x29: 'CLN(ACC + %s * %s)' % (A, B), 0x2A: 'CLN(%s * %s)' % (A, B),
                     0x2B: 'VMAX(%s, %s)' % (A, B), 0x2C: 'CLN(%s - %s)' % (A, B), 0x2D: 'CLN(ACC - %s * %s)' % (A, B),
                     0x2F: 'VMIN(%s, %s)' % (A, B)}
                if op not in t:
                    raise Unsupported('upper %02x at %d' % (op, pc))
                expr = t[op]
        else:
            sp = (fd << 2) | bc
            target = 'acc'
            g = sp >> 2
            if sp < 0x10:
                expr = ['CLN(%s + %s)' % (A, BCv), 'CLN(%s - %s)' % (A, BCv), 'CLN(MADDB(ACC, %s, %s, %d))' % (A, B, bc),
                        'CLN(MSUBB(ACC, %s, %s, %d))' % (A, B, bc)][g]
            elif 0x10 <= sp <= 0x13:   # ITOF
                expr = 'ITOF%d(%s)' % ([0, 4, 12, 15][sp - 0x10], A)
                target = 'ft'
            elif 0x14 <= sp <= 0x17:   # FTOI
                expr = 'FTOI%d(%s)' % ([0, 4, 12, 15][sp - 0x14], A)
                target = 'ft'
            elif 0x18 <= sp <= 0x1B:
                expr = 'CLN(MULB(%s, %s, %d))' % (A, B, bc)
            elif sp == 0x1C:
                reads_q = True; expr = 'CL(MULS(%s, Q_))' % A
            elif sp == 0x1D:
                expr = '((v4sf)((v4su)%s & 0x7FFFFFFFu))' % A
                target = 'ft'
            elif sp == 0x1E:
                expr = 'CL(MULS(%s, I))' % A
            elif sp == 0x1F:    # CLIP
                self.uses_clip = True
                return (['CH_ = CH_ << 6 | CLIPF(%s, %s);' % (V(fs), V(ft))], [])
            elif sp in (0x20, 0x21, 0x24, 0x25):
                reads_q = True
                expr = {0x20: 'CL(%s + %s)' % (A, Q), 0x21: 'CL(MADDS(ACC, %s, Q_))' % A, 0x24: 'CL(%s - %s)' % (A, Q),
                        0x25: 'CL(MSUBS(ACC, %s, Q_))' % A}[sp]
            elif sp in (0x22, 0x23, 0x26, 0x27):
                expr = {0x22: 'CL(%s + %s)' % (A, I), 0x23: 'CL(MADDS(ACC, %s, I))' % A, 0x26: 'CL(%s - %s)' % (A, I),
                        0x27: 'CL(MSUBS(ACC, %s, I))' % A}[sp]
            elif sp == 0x28: expr = 'CLN(%s + %s)' % (A, B)
            elif sp == 0x29: expr = 'CLN(ACC + %s * %s)' % (A, B)
            elif sp == 0x2A: expr = 'CLN(%s * %s)' % (A, B)
            elif sp == 0x2C: expr = 'CLN(%s - %s)' % (A, B)
            elif sp == 0x2D: expr = 'CLN(ACC - %s * %s)' % (A, B)
            elif sp == 0x2E:   # OPMULA
                expr = 'CLN(SH(%s, 1, 2, 0, 3) * SH(%s, 2, 0, 1, 3))' % (A, B)
                m = 0xE
            elif sp == 0x2F:
                return [], []
            else:
                raise Unsupported('upper special %02x at %d' % (sp, pc))
        if m == 0:
            return [], []
        code.append('r = %s;' % expr)
        if pc in self.mac_ops:
            code.append('{ Reg t_; memcpy(&t_, &r, 16); vu_mac_sync(cyc); vu_mac_push(cyc, &t_, %d); }' % m)
        if target == 'acc':
            commit = [commit_to('ACC', 'r', m)]
        else:
            reg = fd if target == 'fd' else ft
            commit = [commit_to(V(reg), 'r', m)] if reg != 0 else []
        return code, commit

    # ---------------------------------------------------------------- lower instruction
    def lower(self, pc):
        """(code, branch): branch = ('cond', expr, target, link) / ('jr', expr, link) / None"""
        lo, hi = self.at(pc)
        if hi & 0x80000000 or lo == 0x8000033C:
            return [], None
        lop = lo >> 25
        it, is_, id_ = (lo >> 16) & 31, (lo >> 11) & 31, (lo >> 6) & 31
        ld = (lo >> 21) & 15
        LD = [c for c in range(4) if (ld >> (3 - c)) & 1]
        imm11 = ((lo & 0x7FF) ^ 0x400) - 0x400
        imm15 = ((lo >> 10) & 0x7800) | (lo & 0x7FF)
        code = []
        def setvi(r, e):
            if r & 15:
                code.append('i%d = (%s) & 0xFFFFu;' % (r & 15, e))
        Vi = lambda r: vi(r & 15)
        mem = lambda a: 'VUMEM(%s)' % a
        link = (pc + 2) & 0x7FF
        tgt = (pc + 1 + imm11) & 0x7FF
        def load_q(reg, addr):
            if reg and ld:
                code.append('{ v4sf t_ = LDQ(%s); %s }' % (mem(addr), commit_to(V(reg), 't_', ld)))
        def store_q(reg, addr):
            if not ld:
                return
            if ld == 15:
                code.append('STQ(%s, %s);' % (mem(addr), V(reg)))
            else:
                code.append('{ uint8_t *m_ = %s; STQ(m_, SEL(%s, %s, LDQ(m_))); }' % (mem(addr), mask_const(ld), V(reg)))
        if lop == 0x00:   # LQ
            load_q(it, '(int32_t)%s + %d' % (Vi(is_), imm11))
        elif lop == 0x01:   # SQ
            store_q(is_, '(int32_t)%s + %d' % (Vi(it), imm11))
        elif lop == 0x04:   # ILW
            code.append('{ const uint8_t *m_ = %s;' % mem('(int32_t)%s + %d' % (Vi(is_), imm11)))
            for c in LD: setvi(it, 'ld32(m_ + %d)' % (c * 4))
            code.append('}')
        elif lop == 0x05:   # ISW
            code.append('{ uint8_t *m_ = %s;' % mem('(int32_t)%s + %d' % (Vi(is_), imm11)))
            for c in LD: code.append('  st32(m_ + %d, %s);' % (c * 4, Vi(it)))
            code.append('}')
        elif lop == 0x08: setvi(it, '%s + %du' % (Vi(is_), imm15))
        elif lop == 0x09: setvi(it, '%s - %du' % (Vi(is_), imm15))
        elif lop in (0x10, 0x11, 0x12, 0x13, 0x1C):
            self.uses_clip = True
            kpend = bin(next(iter(self.cin[pc]))).count('1') + (1 if 'clip' in self.pk[pc] else 0) if self.cin[pc] else 0
            CV = 'CVIS(%d)' % kpend
            if lop == 0x10: setvi(1, '%s == 0x%xu' % (CV, lo & 0xFFFFFF))
            elif lop == 0x11: code.append('CH_ = 0x%xu;' % (lo & 0xFFFFFF))
            elif lop == 0x12: setvi(1, '(%s & 0x%xu) != 0' % (CV, lo & 0xFFFFFF))
            elif lop == 0x13: setvi(1, '((%s | 0x%xu) & 0xFFFFFFu) == 0xFFFFFFu' % (CV, lo & 0xFFFFFF))
            else: setvi(it, '%s & 0xFFFu' % CV)
        elif lop == 0x14: code.append('vu_mac_sync(cyc);'); setvi(1, '(((gVu1.mac >> 16) & 0x3F) | gVu1.statusSticky) == 0x%xu' % (lo & 0xFFF))
        elif lop == 0x15: code.append('gVu1.statusSticky = 0x%xu;' % (lo & 0xFC0))
        elif lop == 0x16: code.append('vu_mac_sync(cyc);'); setvi(it, '(((gVu1.mac >> 16) & 0x3F) | gVu1.statusSticky) & 0x%xu' % (((lo >> 10) & 0x800) | (lo & 0x7FF)))
        elif lop == 0x17: code.append('vu_mac_sync(cyc);'); setvi(it, '(((gVu1.mac >> 16) & 0x3F) | gVu1.statusSticky) | 0x%xu' % (((lo >> 10) & 0x800) | (lo & 0x7FF)))
        elif lop == 0x18: code.append('vu_mac_sync(cyc);'); setvi(it, '(gVu1.mac & 0xFFFFu) == %s' % Vi(is_))
        elif lop == 0x1A: code.append('vu_mac_sync(cyc);'); setvi(it, 'gVu1.mac & 0xFFFFu & %s' % Vi(is_))
        elif lop == 0x1B: code.append('vu_mac_sync(cyc);'); setvi(it, '(gVu1.mac & 0xFFFFu) | %s' % Vi(is_))
        elif lop == 0x20: return code, ('cond', '1', tgt, None)
        elif lop == 0x21: return code, ('cond', '1', tgt, (it, link))
        elif lop == 0x24: return code, ('jr', '(%s & 0x7FFu)' % Vi(is_), None)
        elif lop == 0x25: return code, ('jr', '(%s & 0x7FFu)' % Vi(is_), (it, link))
        elif lop == 0x28: return code, ('cond', '%s == %s' % (Vi(it), Vi(is_)), tgt, None)
        elif lop == 0x29: return code, ('cond', '%s != %s' % (Vi(it), Vi(is_)), tgt, None)
        elif lop == 0x2C: return code, ('cond', '(int16_t)%s < 0' % Vi(is_), tgt, None)
        elif lop == 0x2D: return code, ('cond', '(int16_t)%s > 0' % Vi(is_), tgt, None)
        elif lop == 0x2E: return code, ('cond', '(int16_t)%s <= 0' % Vi(is_), tgt, None)
        elif lop == 0x2F: return code, ('cond', '(int16_t)%s >= 0' % Vi(is_), tgt, None)
        elif lop == 0x40:
            f = lo & 0x3F
            if f < 0x3C:
                if f == 0x30: setvi(id_, '%s + %s' % (Vi(is_), Vi(it)))
                elif f == 0x31: setvi(id_, '%s - %s' % (Vi(is_), Vi(it)))
                elif f == 0x32:
                    imm5 = (((lo >> 6) & 31) ^ 16) - 16
                    setvi(it, '%s + (uint32_t)%d' % (Vi(is_), imm5))
                elif f == 0x34: setvi(id_, '%s & %s' % (Vi(is_), Vi(it)))
                elif f == 0x35: setvi(id_, '%s | %s' % (Vi(is_), Vi(it)))
                else: raise Unsupported('lower 40/%02x at %d' % (f, pc))
            else:
                sp = (id_ << 2) | (lo & 3)
                fsf, ftf = (lo >> 21) & 3, (lo >> 23) & 3
                if sp == 0x30:   # MOVE
                    if it and ld: code.append(commit_to(V(it), V(is_), ld))
                elif sp == 0x31:   # MR32
                    if it and ld: code.append(commit_to(V(it), 'SH(%s, 1, 2, 3, 0)' % V(is_), ld))
                elif sp == 0x34:   # LQI
                    load_q(it, Vi(is_))
                    setvi(is_, '%s + 1' % Vi(is_))
                elif sp == 0x35:   # SQI
                    store_q(is_, Vi(it))
                    setvi(it, '%s + 1' % Vi(it))
                elif sp == 0x36:   # LQD
                    setvi(is_, '%s - 1' % Vi(is_))
                    load_q(it, Vi(is_))
                elif sp == 0x37:   # SQD
                    setvi(it, '%s - 1' % Vi(it))
                    store_q(is_, Vi(it))
                elif sp == 0x38:   # DIV
                    code.append('QP_ = VDIV(%s, %d, %s, %d);' % (V(is_), fsf, V(it), ftf))
                elif sp == 0x39:   # SQRT
                    code.append('QP_ = sqrtf(fabsf(%s));' % lane(it, ftf))
                elif sp == 0x3A:   # RSQRT
                    code.append('QP_ = VRSQRT(%s, %d, %s, %d);' % (V(is_), fsf, V(it), ftf))
                elif sp == 0x3B:   # WAITQ
                    code.append('Q_ = QP_;')
                elif sp == 0x3C:   # MTIR
                    setvi(it, 'f2u(%s)' % lane(is_, fsf))
                elif sp == 0x3D:   # MFIR
                    if it and ld:
                        code.append('{ int32_t x_ = (int16_t)%s; %s }' % (Vi(is_), commit_to(V(it), '((v4sf)(v4si){x_, x_, x_, x_})', ld)))
                elif sp == 0x3E:   # ILWR
                    code.append('{ const uint8_t *m_ = %s;' % mem(Vi(is_)))
                    for c in LD: setvi(it, 'ld32(m_ + %d)' % (c * 4))
                    code.append('}')
                elif sp == 0x3F:   # ISWR
                    code.append('{ uint8_t *m_ = %s;' % mem(Vi(is_)))
                    for c in LD: code.append('  st32(m_ + %d, %s);' % (c * 4, Vi(it)))
                    code.append('}')
                elif sp == 0x64:   # MFP
                    if it and ld: code.append(commit_to(V(it), 'SPL(gVu1.p)', ld))
                elif sp == 0x68: setvi(it, 'gVu1.top')
                elif sp == 0x69: setvi(it, 'gVu1.itop')
                elif sp == 0x6C: code.append('GsVu1_Kick(%s);' % Vi(is_))
                elif sp == 0x7B: pass   # WAITP
                else:
                    raise Unsupported('lower special %02x at %d' % (sp, pc))
        else:
            raise Unsupported('lower %02x at %d' % (lop, pc))
        return code, None

    # ---------------------------------------------------------------- one instruction
    def body(self, pc):
        lo, hi = self.at(pc)
        out = ['/* %d: %08x %08x */ cyc++;' % (pc, hi, lo)]
        if any(x[0] == x[1] for x in self.qin.get(pc, ())):
            out.append('Q_ = QP_;')
        if hi & 0x80000000:
            out.append('I = u2f(0x%08xu);' % lo)
        ucode, commit = self.upper(pc)
        lcode, br = self.lower(pc)
        out += ucode + lcode + commit
        return out, br

    def emit(self):
        self.analyse()
        self.pipelines()
        self.uses_clip = any(k & {'clip', 'cread', 'cset'} for k in self.pk.values())
        L = []
        w = L.append
        regs_f, regs_i = set(), set()
        for k in range(self.n):
            lo, hi = self.lo[k], self.hi[k]
            regs_f |= {(hi >> 16) & 31, (hi >> 11) & 31, (hi >> 6) & 31}
            if not (hi & 0x80000000):
                for r in ((lo >> 16) & 31, (lo >> 11) & 31, (lo >> 6) & 31):
                    regs_f.add(r); regs_i.add(r & 15)
        regs_f.discard(0); regs_i.discard(0)
        # (build 223) the function's head: the registers in, then the jump to the entry (dispatch: a JR's target)
        def head(fname, entry, disp):
            H = ['static uint32_t %s(uint32_t pc) {' % fname] + entry
            for r in sorted(regs_f):
                H.append('    v4sf V%d = LDQ((const uint8_t *)&gVu1.vf[%d]);' % (r, r))
            for r in sorted(regs_i):
                H.append('    uint32_t i%d = gVu1.vi[%d];' % (r, r))
            H.append('    v4sf ACC = LDQ((const uint8_t *)&gVu1.acc), r;')
            H.append('    float I = gVu1.i;')
            H.append('    uint32_t cyc = gVu1.cycle, next = 0, bt = 0, jt = 0;')
            H.append('    float Q_ = gVu1.qReady ? gVu1.qPending : gVu1.q, QP_ = gVu1.qPending;   /* settled at the entry */')
            H.append('    uint32_t QRX_ = 0, CPX_ = 0;')
            if self.uses_clip:
                H.append('    uint64_t CH_ = gVu1.clipLatest;   /* the clipping results so far, six bits each, the latest lowest */')
            H.append('    (void)r; (void)bt; (void)jt; (void)QRX_; (void)CPX_;')
            if not isinstance(disp, set):
                H.append('    goto L%d;' % disp[0])
                disp = disp[1]
            H.append('dispatch:')
            H.append('    switch (pc) {')
            for l in sorted(disp):
                H.append('    case %d: goto L%d;' % (l, l))
            H.append('    default: next = VU_REC_INTERP | pc; goto out;')
            H.append('    }')
            return H
        L += head('vp_%s' % self.name, [], self.labels)
        gotos = set()

        def emit_instr(pc, indent='    '):
            code, br = self.body(pc)
            for line in code:
                if line: w(indent + line)
            return br

        def link_code(lk):
            return ('i%d = %du;' % (lk[0] & 15, lk[1])) if lk and lk[0] & 15 else ''

        def goto(t, last):
            if self.inside(t):
                gotos.add(t)
                return 'goto L%d;' % t
            return '{ %s next = VU_REC_INTERP | %d; goto out; }' % (self.exit_code(last), t)

        body_at = len(L)
        pc = self.start
        while pc < self.end():
            w('@L%d' % pc)
            lo, hi = self.at(pc)
            br = emit_instr(pc)
            if hi & 0x40000000:
                if br:
                    lk = br[3] if br[0] == 'cond' else br[2]
                    if lk: w('    ' + link_code(lk))
                if pc + 1 < self.end():
                    w('    {')
                    br2 = emit_instr(pc + 1, '        ')
                    if br2:
                        lk = br2[3] if br2[0] == 'cond' else br2[2]
                        if lk: w('        ' + link_code(lk))
                    w('    }')
                w('    %s next = %d; goto out;' % (self.exit_code(pc + 1 if pc + 1 < self.end() else pc), (pc + 2) & 0x7FF))
            elif br:
                if br[0] == 'cond':
                    if br[1] != '1':
                        w('    bt = %s;' % br[1])
                    if br[3]: w('    ' + link_code(br[3]))
                else:
                    w('    jt = %s;' % br[1])
                    if br[2]: w('    ' + link_code(br[2]))
                if pc + 1 < self.end():
                    w('    {')
                    emit_instr(pc + 1, '        ')
                    w('    }')
                last = pc + 1 if pc + 1 < self.end() else pc
                if br[0] == 'cond':
                    if br[1] == '1':
                        w('    ' + goto(br[2], last))
                    else:
                        w('    if (bt) ' + goto(br[2], last))
                        w('    ' + goto(pc + 2, last))
                else:
                    w('    %s pc = jt; goto dispatch;' % self.exit_code(last))
            pc += 1
        w('    %s next = VU_REC_INTERP | %d;' % (self.exit_code(self.end() - 1), self.end() & 0x7FF))
        # labels: only where something jumps
        used = self.labels | gotos
        owner, cur = [], None
        for k in range(body_at, len(L)):
            if L[k].startswith('@L'):
                cur = int(L[k][2:])
                L[k] = ('L%d:' % cur) if cur in used else ''
            owner.append(cur)
        body = L[body_at:]

        # the registers the code writes go back
        def tail(reach):
            wf, wi = set(), set()
            for k, line in enumerate(body):
                if reach is None or owner[k] in reach:
                    wf |= {int(x) for x in re.findall(r'\bV(\d+) = ', line)}
                    wi |= {int(x) for x in re.findall(r'\bi(\d+) = ', line)}
            T = ['out:', '    gVu1.q = Q_; gVu1.qPending = QP_; gVu1.qReady = QRX_ ? cyc + QRX_ : 0;']
            if self.uses_clip:
                T.append('    vu_clip_put(cyc, CH_, CPX_);')
            for r in sorted(regs_f & wf):
                T.append('    STQ((uint8_t *)&gVu1.vf[%d], V%d);' % (r, r))
            for r in sorted(regs_i & wi):
                T.append('    gVu1.vi[%d] = (uint16_t)i%d;' % (r, r))
            T += ['    STQ((uint8_t *)&gVu1.acc, ACC);', '    gVu1.i = I; gVu1.cycle = cyc;', '    return next;', '}']
            return T

        # (build 223) a function of its own for each entry whose JRs' targets are known (a subroutine's return to
        # its BAL): only that entry's code reached, its registers loaded only where read, stored only where written
        # (a mesh's constants, MSCAL 0, loaded all 32 and stored back every one the program writes anywhere)
        spec = {}
        if not NO_SPEC:
            for e in sorted(self.entries):
                r = self.entry_paths(e)
                if r:
                    spec[e] = r
        self.n_spec = len(spec)
        out = []
        for e, (reach, targets) in sorted(spec.items()):
            mine = [line for k, line in enumerate(body) if owner[k] in reach]
            out += head('vp_%s_e%d' % (self.name, e), [], (e, targets)) + mine + tail(reach) + ['']
        if spec and len(spec) == len(self.entries):
            out.append('static uint32_t vp_%s(uint32_t pc) {' % self.name)
            out.append('    switch (pc) {')
            for e in sorted(spec):
                out.append('    case %d: return vp_%s_e%d(pc);' % (e, self.name, e))
            out.append('    default: return VU_REC_INTERP | pc;   /* (not an entry point: the pipelines are only known from those) */')
            out.append('    }')
            out.append('}')
        else:
            entry = ['    switch (pc) {']
            for e in sorted(spec):
                entry.append('    case %d: return vp_%s_e%d(pc);' % (e, self.name, e))
            rest = sorted(set(self.entries) - set(spec))
            entry.append('    %s break;' % ' '.join('case %d:' % e for e in rest))
            entry.append('    default: return VU_REC_INTERP | pc;   /* (not an entry point: the pipelines are only known from those) */')
            entry.append('    }')
            out += head('vp_%s' % self.name, entry, self.labels) + body + tail(None)
        return [l for l in out if l != '']

    def entry_paths(self, e):
        """(build 223) (the instructions entry e reaches, the targets of its JRs) when each JR on the way finds one
        link (a BAL's or JALR's return address) in its register on every path to it; None otherwise (the entry
        then stays in the whole program's function)"""
        n = self.end()
        jr, wr, lk = {}, {}, {}
        for pc in range(self.start, n):
            k = self.lower_kind(pc)
            if k and k[0] == 'jr' and not (self.at(pc)[1] & 0x40000000):
                jr[pc] = k[1] & 15
            code, br = self.lower(pc)
            wr[pc] = {int(x) for x in re.findall(r'\bi(\d+) = ', '\n'.join(code))}
            l = (br[3] if br[0] == 'cond' else br[2]) if br else None
            lk[pc] = (l[0] & 15, l[1]) if l and l[0] & 15 else None
        st = {e: (None,) * 16}
        tgt = {}
        work = [e]
        while work:
            pc = work.pop()
            s = st[pc]
            if pc in jr:
                v = s[jr[pc]] if jr[pc] else 0
                if v is None or v not in self.labels or (pc + 1) in self.labels:
                    return None
                tgt[pc] = v
            s2 = list(s)
            for r in wr[pc]:
                s2[r] = None
            if lk[pc]:
                s2[lk[pc][0]] = lk[pc][1]
            s2 = tuple(s2)
            prev = pc - 1
            if prev in jr and not (self.at(pc)[1] & 0x40000000):
                succ = {tgt[prev]}
            else:
                succ = set(self.succ_all(pc))
                # (a delay slot something jumps to: the generated code goes on to the next instruction from there)
                if prev >= self.start and self.lower_kind(prev) and pc in self.labels and pc + 1 < n:
                    succ.add(pc + 1)
            for t in succ:
                if t not in st:
                    st[t] = s2
                    work.append(t)
                else:
                    m = tuple(a if a == b else None for a, b in zip(st[t], s2))
                    if m != st[t]:
                        st[t] = m
                        work.append(t)
        for pc, v in tgt.items():
            if (st[pc][jr[pc]] if jr[pc] else 0) != v:
                return None
        return set(st), set(tgt.values())

PRELUDE = r'''#include <math.h>
#include <stdint.h>
#include <string.h>
#include "vu1_state.h"

typedef float v4sf __attribute__((vector_size(16)));
typedef uint32_t v4su __attribute__((vector_size(16)));
typedef int32_t v4si __attribute__((vector_size(16)));
#ifdef __clang__
#define SH4_1(v, a, b, c, d) __builtin_shufflevector((v), (v), a, b, c, d)
#define SH4_2(u, v, a, b, c, d) __builtin_shufflevector((u), (v), a, b, c, d)
#else
#define SH4_1(v, a, b, c, d) __builtin_shuffle((v), (v4si){a, b, c, d})
#define SH4_2(u, v, a, b, c, d) __builtin_shuffle((u), (v), (v4si){a, b, c, d})
#endif
#define VF0 ((v4sf){0.0f, 0.0f, 0.0f, 1.0f})
#define SPL(x) ((v4sf){(x), (x), (x), (x)})
#define SH(v, a, b, c, d) SH4_1((v), a, b, c, d)
#define SEL(m, a, b) ((v4sf)(((v4su)(a) & (m)) | ((v4su)(b) & ~(m))))
#define VUMEM(a) (gVu1.mem + (((uint32_t)(a)) & 0x3FFu) * 16)
/* No infinities (nor NaNs): the largest finite value instead, as the interpreter's clampf. On the Vita NEON's
   min / max (this file is built with -funsafe-math-optimizations, so that GCC uses NEON for the float vectors at
   all), on the PC SSE's. A NaN, which the VU never makes from clamped values, becomes a large value either way. */
#if defined(VU_NOCLAMP)
#define CL(x) (x)
#endif
/* Results are only clamped where an overflow can come from: products with Q (1 / a w near 0) and I. Elsewhere the
   values are vertex data and matrices; an infinity converts (FTOI) to the same saturated integer as the clamped
   largest value would. VU_FULLCLAMP: clamp everything, as the interpreter does. */
#if defined(VU_FULLCLAMP)
#define CLN(x) CL(x)
#else
#define CLN(x) (x)
#endif
#if defined(__ARM_NEON)
#include <arm_neon.h>
#if !defined(VU_NOCLAMP)
static inline v4sf CL(v4sf x) {
    return (v4sf)vminq_f32(vmaxq_f32((float32x4_t)x, vdupq_n_f32(-3.40282347e38f)), vdupq_n_f32(3.40282347e38f));
}
#endif
static inline v4sf bc0(v4sf v) { return (v4sf)vdupq_lane_f32(vget_low_f32((float32x4_t)v), 0); }
static inline v4sf bc1(v4sf v) { return (v4sf)vdupq_lane_f32(vget_low_f32((float32x4_t)v), 1); }
static inline v4sf bc2(v4sf v) { return (v4sf)vdupq_lane_f32(vget_high_f32((float32x4_t)v), 0); }
static inline v4sf bc3(v4sf v) { return (v4sf)vdupq_lane_f32(vget_high_f32((float32x4_t)v), 1); }
#define BC(v, n) bc##n(v)
/* multiplies by one field of a register (or by Q / I): NEON's by-scalar forms, no broadcast first */
#define HALF_(b, n) ((n) < 2 ? vget_low_f32((float32x4_t)(b)) : vget_high_f32((float32x4_t)(b)))
#define MULB(a, b, n) ((v4sf)vmulq_lane_f32((float32x4_t)(a), HALF_(b, n), (n) & 1))
#define MADDB(acc, a, b, n) ((v4sf)vmlaq_lane_f32((float32x4_t)(acc), (float32x4_t)(a), HALF_(b, n), (n) & 1))
#define MSUBB(acc, a, b, n) ((v4sf)vmlsq_lane_f32((float32x4_t)(acc), (float32x4_t)(a), HALF_(b, n), (n) & 1))
#define MULS(a, s) ((v4sf)vmulq_n_f32((float32x4_t)(a), (s)))
#define MADDS(acc, a, s) ((v4sf)vmlaq_n_f32((float32x4_t)(acc), (float32x4_t)(a), (s)))
#define MSUBS(acc, a, s) ((v4sf)vmlsq_n_f32((float32x4_t)(acc), (float32x4_t)(a), (s)))
#elif defined(__SSE__)
#include <xmmintrin.h>
#if !defined(VU_NOCLAMP)
static inline v4sf CL(v4sf x) {
    return (v4sf)_mm_min_ps(_mm_max_ps((__m128)x, _mm_set1_ps(-3.40282347e38f)), _mm_set1_ps(3.40282347e38f));
}
#endif
#define BC(v, n) SH4_1((v), n, n, n, n)
#else
#if !defined(VU_NOCLAMP)
static inline v4sf CL(v4sf x) {
    v4su u = (v4su)x;
    v4su e = (v4su)((u & 0x7F800000u) == 0x7F800000u);
    return (v4sf)((e & ((u & 0x80000000u) | 0x7F7FFFFFu)) | (~e & u));
}
#endif
#define BC(v, n) SH4_1((v), n, n, n, n)
#endif
#if !defined(__ARM_NEON)
#define MULB(a, b, n) ((a) * BC(b, n))
#define MADDB(acc, a, b, n) ((acc) + (a) * BC(b, n))
#define MSUBB(acc, a, b, n) ((acc) - (a) * BC(b, n))
#define MULS(a, s) ((a) * SPL(s))
#define MADDS(acc, a, s) ((acc) + (a) * SPL(s))
#define MSUBS(acc, a, s) ((acc) - (a) * SPL(s))
#endif
static inline uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline float u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static inline uint32_t ld32(const uint8_t *p) { uint32_t u; memcpy(&u, p, 4); return u; }
static inline void st32(uint8_t *p, uint32_t u) { memcpy(p, &u, 4); }
static inline v4sf LDQ(const uint8_t *p) { v4sf v; memcpy(&v, p, 16); return v; }
static inline void STQ(uint8_t *p, v4sf v) { memcpy(p, &v, 16); }
static inline v4sf VMAX(v4sf a, v4sf b) { return SEL((v4su)(a > b), a, b); }
static inline v4sf VMIN(v4sf a, v4sf b) { return SEL((v4su)(a < b), a, b); }
#define VU_MAXF 3.40282347e38f

#if defined(__ARM_NEON)
/* NEON's conversions are the VU's: truncating, saturating, the fixed point scale built in */
#define FTOI0(a) ((v4sf)vcvtq_s32_f32((float32x4_t)(a)))
#define FTOI4(a) ((v4sf)vcvtq_n_s32_f32((float32x4_t)(a), 4))
#define FTOI12(a) ((v4sf)vcvtq_n_s32_f32((float32x4_t)(a), 12))
#define FTOI15(a) ((v4sf)vcvtq_n_s32_f32((float32x4_t)(a), 15))
#define ITOF0(a) ((v4sf)vcvtq_f32_s32((int32x4_t)(a)))
#define ITOF4(a) ((v4sf)vcvtq_n_f32_s32((int32x4_t)(a), 4))
#define ITOF12(a) ((v4sf)vcvtq_n_f32_s32((int32x4_t)(a), 12))
#define ITOF15(a) ((v4sf)vcvtq_n_f32_s32((int32x4_t)(a), 15))
/* CLIP: the six flags from vector compares, one move to the integer side */
static inline uint32_t CLIPF(v4sf a, v4sf b) {
    float32x4_t w = vabsq_f32(vdupq_lane_f32(vget_high_f32((float32x4_t)b), 1));
    uint32x4_t gt = vcgtq_f32((float32x4_t)a, w), lt = vcltq_f32((float32x4_t)a, vnegq_f32(w));
    uint32x4_t bits = vorrq_u32(vandq_u32(gt, ((uint32x4_t){1, 4, 16, 0})), vandq_u32(lt, ((uint32x4_t){2, 8, 32, 0})));
    uint32x2_t s = vpadd_u32(vget_low_u32(bits), vget_high_u32(bits));
    return vget_lane_u32(vpadd_u32(s, s), 0);
}
static inline float32x2_t vu_lane2(v4sf v, int c) {
    float32x2_t h = c < 2 ? vget_low_f32((float32x4_t)v) : vget_high_f32((float32x4_t)v);
    return (c & 1) ? vdup_lane_f32(h, 1) : vdup_lane_f32(h, 0);
}
/* DIV / RSQRT without compares on the integer side: a zero divisor gives the largest value with the sign of the
   numerator, anything else is clamped */
static inline float vu_divsel(float32x2_t n, float32x2_t d, float q) {
    float32x2_t qv = vmin_f32(vmax_f32(vdup_n_f32(q), vdup_n_f32(-VU_MAXF)), vdup_n_f32(VU_MAXF));
    float32x2_t sp = vbsl_f32(vclt_f32(n, vdup_n_f32(0.0f)), vdup_n_f32(-VU_MAXF), vdup_n_f32(VU_MAXF));
    return vget_lane_f32(vbsl_f32(vceq_f32(d, vdup_n_f32(0.0f)), sp, qv), 0);
}
static inline float vu_div(v4sf vn, int cn, v4sf vd, int cd) {
    float32x2_t n = vu_lane2(vn, cn), d = vu_lane2(vd, cd);
    return vu_divsel(n, d, vget_lane_f32(n, 0) / vget_lane_f32(d, 0));
}
static inline float vu_rsqrt(v4sf vn, int cn, v4sf vd, int cd) {
    float32x2_t n = vu_lane2(vn, cn), d = vu_lane2(vd, cd);
    float r = sqrtf(fabsf(vget_lane_f32(d, 0)));
    return vu_divsel(vdup_n_f32(1.0f), vdup_n_f32(r), vget_lane_f32(n, 0) / r);
}
#define VDIV(n, cn, d, cd) vu_div((n), (cn), (d), (cd))
#define VRSQRT(n, cn, d, cd) vu_rsqrt((n), (cn), (d), (cd))
#else
static inline int32_t ftoi1(double v) { return v >= 2147483647.0 ? 0x7FFFFFFF : v <= -2147483648.0 ? (int32_t)0x80000000u : (int32_t)v; }
static inline v4sf FTOI(v4sf a, double k) {
    v4si r = {ftoi1((double)a[0] * k), ftoi1((double)a[1] * k), ftoi1((double)a[2] * k), ftoi1((double)a[3] * k)};
    return (v4sf)r;
}
#define FTOI0(a) FTOI((a), 1.0)
#define FTOI4(a) FTOI((a), 16.0)
#define FTOI12(a) FTOI((a), 4096.0)
#define FTOI15(a) FTOI((a), 32768.0)
#define ITOF0(a) (__builtin_convertvector((v4si)(a), v4sf))
#define ITOF4(a) (__builtin_convertvector((v4si)(a), v4sf) * (1.0f / 16.0f))
#define ITOF12(a) (__builtin_convertvector((v4si)(a), v4sf) * (1.0f / 4096.0f))
#define ITOF15(a) (__builtin_convertvector((v4si)(a), v4sf) * (1.0f / 32768.0f))
#if defined(__SSE__)
static inline uint32_t CLIPF(v4sf a, v4sf b) {
    __m128 w = _mm_andnot_ps(_mm_set1_ps(-0.0f), _mm_shuffle_ps((__m128)b, (__m128)b, 0xFF));
    uint32_t gt = (uint32_t)_mm_movemask_ps(_mm_cmpgt_ps((__m128)a, w));
    uint32_t lt = (uint32_t)_mm_movemask_ps(_mm_cmplt_ps((__m128)a, _mm_xor_ps(w, _mm_set1_ps(-0.0f))));
    return (gt & 1) | (lt & 1) << 1 | (gt & 2) << 1 | (lt & 2) << 2 | (gt & 4) << 2 | (lt & 4) << 3;
}
#else
static inline uint32_t CLIPF(v4sf a, v4sf b) {
    float w = fabsf(b[3]);
    return (a[0] > w) | (a[0] < -w) << 1 | (a[1] > w) << 2 | (a[1] < -w) << 3 | (a[2] > w) << 4 | (a[2] < -w) << 5;
}
#endif
static inline float vu_div(float n, float d) {
    return d != 0.0f ? vu_clampf(n / d) : ((n < 0.0f) != (d < 0.0f) || (n < 0.0f && d == 0.0f) ? -VU_MAXF : VU_MAXF);
}
static inline float vu_rsqrt(float n, float d) {
    float r = sqrtf(fabsf(d));
    return r != 0.0f ? vu_clampf(n / r) : VU_MAXF;
}
#define VDIV(n, cn, d, cd) vu_div((n)[cn], (d)[cd])
#define VRSQRT(n, cn, d, cd) vu_rsqrt((n)[cn], (d)[cd])
#endif

/* the pipelines (tools/vu/vurecomp.py works out when results arrive): Q_ the Q register, QP_ the result on its way;
   CH_ every clipping result so far, and CVIS(k) the flags as seen with the latest k results still on their way */
#define CVIS(k) ((uint32_t)(CH_ >> (6 * (k))) & 0xFFFFFFu)
/* the clipping results still on their way at the end (bit d: made d instructions before the last), for whatever runs
   next */
static void vu_clip_put(uint32_t cyc, uint64_t h, uint32_t pat) {
    int k = 0, j;
    for (int d = 0; d < 4; d++) k += (pat >> d) & 1;
    gVu1.clipLatest = (uint32_t)h & 0xFFFFFFu;
    gVu1.clip = (uint32_t)(h >> (6 * k)) & 0xFFFFFFu;
    gVu1.clipHead = 0;
    gVu1.clipCount = k;
    j = k - 1;
    for (int d = 3; d >= 0; d--) {
        if ((pat >> d) & 1) {
            gVu1.clipQueue[k - 1 - j].cycle = cyc - (uint32_t)d + 4;
            gVu1.clipQueue[k - 1 - j].value = (uint32_t)(h >> (6 * j)) & 0xFFFFFFu;
            j--;
        }
    }
}
'''

def main():
    elf, outpath = sys.argv[1], sys.argv[2]
    progs = programs_from_elf(elf)
    for extra in sys.argv[3:]:
        m = re.match(r'vu1_([0-9a-f]+)_', os.path.basename(extra))
        data = open(extra, 'rb').read()
        words = list(struct.unpack('<%dI' % (len(data) // 4), data))
        progs.append(dict(start=int(m.group(1), 16) * 8, end=int(m.group(1), 16) * 8 + len(words) * 4, words=words))
    seen = set()
    out = ['/* generated by tools/vu/vurecomp.py from %s: the VU1 programs, compiled */' % os.path.basename(elf), PRELUDE]
    table = []
    skipped = 0
    macs = 0
    nspec = nent = 0
    for p in progs:
        words = p['words']
        h = fnv64(words)
        key = (p['start'], h)
        if key in seen:
            continue
        seen.add(key)
        name = '%04x_%016x' % (p['start'] // 8, h)
        prog = Prog(p['start'], words, name)
        try:
            code = prog.emit()
        except Unsupported as e:
            print('program %s (%d instructions) not compiled: %s' % (name, prog.n, e))
            skipped += 1
            continue
        macs += len(prog.mac_ops)
        nspec += prog.n_spec
        nent += len(prog.entries)
        out += code + ['']
        table.append((p['start'], p['start'] + len(words) * 4, h, name))
    table.sort()
    out.append('const VuRecProg gVu1Rec[] = {')
    for s, e, h, name in table:
        out.append('    {0x%x, 0x%x, 0x%016xull, vp_%s, "%s"},' % (s, e, h, name, name))
    out.append('};')
    out.append('const int gVu1RecCount = %d;' % len(table))
    open(outpath, 'w').write('\n'.join(out) + '\n')
    print('%d programs compiled, %d not; %d instructions make MAC flags someone reads; %d of %d entries in functions of their own' % (len(table), skipped, macs, nspec, nent))

if __name__ == '__main__':
    main()
