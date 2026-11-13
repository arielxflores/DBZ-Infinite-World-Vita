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
        Q, I = 'SPL(gVu1.q)', 'SPL(I)'
        reads_q = False
        target = None
        m = dest
        expr = None
        code = []
        if op < 0x3C:
            target = 'fd'
            g = op >> 2
            if op < 0x1C:
                expr = ['CL(%s + %s)', 'CL(%s - %s)', 'CL(ACC + %s * %s)', 'CL(ACC - %s * %s)', 'VMAX(%s, %s)',
                        'VMIN(%s, %s)', 'CL(%s * %s)'][g] % (A, BCv)
            elif op == 0x2E:
                expr = 'CL(ACC - SH(%s, 1, 2, 0, 3) * SH(%s, 2, 0, 1, 3))' % (A, B)
                m = 0xE
            else:
                if op in (0x1C, 0x20, 0x21, 0x24, 0x25):
                    reads_q = True
                t = {0x1C: 'CL(%s * %s)' % (A, Q), 0x1D: 'VMAX(%s, %s)' % (A, I), 0x1E: 'CL(%s * %s)' % (A, I),
                     0x1F: 'VMIN(%s, %s)' % (A, I), 0x20: 'CL(%s + %s)' % (A, Q), 0x21: 'CL(ACC + %s * %s)' % (A, Q),
                     0x22: 'CL(%s + %s)' % (A, I), 0x23: 'CL(ACC + %s * %s)' % (A, I), 0x24: 'CL(%s - %s)' % (A, Q),
                     0x25: 'CL(ACC - %s * %s)' % (A, Q), 0x26: 'CL(%s - %s)' % (A, I), 0x27: 'CL(ACC - %s * %s)' % (A, I),
                     0x28: 'CL(%s + %s)' % (A, B), 0x29: 'CL(ACC + %s * %s)' % (A, B), 0x2A: 'CL(%s * %s)' % (A, B),
                     0x2B: 'VMAX(%s, %s)' % (A, B), 0x2C: 'CL(%s - %s)' % (A, B), 0x2D: 'CL(ACC - %s * %s)' % (A, B),
                     0x2F: 'VMIN(%s, %s)' % (A, B)}
                if op not in t:
                    raise Unsupported('upper %02x at %d' % (op, pc))
                expr = t[op]
        else:
            sp = (fd << 2) | bc
            target = 'acc'
            g = sp >> 2
            if sp < 0x10:
                expr = ['CL(%s + %s)', 'CL(%s - %s)', 'CL(ACC + %s * %s)', 'CL(ACC - %s * %s)'][g] % (A, BCv)
            elif 0x10 <= sp <= 0x13:   # ITOF
                k = ['1.0f', '(1.0f / 16.0f)', '(1.0f / 4096.0f)', '(1.0f / 32768.0f)'][sp - 0x10]
                expr = '(__builtin_convertvector((v4si)%s, v4sf) * %s)' % (A, k)
                target = 'ft'
            elif 0x14 <= sp <= 0x17:   # FTOI
                k = ['1.0', '16.0', '4096.0', '32768.0'][sp - 0x14]
                expr = 'FTOI(%s, %s)' % (A, k)
                target = 'ft'
            elif 0x18 <= sp <= 0x1B:
                expr = 'CL(%s * %s)' % (A, BCv)
            elif sp == 0x1C:
                reads_q = True; expr = 'CL(%s * %s)' % (A, Q)
            elif sp == 0x1D:
                expr = '((v4sf)((v4su)%s & 0x7FFFFFFFu))' % A
                target = 'ft'
            elif sp == 0x1E:
                expr = 'CL(%s * %s)' % (A, I)
            elif sp == 0x1F:    # CLIP
                return (['{ float w_ = fabsf(%s); uint32_t f_ = (%s > w_) | (%s < -w_) << 1 | (%s > w_) << 2 | (%s < -w_) << 3 | (%s > w_) << 4 | (%s < -w_) << 5;'
                         ' vu_clip_sync(cyc); vu_clip_push(cyc, f_); }' % (lane(ft, 3), lane(fs, 0), lane(fs, 0), lane(fs, 1),
                                                                         lane(fs, 1), lane(fs, 2), lane(fs, 2))], [])
            elif sp in (0x20, 0x21, 0x24, 0x25):
                reads_q = True
                expr = {0x20: 'CL(%s + %s)', 0x21: 'CL(ACC + %s * %s)', 0x24: 'CL(%s - %s)', 0x25: 'CL(ACC - %s * %s)'}[sp] % (A, Q)
            elif sp in (0x22, 0x23, 0x26, 0x27):
                expr = {0x22: 'CL(%s + %s)', 0x23: 'CL(ACC + %s * %s)', 0x26: 'CL(%s - %s)', 0x27: 'CL(ACC - %s * %s)'}[sp] % (A, I)
            elif sp == 0x28: expr = 'CL(%s + %s)' % (A, B)
            elif sp == 0x29: expr = 'CL(ACC + %s * %s)' % (A, B)
            elif sp == 0x2A: expr = 'CL(%s * %s)' % (A, B)
            elif sp == 0x2C: expr = 'CL(%s - %s)' % (A, B)
            elif sp == 0x2D: expr = 'CL(ACC - %s * %s)' % (A, B)
            elif sp == 0x2E:   # OPMULA
                expr = 'CL(SH(%s, 1, 2, 0, 3) * SH(%s, 2, 0, 1, 3))' % (A, B)
                m = 0xE
            elif sp == 0x2F:
                return [], []
            else:
                raise Unsupported('upper special %02x at %d' % (sp, pc))
        if m == 0:
            return [], []
        if reads_q:
            code.append('vu_q_sync(cyc);')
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
        elif lop == 0x10: code.append('vu_clip_sync(cyc);'); setvi(1, '(gVu1.clip & 0xFFFFFFu) == 0x%xu' % (lo & 0xFFFFFF))
        elif lop == 0x11: code.append('vu_clip_sync(cyc); gVu1.clip = gVu1.clipLatest = 0x%xu; gVu1.clipCount = 0;' % (lo & 0xFFFFFF))
        elif lop == 0x12: code.append('vu_clip_sync(cyc);'); setvi(1, '(gVu1.clip & 0x%xu) != 0' % (lo & 0xFFFFFF))
        elif lop == 0x13: code.append('vu_clip_sync(cyc);'); setvi(1, '((gVu1.clip | 0x%xu) & 0xFFFFFFu) == 0xFFFFFFu' % (lo & 0xFFFFFF))
        elif lop == 0x1C: code.append('vu_clip_sync(cyc);'); setvi(it, 'gVu1.clip & 0xFFFu')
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
                    code.append('vu_q_sync(cyc); { float d_ = %s, n_ = %s; gVu1.qPending = d_ != 0.0f ? vu_clampf(n_ / d_) : '
                                '((n_ < 0.0f) != (d_ < 0.0f) || (n_ < 0.0f && d_ == 0.0f) ? -3.4028235e38f : 3.4028235e38f); gVu1.qReady = cyc + 7; }'
                                % (lane(it, ftf), lane(is_, fsf)))
                elif sp == 0x39:   # SQRT
                    code.append('vu_q_sync(cyc); gVu1.qPending = sqrtf(fabsf(%s)); gVu1.qReady = cyc + 7;' % lane(it, ftf))
                elif sp == 0x3A:   # RSQRT
                    code.append('vu_q_sync(cyc); { float d_ = sqrtf(fabsf(%s)); gVu1.qPending = d_ != 0.0f ? vu_clampf(%s / d_) : 3.4028235e38f; gVu1.qReady = cyc + 13; }'
                                % (lane(it, ftf), lane(is_, fsf)))
                elif sp == 0x3B:   # WAITQ
                    code.append('if (gVu1.qReady != 0) { gVu1.q = gVu1.qPending; gVu1.qReady = 0; }')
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
        if hi & 0x80000000:
            out.append('I = u2f(0x%08xu);' % lo)
        ucode, commit = self.upper(pc)
        lcode, br = self.lower(pc)
        out += ucode + lcode + commit
        return out, br

    def emit(self):
        self.analyse()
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
        w('static uint32_t vp_%s(uint32_t pc) {' % self.name)
        for r in sorted(regs_f):
            w('    v4sf V%d = LDQ((const uint8_t *)&gVu1.vf[%d]);' % (r, r))
        for r in sorted(regs_i):
            w('    uint32_t i%d = gVu1.vi[%d];' % (r, r))
        w('    v4sf ACC = LDQ((const uint8_t *)&gVu1.acc), r;')
        w('    float I = gVu1.i;')
        w('    uint32_t cyc = gVu1.cycle, next = 0, bt = 0, jt = 0;')
        w('    (void)r; (void)bt; (void)jt;')
        w('dispatch:')
        w('    switch (pc) {')
        for l in sorted(self.labels):
            w('    case %d: goto L%d;' % (l, l))
        w('    default: next = VU_REC_INTERP | pc; goto out;')
        w('    }')
        gotos = set()

        def emit_instr(pc, indent='    '):
            code, br = self.body(pc)
            for line in code:
                if line: w(indent + line)
            return br

        def link_code(lk):
            return ('i%d = %du;' % (lk[0] & 15, lk[1])) if lk and lk[0] & 15 else ''

        def goto(t):
            if self.inside(t):
                gotos.add(t)
                return 'goto L%d;' % t
            return '{ next = VU_REC_INTERP | %d; goto out; }' % t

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
                w('    next = %d; goto out;' % ((pc + 2) & 0x7FF))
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
                if br[0] == 'cond':
                    if br[1] == '1':
                        w('    ' + goto(br[2]))
                    else:
                        w('    if (bt) ' + goto(br[2]))
                        w('    ' + goto(pc + 2))
                else:
                    w('    pc = jt; goto dispatch;')
            pc += 1
        w('    next = VU_REC_INTERP | %d;' % (self.end() & 0x7FF))
        # labels: only where something jumps
        used = self.labels | gotos
        for k in range(body_at, len(L)):
            if L[k].startswith('@L'):
                t = int(L[k][2:])
                L[k] = ('L%d:' % t) if t in used else ''
        w('out:')
        w('    vu_q_sync(cyc);')
        for r in sorted(regs_f):
            w('    STQ((uint8_t *)&gVu1.vf[%d], V%d);' % (r, r))
        for r in sorted(regs_i):
            w('    gVu1.vi[%d] = (uint16_t)i%d;' % (r, r))
        w('    STQ((uint8_t *)&gVu1.acc, ACC);')
        w('    gVu1.i = I; gVu1.cycle = cyc;')
        w('    return next;')
        w('}')
        return [l for l in L if l != '']

PRELUDE = r'''#include <math.h>
#include <stdint.h>
#include <string.h>
#include "vu1_state.h"

typedef float v4sf __attribute__((vector_size(16)));
typedef uint32_t v4su __attribute__((vector_size(16)));
typedef int32_t v4si __attribute__((vector_size(16)));
#define VF0 ((v4sf){0.0f, 0.0f, 0.0f, 1.0f})
#define SPL(x) ((v4sf){(x), (x), (x), (x)})
#define SH(v, a, b, c, d) __builtin_shuffle((v), (v4si){a, b, c, d})
#define SEL(m, a, b) ((v4sf)(((v4su)(a) & (m)) | ((v4su)(b) & ~(m))))
#define VUMEM(a) (gVu1.mem + (((uint32_t)(a)) & 0x3FFu) * 16)
/* No infinities (nor NaNs): the largest finite value instead, as the interpreter's clampf. On the Vita NEON's
   min / max (this file is built with -funsafe-math-optimizations, so that GCC uses NEON for the float vectors at
   all), on the PC SSE's. A NaN, which the VU never makes from clamped values, becomes a large value either way. */
#if defined(__ARM_NEON)
#include <arm_neon.h>
static inline v4sf CL(v4sf x) {
    return (v4sf)vminq_f32(vmaxq_f32((float32x4_t)x, vdupq_n_f32(-3.40282347e38f)), vdupq_n_f32(3.40282347e38f));
}
static inline v4sf bc0(v4sf v) { return (v4sf)vdupq_lane_f32(vget_low_f32((float32x4_t)v), 0); }
static inline v4sf bc1(v4sf v) { return (v4sf)vdupq_lane_f32(vget_low_f32((float32x4_t)v), 1); }
static inline v4sf bc2(v4sf v) { return (v4sf)vdupq_lane_f32(vget_high_f32((float32x4_t)v), 0); }
static inline v4sf bc3(v4sf v) { return (v4sf)vdupq_lane_f32(vget_high_f32((float32x4_t)v), 1); }
#define BC(v, n) bc##n(v)
#elif defined(__SSE__)
#include <xmmintrin.h>
static inline v4sf CL(v4sf x) {
    return (v4sf)_mm_min_ps(_mm_max_ps((__m128)x, _mm_set1_ps(-3.40282347e38f)), _mm_set1_ps(3.40282347e38f));
}
#define BC(v, n) __builtin_shuffle((v), (v4si){n, n, n, n})
#else
static inline v4sf CL(v4sf x) {
    v4su u = (v4su)x;
    v4su e = (v4su)((u & 0x7F800000u) == 0x7F800000u);
    return (v4sf)((e & ((u & 0x80000000u) | 0x7F7FFFFFu)) | (~e & u));
}
#define BC(v, n) __builtin_shuffle((v), (v4si){n, n, n, n})
#endif
static inline uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline float u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static inline uint32_t ld32(const uint8_t *p) { uint32_t u; memcpy(&u, p, 4); return u; }
static inline void st32(uint8_t *p, uint32_t u) { memcpy(p, &u, 4); }
static inline v4sf LDQ(const uint8_t *p) { v4sf v; memcpy(&v, p, 16); return v; }
static inline void STQ(uint8_t *p, v4sf v) { memcpy(p, &v, 16); }
static inline v4sf VMAX(v4sf a, v4sf b) { return SEL((v4su)(a > b), a, b); }
static inline v4sf VMIN(v4sf a, v4sf b) { return SEL((v4su)(a < b), a, b); }
static inline int32_t ftoi1(double v) { return v >= 2147483647.0 ? 0x7FFFFFFF : v <= -2147483648.0 ? (int32_t)0x80000000u : (int32_t)v; }
static inline v4sf FTOI(v4sf a, double k) {
    v4si r = {ftoi1((double)a[0] * k), ftoi1((double)a[1] * k), ftoi1((double)a[2] * k), ftoi1((double)a[3] * k)};
    return (v4sf)r;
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
        out += code + ['']
        table.append((p['start'], p['start'] + len(words) * 4, h, name))
    table.sort()
    out.append('const VuRecProg gVu1Rec[] = {')
    for s, e, h, name in table:
        out.append('    {0x%x, 0x%x, 0x%016xull, vp_%s, "%s"},' % (s, e, h, name, name))
    out.append('};')
    out.append('const int gVu1RecCount = %d;' % len(table))
    open(outpath, 'w').write('\n'.join(out) + '\n')
    print('%d programs compiled, %d not; %d instructions make MAC flags someone reads' % (len(table), skipped, macs))

if __name__ == '__main__':
    main()
