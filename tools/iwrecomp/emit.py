"""iwrecomp: static recompiler from R5900 machine code to C, written for a 32-bit ARM target (PS Vita).

  python3 emit.py <elf> <functions.csv> <outdir> [--hle hle.txt] [--files N]

Design (see runtime/iwcpu.h):
  * one C function per guest function:  void F_xxxxxxxx(CPU *restrict c, uint8_t *restrict m)
  * guest GPRs are C locals (rN = bits 0-31, hN = bits 32-63) for the duration of a function; FPRs are float
    locals; LO/HI likewise. They are stored back to c at calls, returns, syscalls and interrupt checks (only
    the ones written since the last store: a forward "dirty" analysis), and read again after a call.
  * calls are C calls, jr $ra is a C return, branches are gotos, switch tables are C switches;
    jumps out of the function are tail calls.
  * bits 64-127 of the GPRs (MMI, lq / sq) and the VU0 registers stay in c.
"""
import collections
import csv
import os
import re
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from r5900 import decode, has_delay_slot, REG  # noqa: E402

TEXT_BASE = 0x100000
ELF_OFF = 0x80

LO, HI = 32, 33          # register numbers used for LO / HI in the dirty analysis
FBASE = 64               # FPR n is "register" 64 + n in the dirty analysis
FACC, FCOND = 96, 97
CS = frozenset() if os.environ.get('IW_NO_CS') else frozenset(list(range(16, 24)) + [30, 31])   # callee-saved: s0-s7, fp, ra


class Program:
    def __init__(self, elf_path):
        self.data = open(elf_path, 'rb').read()
        # one PT_LOAD at 0x100000 (file offset 0x80); the rest is bss
        phoff, = struct.unpack_from('<I', self.data, 28)
        self.filesz = struct.unpack_from('<I', self.data, phoff + 16)[0]
        self.end = TEXT_BASE + self.filesz
        # gp: lui a0 / addiu a0 / or gp, a0, zero before the SetupThread syscall in the start-up code
        self.gp = 0
        for a in range(0x100008, 0x100400, 4):
            if self.word(a) == 0x0080e025:
                hi = lo = None
                for b in range(a - 4, a - 48, -4):
                    w = self.word(b)
                    if w >> 16 == 0x3c04 and hi is None:
                        hi = (w & 0xFFFF) << 16
                    if w >> 16 == 0x2484 and lo is None:
                        lo = w & 0xFFFF
                        lo = lo - 0x10000 if lo & 0x8000 else lo
                if hi is not None and lo is not None:
                    self.gp = (hi + lo) & 0xFFFFFFFF
                break

    def word(self, a):
        o = a - TEXT_BASE + ELF_OFF
        if a < TEXT_BASE or a + 4 > self.end:
            return 0
        return struct.unpack_from('<I', self.data, o)[0]


# ------------------------------------------------------------------------------------------------ analysis

def regs_of(i):
    """(reads, writes) of an instruction, as sets of 'register numbers' (GPR 0-31, LO/HI 32/33, FPR 64+,
    FACC 96, FCOND 97). Register 0 is never included."""
    r, w = set(), set()
    o, k = i.op, i.kind
    rs, rt, rd = i.rs, i.rt, i.rd
    if k == 'nop' or k == 'sync' or k == 'cache':
        pass
    elif k == 'alu':
        if o in ('lui',):
            w.add(rt)
        elif o in ('addiu', 'addi', 'daddiu', 'daddi', 'slti', 'sltiu', 'andi', 'ori', 'xori'):
            r.add(rs)
            w.add(rt)
        elif o in ('sll', 'srl', 'sra', 'dsll', 'dsrl', 'dsra', 'dsll32', 'dsrl32', 'dsra32'):
            r.add(rt)
            w.add(rd)
        elif o in ('mult', 'multu'):
            r |= {rs, rt}
            w |= {LO, HI, rd}
        elif o in ('div', 'divu'):
            r |= {rs, rt}
            w |= {LO, HI}
        elif o in ('mfhi',):
            r.add(HI)
            w.add(rd)
        elif o in ('mflo',):
            r.add(LO)
            w.add(rd)
        elif o == 'mthi':
            r.add(rs)
            w.add(HI)
        elif o == 'mtlo':
            r.add(rs)
            w.add(LO)
        elif o == 'mfsa':
            w.add(rd)
        elif o in ('mtsa', 'mtsab', 'mtsah'):
            r.add(rs)
        elif o in ('movz', 'movn'):
            r |= {rs, rt, rd}
            w.add(rd)
        else:  # three-register ALU
            r |= {rs, rt}
            w.add(rd)
    elif k == 'mmi':
        if o in ('madd', 'maddu'):
            r |= {rs, rt, LO, HI}
            w |= {LO, HI, rd}
        elif o in ('mfhi1', 'mflo1', 'pmfhl', 'pmfhi', 'pmflo', 'pmfhl'):
            r |= {LO, HI}
            w.add(rd)
        elif o in ('mthi1', 'mtlo1', 'pmthi', 'pmtlo', 'pmthl'):
            r.add(rs)
            r |= {LO, HI}
            w |= {LO, HI}
        elif o in ('mult1', 'multu1', 'madd1', 'maddu1', 'pmultw', 'pmultuw', 'pmulth', 'pmaddw', 'pmadduw',
                   'pmaddh', 'pmsubw', 'pmsubh', 'phmadh', 'phmsbh'):
            r |= {rs, rt, LO, HI}
            w |= {LO, HI, rd}
        elif o in ('div1', 'divu1', 'pdivw', 'pdivuw', 'pdivbw'):
            r |= {rs, rt, LO, HI}
            w |= {LO, HI}
        else:
            r |= {rs, rt}
            if o == 'qfsrv':
                pass
            w.add(rd)
    elif k == 'load':
        r.add(rs)
        if o == 'lwc1':
            w.add(FBASE + rt)
        elif o == 'lqc2':
            pass
        else:
            if o in ('lwl', 'lwr', 'ldl', 'ldr'):
                r.add(rt)
            w.add(rt)
    elif k == 'store':
        r.add(rs)
        if o == 'swc1':
            r.add(FBASE + rt)
        elif o == 'sqc2':
            pass
        else:
            r.add(rt)
    elif k == 'branch':
        if o.startswith('bc1'):
            r.add(FCOND)
        elif o.startswith('bc0') or o.startswith('bc2'):
            pass
        else:
            r |= {rs, rt} if o in ('beq', 'bne', 'beql', 'bnel') else {rs}
        if i.link:
            w.add(31)
    elif k == 'jump':
        pass
    elif k == 'call':
        w.add(31)
    elif k == 'jr':
        r.add(rs)
    elif k == 'jalr':
        r.add(rs)
        w.add(rd)
    elif k == 'fpu':
        if o == 'mfc1':
            r.add(FBASE + i.fs)
            w.add(rt)
        elif o == 'mtc1':
            r.add(rt)
            w.add(FBASE + i.fs)
        elif o == 'cfc1':
            r.add(FCOND)
            w.add(rt)
        elif o == 'ctc1':
            r.add(rt)
            w.add(FCOND)
        elif o.startswith('c.'):
            r |= {FBASE + i.fs, FBASE + i.ft}
            w.add(FCOND)
        elif o in ('adda.s', 'suba.s', 'mula.s'):
            r |= {FBASE + i.fs, FBASE + i.ft}
            w.add(FACC)
        elif o in ('madda.s', 'msuba.s'):
            r |= {FBASE + i.fs, FBASE + i.ft, FACC}
            w.add(FACC)
        elif o in ('madd.s', 'msub.s'):
            r |= {FBASE + i.fs, FBASE + i.ft, FACC}
            w.add(FBASE + i.fd)
        elif o in ('sqrt.s',):
            r.add(FBASE + i.ft)
            w.add(FBASE + i.fd)
        elif o in ('abs.s', 'mov.s', 'neg.s', 'cvt.w.s', 'cvt.s.w'):
            r.add(FBASE + i.fs)
            w.add(FBASE + i.fd)
        else:  # add sub mul div rsqrt max min
            r |= {FBASE + i.fs, FBASE + i.ft}
            w.add(FBASE + i.fd)
    elif k == 'vu':
        if o == 'qmfc2' or o == 'cfc2':
            w.add(rt)
        elif o == 'qmtc2' or o == 'ctc2':
            r.add(rt)
    elif k == 'cop0':
        if o == 'mfc0':
            w.add(rt)
        elif o == 'mtc0':
            r.add(rt)
    elif k == 'syscall':
        pass
    r.discard(0)
    w.discard(0)
    return r, w


class Func:
    def __init__(self, name, start, end):
        self.name = name
        self.start = start
        self.end = end
        self.insns = {}
        self.order = []
        self.is_entry = False


def cname(addr):
    return 'F_%08x' % addr


# ------------------------------------------------------------------------------------------------ emitter

def R(n):
    return '0u' if n == 0 else 'r%d' % n


# The registers known to hold sign-extended 32-bit values where the code being emitted reads them (Emitter.cur_sx):
# their high words are read as SX(r) rather than from h, which leaves the h locals of most registers dead (GCC drops
# them: half the registers live in a function, far fewer spilled)
_SX = frozenset()


def H(n):
    if n == 0:
        return '0u'
    return ('SX(r%d)' % n) if n in _SX else 'h%d' % n


def V64(n):
    if n == 0:
        return '0ull'
    return ('(uint64_t)(int64_t)(int32_t)r%d' % n) if n in _SX else 'U64(r%d, h%d)' % (n, n)


def F(n):
    return 'f%d' % n


def imm32(v):
    return '0x%xu' % (v & 0xFFFFFFFF)


class Emitter:
    def __init__(self, prog, funcs, hle, entries):
        self.prog = prog
        self.funcs = funcs                # start -> Func
        self.hle = hle                    # addr -> runtime function name
        self.hle_abi = {a: n for a, n in hle.items() if a not in HLE_ASGUEST}   # (those the analyses treat as library calls)
        self.entries = entries            # set of all callable addresses (function starts + entries)
        self.missing = collections.Counter()
        self.elide_why = {}
        self.ra_out = None
        self.jtables = 0
        self.unresolved_jr = []
        self.stats = collections.Counter()
        self.tables_found = []

    # -- small helpers --------------------------------------------------------------------------------------
    def set32(self, d, expr, out):
        """d = sign-extended 32-bit result"""
        if d == 0:
            out.append('(void)(%s);' % expr)
            return
        out.append('r%d = %s; h%d = SX(r%d);' % (d, expr, d, d))

    def set64(self, d, expr, out):
        if d == 0:
            out.append('(void)(%s);' % expr)
            return
        out.append('{ uint64_t t_ = %s; r%d = (uint32_t)t_; h%d = (uint32_t)(t_ >> 32); }' % (expr, d, d))

    def addr(self, i):
        if i.rs == 0:
            return imm32(i.imm)
        if i.imm == 0:
            return R(i.rs)
        return '(%s + %s)' % (R(i.rs), imm32(i.imm))

    # -- the body of one instruction (not control flow) -----------------------------------------------------
    # -- sign-extended 32-bit values ---------------------------------------------------------------------------
    # Most values the game computes are 32-bit ones, sign-extended to the 64-bit registers (high word = copies of
    # bit 31). Where both operands are known to be such values, compares need only the low words (a 64-bit compare
    # is three ARM instructions, a 32-bit one is one). sx_after(i, sx): the registers known sign-extended after i.
    SX_ALU = {'addiu', 'addi', 'addu', 'add', 'subu', 'sub', 'sll', 'srl', 'sra', 'sllv', 'srlv', 'srav', 'lui',
              'andi', 'slti', 'sltiu', 'slt', 'sltu'}

    vfl = frozenset()

    @property
    def cur_sx(self):
        return _SX

    @cur_sx.setter
    def cur_sx(self, v):
        global _SX
        _SX = frozenset(v)

    def sx_after(self, i, sx):
        o, k = i.op, i.kind
        w = regs_of(i)[1]
        gw = {x for x in w if 0 < x < 32}
        if not gw:
            return sx
        keep = False
        if k == 'alu':
            if o in self.SX_ALU or (o in ('mult', 'multu')):
                keep = True
            elif o in ('ori', 'xori'):
                keep = i.rs == 0 or i.rs in sx
            elif o in ('and', 'or', 'xor', 'nor', 'daddu', 'dadd'):
                if o in ('daddu', 'dadd'):
                    keep = (i.rt == 0 and (i.rs == 0 or i.rs in sx)) or (i.rs == 0 and (i.rt == 0 or i.rt in sx))
                else:
                    keep = (i.rs == 0 or i.rs in sx) and (i.rt == 0 or i.rt in sx)
            elif o in ('dsra', 'dsra32'):
                keep = (i.sa + (32 if o == 'dsra32' else 0)) >= 32
            elif o in ('dsrl', 'dsrl32'):
                keep = (i.sa + (32 if o == 'dsrl32' else 0)) > 32
            elif o in ('movz', 'movn'):
                keep = i.rd in sx and (i.rs == 0 or i.rs in sx)
            elif o in ('mfsa',):
                keep = True
        elif k == 'load':
            keep = o in ('lb', 'lbu', 'lh', 'lhu', 'lw', 'lwl')
        elif k == 'cop0':
            keep = o == 'mfc0'
        if keep:
            return (sx - gw) | gw
        return sx - gw

    def sx_flow(self, fn, insns=None, nodes=None, succ=None):
        """(registers known sign-extended at each node, v0 / v1 sign-extended at every return)"""
        if insns is None:
            insns, nodes, succ = self.cfg(fn)[:3]
        start, end = fn.start, fn.end
        sx_in = {a: None for a in nodes}
        if nodes:
            sx_in[nodes[0]] = frozenset()
        work = collections.deque([nodes[0]] if nodes else [])
        noncs = frozenset(x for x in range(1, 32) if x not in CS)
        ret_sx = getattr(self, 'ret_sx', {})
        outs = {}
        while work:
            a = work.popleft()
            i = insns[a]
            sx0 = sx_in[a]
            sx1 = self.sx_after(i, sx0)
            ds = insns.get(a + 4) if has_delay_slot(i) else None
            sx2 = self.sx_after(ds, sx1) if ds is not None and not has_delay_slot(ds) else sx1
            if i.kind in ('call', 'jalr', 'syscall') or (i.kind == 'branch' and i.link):
                # (bltzal / bgezal: a call when taken, the same registers changed after it)
                t = i.target if i.kind == 'call' else (i.branch_target if i.kind == 'branch' else None)
                cr = self.call_regs(t) if t is not None else None
                sx2 = sx2 - (noncs if cr is None else cr[1])
                if t is not None and t not in self.hle_abi:
                    sx2 = sx2 - self.sout.get(t, frozenset())
                    sx2 = sx2 | (ret_sx.get(t, frozenset()) & {2, 3})
            outs[a] = sx2
            sxnot = sx1 if (i.kind == 'branch' and i.likely) else sx2
            for t in succ.get(a, []):
                if t not in sx_in:
                    if (t + 4) in sx_in and sx_in[t + 4] != frozenset():
                        sx_in[t + 4] = frozenset()   # (into another branch's delay slot: nothing known after it)
                        work.append(t + 4)
                    continue
                v = sx2 if (i.kind != 'branch' or t == i.branch_target) else sxnot
                old_ = sx_in[t]
                new_ = v if old_ is None else (old_ & v)
                if new_ != old_:
                    sx_in[t] = new_
                    work.append(t)
        for a in nodes:
            if sx_in[a] is None:
                sx_in[a] = frozenset()
        # what the function returns: v0 / v1 sign-extended at every way out (jr ra; jumps to other functions
        # return what those return; anything else: not known)
        ret = {2, 3}
        for a in nodes:
            i = insns[a]
            if a not in outs:
                continue
            k = i.kind
            if k == 'jr':
                if i.rs == 31:
                    ret &= outs[a]
                else:
                    ret = set()
            elif k == 'jump' and not (start <= i.target < end):
                ret &= ret_sx.get(i.target, frozenset()) if i.target not in self.hle_abi else set()
            elif k == 'branch' and not (start <= i.branch_target < end) and not i.link:
                ret &= ret_sx.get(i.branch_target, frozenset()) if i.branch_target not in self.hle_abi else set()
            elif k == 'cop0' and i.op == 'eret':
                ret = set()
        if nodes:
            li = insns[nodes[-1]]
            if li.kind not in ('jump', 'jr') and li.op != 'eret':
                nxt = nodes[-1] + (8 if has_delay_slot(li) else 4)
                ret &= ret_sx.get(nxt, frozenset())
        return sx_in, frozenset(ret)

    def analyze_ret_sx(self):
        """functions whose v0 / v1 are sign-extended 32-bit values whenever they return (to a fixpoint: a call to
        one keeps the caller's knowledge of v0 / v1)"""
        self.ret_sx = {}
        rounds = 0
        changed = True
        while changed and rounds < 20:
            changed = False
            rounds += 1
            for a0, fn in self.funcs.items():
                r = self.sx_flow(fn)[1]
                if r != self.ret_sx.get(a0, frozenset()):
                    self.ret_sx[a0] = r
                    changed = True
        self.stats['sx: functions returning a sign-extended v0'] = sum(1 for v in self.ret_sx.values() if 2 in v)
        self.stats['sx: rounds'] = rounds

    # -- VU0 registers in C locals (functions with many VU0 macro instructions) -----------------------------------
    VFL_MIN = 1 << 30   # VU0 instructions a function needs for its VF registers to live in locals (off: measured, the
                        # code came out bigger than with the registers in c, where GCC forwards stores to loads)

    def vfr(self, r):
        """VF register r's value as a VV expression"""
        if r == 0:
            return 'VLD(&c->vf[0])'
        return ('v%d' % r) if r in self.vfl else 'VLD(&c->vf[%d])' % r

    def vacc(self):
        return 'vacc_' if self.vfl else 'VLD(&c->vacc)'

    def vf_spill(self):
        """C statements putting the VU0 locals back into c (before anything that may look at c->vf)"""
        if not self.vfl:
            return ''
        return ' '.join(['VST(&c->vf[%d], v%d);' % (r, r) for r in sorted(self.vfl)] + ['VST(&c->vacc, vacc_);'])

    def vf_fill(self):
        if not self.vfl:
            return ''
        return ' '.join(['v%d = VLD(&c->vf[%d]);' % (r, r) for r in sorted(self.vfl)] + ['vacc_ = VLD(&c->vacc);'])

    def isx(self, r):
        """register r holds a sign-extended 32-bit value here"""
        return r == 0 or r in self.cur_sx

    SP_ACC = re.compile(r'\b(LW|SW|LD|SD|LQ|SQ|LWC1|SWC1)\(m, ')

    def insn(self, i, out, fn):
        """(build 226) a load or store relative to sp through the helpers' stack versions (LWs ...: iwcpu.h, plain
        LW ... unless IW_SP_RAW: the stack always in main memory, no address check)"""
        if i.kind in ('load', 'store') and i.rs == 29 and getattr(self, 'sp_names', False):
            n0 = len(out)
            self.insn_(i, out, fn)
            for j in range(n0, len(out)):
                out[j] = self.SP_ACC.sub(lambda m_: m_.group(1) + 's(m, ', out[j])
            return
        self.insn_(i, out, fn)

    def insn_(self, i, out, fn):
        o, k = i.op, i.kind
        rs, rt, rd, sa = i.rs, i.rt, i.rd, i.sa
        e = out.append
        if k in ('nop', 'sync', 'cache'):
            return
        if k == 'alu':
            if o == 'lui':
                if rt:
                    e('r%d = %s; h%d = %s;' % (rt, imm32(i.uimm << 16), rt, '0xffffffffu' if i.uimm & 0x8000 else '0u'))
            elif o in ('addiu', 'addi'):
                self.set32(rt, '%s + %s' % (R(rs), imm32(i.imm)), out)
            elif o in ('daddiu', 'daddi'):
                self.set64(rt, '%s + (uint64_t)(int64_t)%d' % (V64(rs), i.imm), out)
            elif o == 'slti':
                if rt:
                    if self.isx(rs):
                        e('r%d = (int32_t)%s < %d; h%d = 0;' % (rt, R(rs), i.imm, rt))
                    else:
                        e('r%d = (int64_t)%s < (int64_t)%d; h%d = 0;' % (rt, V64(rs), i.imm, rt))
            elif o == 'sltiu':
                if rt:
                    if self.isx(rs):
                        e('r%d = %s < %s; h%d = 0;' % (rt, R(rs), imm32(i.imm & 0xFFFFFFFF), rt))
                    else:
                        e('r%d = %s < (uint64_t)(int64_t)%d; h%d = 0;' % (rt, V64(rs), i.imm, rt))
            elif o == 'andi':
                if rt:
                    e('r%d = %s & 0x%xu; h%d = 0;' % (rt, R(rs), i.uimm, rt))
            elif o == 'ori':
                if rt:
                    e('h%d = %s; r%d = %s | 0x%xu;' % (rt, H(rs), rt, R(rs), i.uimm))
            elif o == 'xori':
                if rt:
                    e('h%d = %s; r%d = %s ^ 0x%xu;' % (rt, H(rs), rt, R(rs), i.uimm))
            elif o in ('addu', 'add'):
                self.set32(rd, '%s + %s' % (R(rs), R(rt)), out)
            elif o in ('subu', 'sub'):
                self.set32(rd, '%s - %s' % (R(rs), R(rt)), out)
            elif o in ('daddu', 'dadd', 'or'):
                if rd == 0:
                    return
                if rt == 0 or rs == 0:
                    s = rs if rt == 0 else rt
                    e('h%d = %s; r%d = %s;' % (rd, H(s), rd, R(s)))
                elif o == 'or':
                    e('h%d = %s | %s; r%d = %s | %s;' % (rd, H(rs), H(rt), rd, R(rs), R(rt)))
                else:
                    self.set64(rd, '%s + %s' % (V64(rs), V64(rt)), out)
            elif o in ('dsubu', 'dsub'):
                if rs == 0:
                    self.set64(rd, '0ull - %s' % V64(rt), out)
                else:
                    self.set64(rd, '%s - %s' % (V64(rs), V64(rt)), out)
            elif o == 'and':
                if rd:
                    e('h%d = %s & %s; r%d = %s & %s;' % (rd, H(rs), H(rt), rd, R(rs), R(rt)))
            elif o == 'xor':
                if rd:
                    e('h%d = %s ^ %s; r%d = %s ^ %s;' % (rd, H(rs), H(rt), rd, R(rs), R(rt)))
            elif o == 'nor':
                if rd:
                    e('h%d = ~(%s | %s); r%d = ~(%s | %s);' % (rd, H(rs), H(rt), rd, R(rs), R(rt)))
            elif o == 'slt':
                if rd:
                    if self.isx(rs) and self.isx(rt):
                        e('r%d = (int32_t)%s < (int32_t)%s; h%d = 0;' % (rd, R(rs), R(rt), rd))
                    else:
                        e('r%d = (int64_t)%s < (int64_t)%s; h%d = 0;' % (rd, V64(rs), V64(rt), rd))
            elif o == 'sltu':
                if rd:
                    if self.isx(rs) and self.isx(rt):
                        e('r%d = %s < %s; h%d = 0;' % (rd, R(rs), R(rt), rd))
                    else:
                        e('r%d = %s < %s; h%d = 0;' % (rd, V64(rs), V64(rt), rd))
            elif o == 'sll':
                self.set32(rd, '%s << %d' % (R(rt), sa), out)
            elif o == 'srl':
                self.set32(rd, '%s >> %d' % (R(rt), sa), out)
            elif o == 'sra':
                self.set32(rd, '(uint32_t)((int32_t)%s >> %d)' % (R(rt), sa), out)
            elif o == 'sllv':
                self.set32(rd, '%s << (%s & 31)' % (R(rt), R(rs)), out)
            elif o == 'srlv':
                self.set32(rd, '%s >> (%s & 31)' % (R(rt), R(rs)), out)
            elif o == 'srav':
                self.set32(rd, '(uint32_t)((int32_t)%s >> (%s & 31))' % (R(rt), R(rs)), out)
            elif o in ('dsll', 'dsll32'):
                n = sa + (32 if o == 'dsll32' else 0)
                if rd == 0:
                    return
                if n == 32:
                    e('h%d = %s; r%d = 0;' % (rd, R(rt), rd))
                elif n > 32:
                    e('h%d = %s << %d; r%d = 0;' % (rd, R(rt), n - 32, rd))
                elif n == 0:
                    e('h%d = %s; r%d = %s;' % (rd, H(rt), rd, R(rt)))
                else:
                    self.set64(rd, '%s << %d' % (V64(rt), n), out)
            elif o in ('dsrl', 'dsrl32'):
                n = sa + (32 if o == 'dsrl32' else 0)
                if rd == 0:
                    return
                if n == 32:
                    e('r%d = %s; h%d = 0;' % (rd, H(rt), rd))
                elif n > 32:
                    e('r%d = %s >> %d; h%d = 0;' % (rd, H(rt), n - 32, rd))
                elif n == 0:
                    e('h%d = %s; r%d = %s;' % (rd, H(rt), rd, R(rt)))
                else:
                    self.set64(rd, '%s >> %d' % (V64(rt), n), out)
            elif o in ('dsra', 'dsra32'):
                n = sa + (32 if o == 'dsra32' else 0)
                if rd == 0:
                    return
                if n == 32:
                    e('r%d = %s; h%d = SX(r%d);' % (rd, H(rt), rd, rd))
                elif n > 32:
                    e('r%d = (uint32_t)((int32_t)%s >> %d); h%d = SX(r%d);' % (rd, H(rt), n - 32, rd, rd))
                elif n == 0:
                    e('h%d = %s; r%d = %s;' % (rd, H(rt), rd, R(rt)))
                else:
                    self.set64(rd, '(uint64_t)((int64_t)%s >> %d)' % (V64(rt), n), out)
            elif o == 'dsllv':
                self.set64(rd, '%s << (%s & 63)' % (V64(rt), R(rs)), out)
            elif o == 'dsrlv':
                self.set64(rd, '%s >> (%s & 63)' % (V64(rt), R(rs)), out)
            elif o == 'dsrav':
                self.set64(rd, '(uint64_t)((int64_t)%s >> (%s & 63))' % (V64(rt), R(rs)), out)
            elif o in ('movz', 'movn'):
                if rd:
                    if self.isx(rt):
                        cond = '%s %s 0' % (R(rt), '==' if o == 'movz' else '!=')
                    else:
                        cond = '(%s | %s) %s 0' % (R(rt), H(rt), '==' if o == 'movz' else '!=')
                    e('if (%s) { h%d = %s; r%d = %s; }' % (cond, rd, H(rs), rd, R(rs)))
            elif o in ('mult', 'multu'):
                if o == 'mult':
                    e('{ int64_t p_ = (int64_t)(int32_t)%s * (int32_t)%s; lo = (uint32_t)p_; hi = (uint32_t)((uint64_t)p_ >> 32); }' % (R(rs), R(rt)))
                else:
                    e('{ uint64_t p_ = (uint64_t)%s * %s; lo = (uint32_t)p_; hi = (uint32_t)(p_ >> 32); }' % (R(rs), R(rt)))
                e('loh = SX(lo); hih = SX(hi);')
                if rd:
                    e('r%d = lo; h%d = loh;' % (rd, rd))
            elif o == 'div':
                e('{ int32_t n_ = (int32_t)%s, d_ = (int32_t)%s;' % (R(rs), R(rt)))
                e('  if (d_ == 0) { lo = n_ < 0 ? 1u : 0xffffffffu; hi = (uint32_t)n_; }')
                e('  else if (n_ == (int32_t)0x80000000 && d_ == -1) { lo = 0x80000000u; hi = 0; }')
                e('  else { lo = (uint32_t)(n_ / d_); hi = (uint32_t)(n_ % d_); }')
                e('  loh = SX(lo); hih = SX(hi); }')
            elif o == 'divu':
                e('{ uint32_t n_ = %s, d_ = %s;' % (R(rs), R(rt)))
                e('  if (d_ == 0) { lo = 0xffffffffu; hi = n_; } else { lo = n_ / d_; hi = n_ % d_; }')
                e('  loh = SX(lo); hih = SX(hi); }')
            elif o == 'mfhi':
                if rd:
                    e('r%d = hi; h%d = hih;' % (rd, rd))
            elif o == 'mflo':
                if rd:
                    e('r%d = lo; h%d = loh;' % (rd, rd))
            elif o == 'mthi':
                e('hi = %s; hih = %s;' % (R(rs), H(rs)))
            elif o == 'mtlo':
                e('lo = %s; loh = %s;' % (R(rs), H(rs)))
            elif o == 'mfsa':
                if rd:
                    e('r%d = c->sa; h%d = 0;' % (rd, rd))
            elif o == 'mtsa':
                e('c->sa = %s;' % R(rs))
            elif o == 'mtsab':
                e('c->sa = ((%s ^ %du) & 15u) << 3;' % (R(rs), i.uimm & 15))
            elif o == 'mtsah':
                e('c->sa = ((%s ^ %du) & 7u) << 4;' % (R(rs), i.uimm & 7))
            else:
                self.unimpl(i, out)
            return
        if k == 'load':
            a = self.addr(i)
            if o == 'lb':
                self.set32(rt, 'LB(m, %s)' % a, out)
            elif o == 'lbu':
                if rt:
                    e('r%d = LBU(m, %s); h%d = 0;' % (rt, a, rt))
                else:
                    e('(void)LBU(m, %s);' % a)
            elif o == 'lh':
                self.set32(rt, 'LH(m, %s)' % a, out)
            elif o == 'lhu':
                if rt:
                    e('r%d = LHU(m, %s); h%d = 0;' % (rt, a, rt))
            elif o == 'lw':
                self.set32(rt, 'LW(m, %s)' % a, out)
            elif o == 'lwu':
                if rt:
                    e('r%d = LW(m, %s); h%d = 0;' % (rt, a, rt))
            elif o == 'ld':
                self.set64(rt, 'LD(m, %s)' % a, out)
            elif o == 'lq':
                if rt:
                    e('{ Q q_; LQ(m, %s, &q_); r%d = q_.w[0]; h%d = q_.w[1]; c->r[%d].d[1] = q_.d[1]; }' % (a, rt, rt, rt))
                else:
                    e('{ Q q_; LQ(m, %s, &q_); }' % a)
            elif o == 'lwl':
                if rt:
                    e('r%d = LWL(m, %s, %s); h%d = SX(r%d);' % (rt, a, R(rt), rt, rt))
            elif o == 'lwr':
                if rt:
                    e('{ uint32_t a_ = %s; r%d = LWR(m, a_, %s); if ((a_ & 3) == 0) h%d = SX(r%d); }' % (a, rt, R(rt), rt, rt))
            elif o == 'ldl':
                self.set64(rt, 'LDL(m, %s, %s)' % (a, V64(rt)), out)
            elif o == 'ldr':
                self.set64(rt, 'LDR(m, %s, %s)' % (a, V64(rt)), out)
            elif o == 'lwc1':
                e('f%d = LWC1(m, %s);' % (rt, a))
            elif o == 'lqc2':
                if rt and rt in self.vfl:
                    e('{ Q q_; LQ(m, %s, &q_); v%d = VLD(&q_); }' % (a, rt))
                elif rt:
                    e('LQ(m, %s, &c->vf[%d]);' % (a, rt))
                else:
                    e('{ Q q_; LQ(m, %s, &q_); }' % a)
            else:
                self.unimpl(i, out)
            return
        if k == 'store':
            a = self.addr(i)
            if o == 'sb':
                e('SB(m, %s, %s);' % (a, R(rt)))
            elif o == 'sh':
                e('SH(m, %s, %s);' % (a, R(rt)))
            elif o == 'sw':
                e('SW(m, %s, %s);' % (a, R(rt)))
            elif o == 'sd':
                e('SD(m, %s, %s);' % (a, V64(rt)))
            elif o == 'sq':
                if rt == 0:
                    e('{ static const Q z_; SQ(m, %s, &z_); }' % a)
                else:
                    e('{ Q q_; q_.w[0] = r%d; q_.w[1] = %s; q_.d[1] = c->r[%d].d[1]; SQ(m, %s, &q_); }' % (rt, H(rt), rt, a))
            elif o == 'swl':
                e('SWL(m, %s, %s);' % (a, R(rt)))
            elif o == 'swr':
                e('SWR(m, %s, %s);' % (a, R(rt)))
            elif o == 'sdl':
                e('SDL(m, %s, %s);' % (a, V64(rt)))
            elif o == 'sdr':
                e('SDR(m, %s, %s);' % (a, V64(rt)))
            elif o == 'swc1':
                e('SWC1(m, %s, f%d);' % (a, rt))
            elif o == 'sqc2':
                if rt and rt in self.vfl:
                    e('{ Q q_; VST(&q_, v%d); SQ(m, %s, &q_); }' % (rt, a))
                else:
                    e('SQ(m, %s, &c->vf[%d]);' % (a, rt))
            else:
                self.unimpl(i, out)
            return
        if k == 'fpu':
            self.fpu(i, out)
            return
        if k == 'mmi':
            self.mmi(i, out)
            return
        if k == 'vu':
            self.vu(i, out)
            return
        if k == 'cop0':
            if o == 'mfc0':
                if rt:
                    e('r%d = iw_mfc0(c, %d); h%d = SX(r%d);' % (rt, rd, rt, rt))
            elif o == 'mtc0':
                e('iw_mtc0(c, %d, %s);' % (rd, R(rt)))
            else:
                e('iw_cop0(c, m, 0x%08xu, 0x%08xu);' % (i.pc, i.word))
            return
        if k == 'break':
            e('iw_break(c, m, 0x%08xu, %du);' % (i.pc, (i.word >> 6) & 0xFFFFF))
            return
        if k == 'trap':
            return
        self.unimpl(i, out)

    def unimpl(self, i, out):
        self.stats['unimpl:' + i.op] += 1
        out.append('iw_unimpl(c, m, 0x%08xu, 0x%08xu); /* %s */' % (i.pc, i.word, i.op))

    # -- FPU ---------------------------------------------------------------------------------------------------
    def fpu(self, i, out):
        o = i.op
        e = out.append
        fs, ft, fd, rt = i.fs, i.ft, i.fd, i.rt
        if o == 'mfc1':
            self.set32(rt, 'F2I(f%d)' % fs, out)
        elif o == 'mtc1':
            e('f%d = I2F(%s);' % (fs, R(rt)))
        elif o == 'cfc1':
            self.set32(rt, '(c->fcr31 & ~0x800000u) | (fcond ? 0x800000u : 0u)' if fs == 31 else '0x2e00u', out)
        elif o == 'ctc1':
            if fs == 31:
                e('c->fcr31 = %s; fcond = (%s >> 23) & 1;' % (R(rt), R(rt)))
        elif o == 'add.s':
            e('f%d = f%d + f%d;' % (fd, fs, ft))
        elif o == 'sub.s':
            e('f%d = f%d - f%d;' % (fd, fs, ft))
        elif o == 'mul.s':
            e('f%d = f%d * f%d;' % (fd, fs, ft))
        elif o == 'div.s':
            e('f%d = FDIV(f%d, f%d);' % (fd, fs, ft))
        elif o == 'sqrt.s':
            e('f%d = FSQRT(f%d);' % (fd, ft))
        elif o == 'rsqrt.s':
            e('f%d = FRSQRT(f%d, f%d);' % (fd, fs, ft))
        elif o == 'abs.s':
            e('f%d = fabsf(f%d);' % (fd, fs))
        elif o == 'mov.s':
            e('f%d = f%d;' % (fd, fs))
        elif o == 'neg.s':
            e('f%d = -f%d;' % (fd, fs))
        elif o == 'adda.s':
            e('facc = f%d + f%d;' % (fs, ft))
        elif o == 'suba.s':
            e('facc = f%d - f%d;' % (fs, ft))
        elif o == 'mula.s':
            e('facc = f%d * f%d;' % (fs, ft))
        elif o == 'madda.s':
            e('facc = facc + f%d * f%d;' % (fs, ft))
        elif o == 'msuba.s':
            e('facc = facc - f%d * f%d;' % (fs, ft))
        elif o == 'madd.s':
            e('f%d = facc + f%d * f%d;' % (fd, fs, ft))
        elif o == 'msub.s':
            e('f%d = facc - f%d * f%d;' % (fd, fs, ft))
        elif o == 'max.s':
            e('f%d = FMAX(f%d, f%d);' % (fd, fs, ft))
        elif o == 'min.s':
            e('f%d = FMIN(f%d, f%d);' % (fd, fs, ft))
        elif o == 'cvt.w.s':
            e('f%d = I2F(CVTWS(f%d));' % (fd, fs))
        elif o == 'cvt.s.w':
            e('f%d = (float)(int32_t)F2I(f%d);' % (fd, fs))
        elif o == 'c.f.s':
            e('fcond = 0;')
        elif o == 'c.eq.s':
            e('fcond = f%d == f%d;' % (fs, ft))
        elif o == 'c.lt.s':
            e('fcond = f%d < f%d;' % (fs, ft))
        elif o == 'c.le.s':
            e('fcond = f%d <= f%d;' % (fs, ft))
        else:
            self.unimpl(i, out)

    # -- MMI ---------------------------------------------------------------------------------------------------
    def mmi(self, i, out):
        o = i.op
        e = out.append
        rs, rt, rd, sa = i.rs, i.rt, i.rd, i.sa
        # pipeline-1 multiply / divide and HI/LO pair moves: on the full LO / HI words in c
        if o in ('mult1', 'multu1'):
            sgn = o == 'mult1'
            e('{ %s p_ = (%s)(%s)%s * (%s)%s;' % ('int64_t' if sgn else 'uint64_t', 'int64_t' if sgn else 'uint64_t',
                                                  'int32_t' if sgn else 'uint32_t', R(rs), 'int32_t' if sgn else 'uint32_t', R(rt)))
            e('  c->lo.d[1] = (uint64_t)(int64_t)(int32_t)(uint32_t)p_; c->hi.d[1] = (uint64_t)(int64_t)(int32_t)(uint32_t)((uint64_t)p_ >> 32);')
            if rd:
                e('  r%d = (uint32_t)p_; h%d = SX(r%d);' % (rd, rd, rd))
            e('}')
        elif o in ('div1', 'divu1'):
            if o == 'div1':
                e('{ int32_t n_ = (int32_t)%s, d_ = (int32_t)%s; uint32_t q_, r_;' % (R(rs), R(rt)))
                e('  if (d_ == 0) { q_ = n_ < 0 ? 1u : 0xffffffffu; r_ = (uint32_t)n_; }')
                e('  else if (n_ == (int32_t)0x80000000 && d_ == -1) { q_ = 0x80000000u; r_ = 0; }')
                e('  else { q_ = (uint32_t)(n_ / d_); r_ = (uint32_t)(n_ % d_); }')
            else:
                e('{ uint32_t n_ = %s, d_ = %s, q_, r_;' % (R(rs), R(rt)))
                e('  if (d_ == 0) { q_ = 0xffffffffu; r_ = n_; } else { q_ = n_ / d_; r_ = n_ %% d_; }')
            e('  c->lo.d[1] = (uint64_t)(int64_t)(int32_t)q_; c->hi.d[1] = (uint64_t)(int64_t)(int32_t)r_; }')
        elif o in ('madd', 'maddu', 'madd1', 'maddu1'):
            sgn = o in ('madd', 'madd1')
            if o in ('madd', 'maddu'):
                acc = 'U64(lo, hi)'
            else:
                acc = 'U64(c->lo.w[2], c->hi.w[2])'
            if sgn:
                e('{ uint64_t p_ = %s + (uint64_t)((int64_t)(int32_t)%s * (int32_t)%s);' % (acc, R(rs), R(rt)))
            else:
                e('{ uint64_t p_ = %s + (uint64_t)%s * %s;' % (acc, R(rs), R(rt)))
            if o in ('madd', 'maddu'):
                e('  lo = (uint32_t)p_; hi = (uint32_t)(p_ >> 32); loh = SX(lo); hih = SX(hi);')
            else:
                e('  c->lo.d[1] = (uint64_t)(int64_t)(int32_t)(uint32_t)p_; c->hi.d[1] = (uint64_t)(int64_t)(int32_t)(uint32_t)(p_ >> 32);')
            if rd:
                e('  r%d = (uint32_t)p_; h%d = SX(r%d);' % (rd, rd, rd))
            e('}')
        elif o == 'mfhi1':
            if rd:
                e('r%d = c->hi.w[2]; h%d = c->hi.w[3];' % (rd, rd))
        elif o == 'mflo1':
            if rd:
                e('r%d = c->lo.w[2]; h%d = c->lo.w[3];' % (rd, rd))
        elif o == 'mthi1':
            e('c->hi.w[2] = %s; c->hi.w[3] = %s;' % (R(rs), H(rs)))
        elif o == 'mtlo1':
            e('c->lo.w[2] = %s; c->lo.w[3] = %s;' % (R(rs), H(rs)))
        elif o == 'pcpyld':
            # rd.d[1] = rs.d[0], rd.d[0] = rt.d[0]
            if rd:
                e('{ uint64_t s_ = %s; h%d = %s; r%d = %s; c->r[%d].d[1] = s_; }' % (V64(rs), rd, H(rt), rd, R(rt), rd))
        elif o == 'pcpyud':
            # rd.d[0] = rs.d[1], rd.d[1] = rt.d[1]
            if rd:
                e('{ uint64_t s_ = c->r[%d].d[1], t_ = c->r[%d].d[1]; r%d = (uint32_t)s_; h%d = (uint32_t)(s_ >> 32); c->r[%d].d[1] = t_; }'
                  % (rs, rt, rd, rd, rd))
        elif o == 'padduw' and rs == 0 and rt == 0:
            if rd:
                e('r%d = 0; h%d = 0; c->r[%d].d[1] = 0;' % (rd, rd, rd))
        elif o in ('pand', 'por', 'pxor', 'pnor'):
            if rd:
                op = {'pand': '&', 'por': '|', 'pxor': '^', 'pnor': '|'}[o]
                neg = '~' if o == 'pnor' else ''
                e('h%d = %s(%s %s %s); r%d = %s(%s %s %s); c->r[%d].d[1] = %s(c->r[%d].d[1] %s c->r[%d].d[1]);'
                  % (rd, neg, H(rs), op, H(rt), rd, neg, R(rs), op, R(rt), rd, neg, rs, op, rt))
        elif o in ('psllh', 'psrlh', 'psrah', 'psllw', 'psrlw', 'psraw'):
            if rd == 0:
                return
            half = o.endswith('h')
            n = (sa & 15) if half else (sa & 31)
            e('{ Q t_, d_; t_.w[0] = %s; t_.w[1] = %s; t_.d[1] = c->r[%d].d[1];' % (R(rt), H(rt), rt))
            if half:
                op = {'psllh': '(uint16_t)(t_.h[k_] << %d)', 'psrlh': '(uint16_t)(t_.h[k_] >> %d)',
                      'psrah': '(uint16_t)(t_.sh[k_] >> %d)'}[o] % n
                e('  for (int k_ = 0; k_ < 8; k_++) d_.h[k_] = %s;' % op)
            else:
                op = {'psllw': '(t_.w[k_] << %d)', 'psrlw': '(t_.w[k_] >> %d)',
                      'psraw': '(uint32_t)(t_.sw[k_] >> %d)'}[o] % n
                e('  for (int k_ = 0; k_ < 4; k_++) d_.w[k_] = %s;' % op)
            e('  r%d = d_.w[0]; h%d = d_.w[1]; c->r[%d].d[1] = d_.d[1]; }' % (rd, rd, rd))
        else:
            # everything else: through the generic helper, on full 128-bit values
            e('{ Q s_, t_, d_;')
            e('  s_.w[0] = %s; s_.w[1] = %s; s_.d[1] = c->r[%d].d[1];' % (R(rs), H(rs), rs))
            e('  t_.w[0] = %s; t_.w[1] = %s; t_.d[1] = c->r[%d].d[1];' % (R(rt), H(rt), rt))
            if o in ('pmfhl', 'pmthl', 'pmfhi', 'pmflo', 'pmthi', 'pmtlo', 'pmultw', 'pmultuw', 'pmulth',
                     'pmaddw', 'pmadduw', 'pmaddh', 'pmsubw', 'pmsubh', 'phmadh', 'phmsbh', 'pdivw', 'pdivuw',
                     'pdivbw'):
                # these use the full LO / HI: bring the pipeline-0 halves into c first and take them back after
                e('  c->lo.w[0] = lo; c->lo.w[1] = loh; c->hi.w[0] = hi; c->hi.w[1] = hih;')
                e('  d_.w[0] = %s; d_.w[1] = %s; d_.d[1] = c->r[%d].d[1];' % (R(rd), H(rd), rd))
                e('  mmi_op(c, MMI_%s, %d, &d_, &s_, &t_);' % (o.upper(), sa))
                e('  lo = c->lo.w[0]; loh = c->lo.w[1]; hi = c->hi.w[0]; hih = c->hi.w[1];')
            else:
                e('  d_.w[0] = %s; d_.w[1] = %s; d_.d[1] = c->r[%d].d[1];' % (R(rd), H(rd), rd))
                e('  mmi_op(c, MMI_%s, %d, &d_, &s_, &t_);' % (o.upper(), sa))
            if rd:
                e('  r%d = d_.w[0]; h%d = d_.w[1]; c->r[%d].d[1] = d_.d[1];' % (rd, rd, rd))
            e('}')
            self.stats['mmi:' + o] += 1

    # -- COP2 (VU0 macro mode) ---------------------------------------------------------------------------------
    def vu(self, i, out):
        o = i.op
        e = out.append
        w = i.word
        ft, fs, fd = (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31
        dest = (w >> 21) & 15
        comps = [n for n in range(4) if dest & (8 >> n)]
        if o == 'qmfc2':
            rt = i.rt
            if rt:
                if fs in self.vfl:
                    e('VST(&c->vf[%d], v%d);' % (fs, fs))
                e('r%d = c->vf[%d].w[0]; h%d = c->vf[%d].w[1]; c->r[%d].d[1] = c->vf[%d].d[1];' % (rt, fs, rt, fs, rt, fs))
            return
        if o == 'qmtc2':
            if fs:
                e('c->vf[%d].w[0] = %s; c->vf[%d].w[1] = %s; c->vf[%d].d[1] = c->r[%d].d[1];' % (fs, R(i.rt), fs, H(i.rt), fs, i.rt))
                if fs in self.vfl:
                    e('v%d = VLD(&c->vf[%d]);' % (fs, fs))
            return
        if o == 'cfc2':
            e(self.vf_spill())
            self.set32(i.rt, 'iw_cfc2(c, %d)' % fs, out)
            return
        if o == 'ctc2':
            e('%s iw_ctc2(c, m, %d, %s); %s' % (self.vf_spill(), fs, R(i.rt), self.vf_fill()))
            return
        if o in ('vcallms', 'vcallmsr'):
            e('%s iw_vu0_callms(c, m, %s); %s' % (self.vf_spill(), '%du' % (((w >> 6) & 0x7FFF) * 8) if o == 'vcallms' else 'c->vi[27] * 8u', self.vf_fill()))
            return
        if o in ('vnop', 'vwaitq'):
            return
        # operand helpers
        def VF(r, n):
            return 'c->vf[%d].f[%d]' % (r, n)

        def vstore(dst, val):
            """a whole-register result into dst ('acc' or a VF number), the fields dest names (four lanes at once,
            iwcpu.h)"""
            mask = 'VMASK(%d, %d, %d, %d)' % ((dest >> 3) & 1, (dest >> 2) & 1, (dest >> 1) & 1, dest & 1)
            if dst == 'acc':
                if self.vfl:
                    return ('vacc_ = %s;' % val) if dest == 15 else 'vacc_ = VSEL(%s, %s, vacc_);' % (mask, val)
                mem = 'c->vacc'
            elif dst in self.vfl:
                return ('v%d = %s;' % (dst, val)) if dest == 15 else 'v%d = VSEL(%s, %s, v%d);' % (dst, mask, val, dst)
            else:
                mem = 'c->vf[%d]' % dst
            if dest == 15:
                return 'VST(&%s, %s);' % (mem, val)
            return 'VST(&%s, VSEL(%s, %s, VLD(&%s)));' % (mem, mask, val, mem)

        def bcast(name):
            return 'xyzw'.index(name[-1])

        base = o
        # accumulate forms write ACC
        if o in ('vmove', 'vmr32', 'vabs'):
            if ft == 0 or dest == 0:
                return
            val = {'vmove': 't_', 'vmr32': 'VMR32(t_)', 'vabs': 'VABS(t_)'}[o]
            e('{ VV t_ = %s; %s }' % (self.vfr(fs), vstore(ft, val)))
            return
        if o.startswith('vitof') or o.startswith('vftoi'):
            if ft == 0 or dest == 0:
                return
            sh = int(o[5:])
            if o.startswith('vitof'):
                val = 'VITOF0(t_)' if sh == 0 else 'VITOF(t_, %d)' % sh
            else:
                val = 'VFTOI0(t_)' if sh == 0 else 'VFTOI(t_, %d)' % sh
            e('{ VV t_ = %s; %s }' % (self.vfr(fs), vstore(ft, val)))
            return
        if o in ('vdiv', 'vsqrt', 'vrsqrt'):
            fsf = (w >> 21) & 3
            ftf = (w >> 23) & 3
            L = lambda r, n: 'VLANE(%s, %d)' % (self.vfr(r), n)
            if o == 'vdiv':
                e('c->vq = FDIV(%s, %s);' % (L(fs, fsf), L(ft, ftf)))
            elif o == 'vsqrt':
                e('c->vq = FSQRT(%s);' % L(ft, ftf))
            else:
                e('c->vq = FRSQRT(%s, %s);' % (L(fs, fsf), L(ft, ftf)))
            return
        if o == 'vclipw':
            e('%s iw_vclip(c, %d, %d);' % (self.vf_spill(), fs, ft))
            return
        if o in ('viadd', 'visub', 'viand', 'vior'):
            idd, iss, itt = (w >> 6) & 15, (w >> 11) & 15, (w >> 16) & 15
            op = {'viadd': '+', 'visub': '-', 'viand': '&', 'vior': '|'}[o]
            if idd:
                e('c->vi[%d] = (c->vi[%d] %s c->vi[%d]) & 0xffffu;' % (idd, iss, op, itt))
            return
        if o == 'viaddi':
            itt, iss = (w >> 16) & 15, (w >> 11) & 15
            imm5 = (w >> 6) & 31
            if imm5 & 16:
                imm5 -= 32
            if itt:
                e('c->vi[%d] = (c->vi[%d] + (%d)) & 0xffffu;' % (itt, iss, imm5))
            return
        if o in ('vmtir', 'vmfir', 'vilwr', 'viswr', 'vlqi', 'vsqi', 'vlqd', 'vsqd', 'vrnext', 'vrget', 'vrinit',
                 'vrxor'):
            e('%s iw_vu0_misc(c, m, 0x%08xu); %s' % (self.vf_spill(), w, self.vf_fill()))
            self.stats['vu:' + o] += 1
            return
        # arithmetic: vadd / vsub / vmul / vmadd / vmsub / vmax / vmini (+ bc / q / i) and their -a forms
        name = o[1:]
        if o == 'vopmula':
            dest = 14
            e('{ VV s_ = %s, t_ = %s; %s }' % (self.vfr(fs), self.vfr(ft), vstore('acc', 'VMUL(VSH(s_, 1, 2, 0, 3), VSH(t_, 2, 0, 1, 3))')))
            return
        if o == 'vopmsub':
            if fd == 0:
                return
            dest = 14
            e('{ VV s_ = %s, t_ = %s, a_ = %s; %s }' % (self.vfr(fs), self.vfr(ft), self.vacc(),
                                                    vstore(fd, 'VMSUB(a_, VSH(s_, 1, 2, 0, 3), VSH(t_, 2, 0, 1, 3))')))
            return
        kind = rest = None
        acc_out = False
        for pre, kd, acc in (('madda', 'madd', True), ('msuba', 'msub', True), ('adda', 'add', True),
                             ('suba', 'sub', True), ('mula', 'mul', True), ('madd', 'madd', False),
                             ('msub', 'msub', False), ('add', 'add', False), ('sub', 'sub', False),
                             ('mul', 'mul', False), ('max', 'max', False), ('mini', 'mini', False)):
            if name.startswith(pre) and name[len(pre):] in ('', 'x', 'y', 'z', 'w', 'q', 'i'):
                kind, rest, acc_out = kd, name[len(pre):], acc
                break
        if kind is None:
            self.unimpl(i, out)
            return
        if rest not in ('', 'x', 'y', 'z', 'w', 'q', 'i'):
            self.unimpl(i, out)
            return
        dst = 'acc' if acc_out else fd
        if (not acc_out and fd == 0) or dest == 0:
            return
        # the whole register at once (iwcpu.h: NEON on the Vita); the second operand a register, one of its fields
        # (bc), Q or I
        if rest == '':
            T = 't_'
            ex = {'add': 'VADD(s_, t_)', 'sub': 'VSUB(s_, t_)', 'mul': 'VMUL(s_, t_)', 'madd': 'VMADD(a_, s_, t_)',
                  'msub': 'VMSUB(a_, s_, t_)', 'max': 'VMAX(s_, t_)', 'mini': 'VMIN(s_, t_)'}[kind]
        elif rest in ('x', 'y', 'z', 'w'):
            b = 'xyzw'.index(rest)
            ex = {'add': 'VADD(s_, VBC(t_, %d))', 'sub': 'VSUB(s_, VBC(t_, %d))', 'mul': 'VMULB(s_, t_, %d)',
                  'madd': 'VMADDB(a_, s_, t_, %d)', 'msub': 'VMSUBB(a_, s_, t_, %d)', 'max': 'VMAX(s_, VBC(t_, %d))',
                  'mini': 'VMIN(s_, VBC(t_, %d))'}[kind] % b
        else:
            x = 'c->vq' if rest == 'q' else 'c->vI'
            ex = {'add': 'VADD(s_, VSPL(%s))', 'sub': 'VSUB(s_, VSPL(%s))', 'mul': 'VMULS(s_, %s)',
                  'madd': 'VMADDS(a_, s_, %s)', 'msub': 'VMSUBS(a_, s_, %s)', 'max': 'VMAX(s_, VSPL(%s))',
                  'mini': 'VMIN(s_, VSPL(%s))'}[kind] % x
        loads = ['s_ = %s' % self.vfr(fs)]
        if 't_' in ex:
            loads.append('t_ = %s' % self.vfr(ft))
        if 'a_' in ex:
            loads.append('a_ = %s' % self.vacc())
        e('{ VV %s; %s }' % (', '.join(loads), vstore(dst, ex)))

    # -- one function ------------------------------------------------------------------------------------------
    def cfg(self, fn, record=False):
        """instructions, nodes (non delay slot instructions) and successors of a function"""
        prog = self.prog
        start, end = fn.start, fn.end
        insns = {}
        pc = start
        while pc < end:
            insns[pc] = decode(prog.word(pc), pc)
            pc += 4
        # a delay slot hanging over the end
        last = insns.get(end - 4)
        if last is not None and has_delay_slot(last):
            insns[end] = decode(prog.word(end), end)
        # nodes: every instruction that is not a delay slot
        ds_of = set()
        for a in sorted(insns):
            i = insns[a]
            if a in ds_of:
                continue
            if has_delay_slot(i):
                ds_of.add(a + 4)
        nodes = [a for a in sorted(insns) if a not in ds_of and a < end]
        labels = set()
        jtab = {}            # jr pc -> list of targets
        unknown_jr = set()   # jr whose table was not found: the targets are guesses
        succ = {}
        for a in nodes:
            i = insns[a]
            s = []
            nxt = a + 8 if has_delay_slot(i) else a + 4
            if i.kind == 'branch':
                t = i.branch_target
                if start <= t < end:
                    s.append(t)
                    labels.add(t)
                if not (i.op in ('beq', 'beql') and i.rs == i.rt and not i.link):
                    s.append(nxt)     # (b, written as beq zero, zero, never falls through)
            elif i.kind == 'jump':
                t = i.target
                if start <= t < end:
                    s.append(t)
                    labels.add(t)
            elif i.kind == 'jr':
                if i.rs != 31:
                    targets = self.find_jump_table(insns, a, start, end)
                    if targets:
                        jtab[a] = targets
                        for t in set(targets):
                            if start <= t < end:
                                s.append(t)
                                labels.add(t)
                    else:
                        if record:
                            self.unresolved_jr.append((fn.name, a))
                        # unknown targets: allow every block start after an unconditional transfer (where the
                        # cases of a switch begin) and every label; the edges count for the dirty analysis
                        cand = set()
                        for b in sorted(insns):
                            ib = insns[b]
                            if ib.kind in ('jump', 'jr') or (ib.kind == 'branch' and ib.rs == ib.rt and ib.op in ('beq', 'beql')):
                                cand.add(b + 8)
                        cand = {t for t in cand if start <= t < end and t not in ds_of and t in insns}
                        jtab[a] = sorted(cand)
                        unknown_jr.add(a)
                        for t in cand:
                            s.append(t)
                            labels.add(t)
            elif i.kind in ('call', 'jalr', 'syscall'):
                s.append(nxt)
            elif i.kind == 'break':
                s.append(nxt)
            elif i.kind == 'cop0' and i.op == 'eret':
                pass
            else:
                s.append(nxt)
            succ[a] = [x for x in s if x < end or x == end]
        return insns, nodes, succ, labels, jtab, unknown_jr, ds_of

    # -- callee-saved registers ------------------------------------------------------------------------------
    # s0-s7, fp and ra are not stored before calls nor read back after them: a function that follows the ABI
    # only saves and restores them, so the caller's C locals stay right whatever c holds. The exceptions are
    # found here: sin[f] = callee-saved registers f (or a function it calls or jumps to) reads as a value
    # before writing them, other than to save them on the stack; sout[f] = those it writes without saving.
    def analyze_cs(self):
        local = {}
        for a0, fn in self.funcs.items():
            insns, nodes, succ, labels, jtab, unknown_jr, ds_of = self.cfg(fn)
            start, end = fn.start, fn.end
            saved, writes = set(), set()
            # a function with a frame of its own (sp lowered): its stores of saved registers to the stack are the
            # prologue's saves. A piece without one (the rest of a function, reached by a jump from where the frame
            # was made) stores them as data - Mpeg_ParseUntilPicture builds its callback record from $s6 and $s2
            # that way - so there they are reads like any other.
            has_frame = any(i.op in ('addiu', 'daddiu') and i.rt == 29 and i.rs == 29 and i.imm < 0
                            for i in insns.values())
            for a, i in insns.items():
                if has_frame and i.kind == 'store' and i.rs == 29 and i.rt in CS:
                    saved.add(i.rt)
                writes |= regs_of(i)[1] & CS
            writes.discard(31)
            # must-defined, forward
            din = {a: None for a in nodes}
            if nodes:
                din[nodes[0]] = frozenset()
            work = collections.deque(nodes[:1])
            while work:
                a = work.popleft()
                i = insns[a]
                base = set(din[a]) | regs_of(i)[1]
                d = set(base)
                if has_delay_slot(i) and (a + 4) in insns:
                    d |= regs_of(insns[a + 4])[1]
                d = frozenset(d & CS)
                # a likely branch runs its delay slot only when taken: the fall-through does not get its writes
                dnot = frozenset(base & CS) if (i.kind == 'branch' and i.likely) else d
                for t in succ.get(a, []):
                    if t not in din:
                        continue
                    dd = d if (i.kind != 'branch' or t == i.branch_target) else dnot
                    old = din[t]
                    new = dd if old is None else (old & dd)
                    if new != old:
                        din[t] = new
                        work.append(t)

            def reads(i):
                r = regs_of(i)[0] & CS
                if has_frame and i.kind == 'store' and i.rs == 29:
                    r.discard(i.rt)
                if i.kind == 'jr' and i.rs == 31:
                    r.discard(31)
                return r
            lin = set()
            calls = []
            for a in nodes:
                i = insns[a]
                d = din[a] if din[a] is not None else frozenset()
                lin |= reads(i) - d
                ds = insns.get(a + 4) if has_delay_slot(i) else None
                dd = d | (regs_of(i)[1] & CS)
                if ds is not None and not has_delay_slot(ds):
                    lin |= reads(ds) - dd
                    dd = dd | (regs_of(ds)[1] & CS)
                t = None
                if i.kind == 'call' or (i.kind == 'branch' and i.link):
                    t = i.branch_target if i.kind == 'branch' else i.target
                elif i.kind == 'jump' and not (start <= i.target < end):
                    t = i.target
                elif i.kind == 'branch' and not (start <= i.branch_target < end):
                    t = i.branch_target
                if t is not None:
                    calls.append((t, frozenset(dd)))
            if nodes:
                li = insns[nodes[-1]]
                if li.kind not in ('jump', 'jr') and li.op != 'eret':
                    nxt = nodes[-1] + (8 if has_delay_slot(li) else 4)
                    calls.append((nxt, frozenset()))
            for a in jtab:
                if a in unknown_jr or any(not (start <= t < end) for t in jtab[a]):
                    lin |= CS - {31}     # a jump anywhere: the code there may use any saved register
            local[a0] = (lin, calls, saved, writes)
        sin = {a: set(v[0]) for a, v in local.items()}
        sout = {a: set(v[3]) - v[2] for a, v in local.items()}
        changed = True
        rounds = 0
        while changed:
            changed = False
            rounds += 1
            for a, (lin, calls, saved, writes) in local.items():
                ni, no = sin[a], sout[a]
                for t, d in calls:
                    if t in self.hle_abi or t not in sin:
                        continue
                    add = sin[t] - d
                    if not add <= ni:
                        ni |= add
                        changed = True
                    addo = sout[t] - saved
                    if not addo <= no:
                        no |= addo
                        changed = True
        self.sin = {a: frozenset(v) for a, v in sin.items()}
        self.sout = {a: frozenset(v) for a, v in sout.items()}
        # (the saved registers each function stores in its own frame: it may change them in between, and hand c with
        # the changed value to the code it calls; at its exits they are stored back, restored, for whoever reads c
        # next - build 182's fix: Menu_DrawItemList's item count came back from Sprite_DrawEntry (0x1b7520) as a
        # pointer, Dragon Mission's field pause empty and hung; lost with the source in the container's loss)
        self.saved = {a: frozenset(v[2]) for a, v in local.items()}
        self.stats['cs: functions reading saved registers'] = sum(1 for v in sin.values() if v)
        self.stats['cs: functions changing saved registers'] = sum(1 for v in sout.values() if v)
        self.stats['cs: rounds'] = rounds

    # -- what a function reads and writes of the caller-saved registers ----------------------------------------
    # rin[f]: caller-saved GPRs f (or a function it calls or jumps to) may read before writing them; rw[f]: those it
    # may write. A call stores only the dirty registers in rin | rw of the callee and reads back only rw: the rest
    # stay in the caller's C locals. Calls the analysis cannot follow (jalr, syscalls, the HLE functions, jumps
    # through tables out of the function) count as reading and writing them all.
    def analyze_rw(self):
        NC = frozenset(x for x in range(1, 32) if x not in CS)
        local = {}
        for a0, fn in self.funcs.items():
            insns, nodes, succ, labels, jtab, unknown_jr, ds_of = self.cfg(fn)
            start, end = fn.start, fn.end
            din = {a: None for a in nodes}
            if nodes:
                din[nodes[0]] = frozenset()
            work = collections.deque(nodes[:1])
            while work:
                a = work.popleft()
                i = insns[a]
                base = set(din[a]) | regs_of(i)[1]
                d = set(base)
                if has_delay_slot(i) and (a + 4) in insns:
                    d |= regs_of(insns[a + 4])[1]
                d = frozenset(d & NC)
                dnot = frozenset(base & NC) if (i.kind == 'branch' and i.likely) else d
                for t in succ.get(a, []):
                    if t not in din:
                        continue
                    dd = d if (i.kind != 'branch' or t == i.branch_target) else dnot
                    old = din[t]
                    new = dd if old is None else (old & dd)
                    if new != old:
                        din[t] = new
                        work.append(t)
            rin, rw, calls, unknown = set(), set(), [], False
            for a in nodes:
                i = insns[a]
                d = din[a] if din[a] is not None else frozenset()
                r, w = regs_of(i)
                rin |= (r & NC) - d
                rw |= w & NC
                ds = insns.get(a + 4) if has_delay_slot(i) else None
                dd = d | (w & NC)
                if ds is not None and not has_delay_slot(ds):
                    rds, wds = regs_of(ds)
                    rin |= (rds & NC) - dd
                    rw |= wds & NC
                    dd = dd | (wds & NC)
                k = i.kind
                t = None
                if k == 'call' or (k == 'branch' and i.link):
                    t = i.branch_target if k == 'branch' else i.target
                elif k == 'jump' and not (start <= i.target < end):
                    t = i.target
                elif k == 'branch' and not (start <= i.branch_target < end):
                    t = i.branch_target
                elif k in ('jalr', 'syscall') or (k == 'cop0' and i.op == 'eret'):
                    unknown = True
                elif k == 'jr' and i.rs != 31:
                    if a in unknown_jr or a not in jtab or any(not (start <= x < end) for x in jtab[a]):
                        unknown = True
                if t is not None:
                    if t in self.hle_abi or t not in self.funcs:
                        unknown = True
                    else:
                        calls.append((t, frozenset(dd)))
            if nodes:
                li = insns[nodes[-1]]
                if li.kind not in ('jump', 'jr') and li.op != 'eret':
                    nxt = nodes[-1] + (8 if has_delay_slot(li) else 4)
                    if nxt in self.funcs:
                        calls.append((nxt, frozenset()))
                    else:
                        unknown = True
            if unknown:
                rin, rw = set(NC), set(NC)
            local[a0] = (rin, rw, calls)
        R = {a: set(v[0]) for a, v in local.items()}
        W = {a: set(v[1]) for a, v in local.items()}
        changed, rounds = True, 0
        while changed:
            changed = False
            rounds += 1
            for a, (rin, rw, calls) in local.items():
                for t, d in calls:
                    add = R[t] - d
                    if not add <= R[a]:
                        R[a] |= add
                        changed = True
                    if not W[t] <= W[a]:
                        W[a] |= W[t]
                        changed = True
        self.rin = {a: frozenset(v) for a, v in R.items()}
        self.rw = {a: frozenset(v) for a, v in W.items()}
        self.stats['rw: functions touching fewer than all caller-saved registers'] = sum(1 for a in W if len(W[a] | R[a]) < len(NC))
        self.stats['rw: rounds'] = rounds

    # -- (build 226, --cs-elide) the saves of callee-saved registers left out ------------------------------------
    # A function that saves s0-s7 / fp in its frame and restores them at its returns, and never hands c a value of
    # one of them (no callee reads it: sin; none changes it without restoring it: sout; no indirect or tail call, no
    # HLE call), leaves c's copy of it as it found it: its caller keeps the register in a C local anyway (analyze_cs).
    # The save (a quadword store with the upper half read from c), the restore (a quadword load, the upper half
    # written to c) and the store of the restored value into c at the return then do nothing anyone sees, and are
    # left out, when also: the slot is touched by nothing else (sp- or fp-relative accesses, the frame's address
    # taken at or above the save area), every return restores the register in straight-line code with nothing
    # reading it after, no instruction of the function writes its upper 64 bits, and no other entry point lies
    # inside the function (a piece entered elsewhere would restore from a slot nobody wrote).
    W_ACC = {'lb': 1, 'lbu': 1, 'sb': 1, 'lh': 2, 'lhu': 2, 'sh': 2, 'lw': 4, 'lwu': 4, 'sw': 4, 'lwc1': 4, 'swc1': 4,
             'ld': 8, 'sd': 8, 'lq': 16, 'sq': 16, 'lqc2': 16, 'sqc2': 16}

    def analyze_ra_out(self):
        """(build 226, for --cs-elide) the functions that may return with c's ra other than it was: those that leave
        by a tail jump (which stores ra into c when they saved it, and the piece they jump to restores it into its
        local only: 0x14b490 -> 0x14b9d8), and those calling one of them or an HLE function (which may run guest code
        with ra set: call_fn) or anything unknown. The analysis's sout leaves ra out."""
        base, calls = {}, {}
        for a0, fn in self.funcs.items():
            insns, nodes, succ, labels, jtab, unknown_jr, ds_of = self.cfg(fn)
            start, end = fn.start, fn.end
            b, cs_ = False, []
            for a, i in insns.items():
                k = i.kind
                if k in ('jalr', 'syscall') or (k == 'jr' and i.rs != 31):
                    b = True
                elif k == 'jump' and not (start <= i.target < end):
                    b = True
                elif k == 'branch' and not i.link and not (start <= i.branch_target < end):
                    b = True
                elif k == 'call' or (k == 'branch' and i.link):
                    t = i.target if k == 'call' else i.branch_target
                    if t in self.hle or a in HLE_SITE or t not in self.funcs:
                        b = True
                    else:
                        cs_.append(t)
            if nodes:
                li = insns[nodes[-1]]
                if li.kind not in ('jump', 'jr') and not (li.kind == 'branch' and li.op == 'beq' and li.rs == 0 and li.rt == 0):
                    b = True
            base[a0], calls[a0] = b, cs_
        out = dict(base)
        changed = True
        while changed:
            changed = False
            for a0, cs_ in calls.items():
                if not out[a0] and any(out.get(t, True) for t in cs_):
                    out[a0] = True
                    changed = True
        self.ra_out = out
        self.stats['cs elide: functions that may change ra for their caller'] = sum(1 for v in out.values() if v)

    def cs_elide_set(self, fn, insns, nodes, labels, jtab=None, unknown_jr=()):
        """(registers whose saves / restores are left out, {address: register} of those instructions)"""
        none = (frozenset(), {})
        if not getattr(self, 'cs_elide', False) or not nodes:
            return none
        start, end = fn.start, fn.end
        saved = set(getattr(self, 'saved', {}).get(start, frozenset())) - {29}
        if not getattr(self, 'cs_elide_ra', True):
            saved.discard(31)
        if not saved:
            self.stats['cs elide no: no saved registers'] += 1; self.elide_why[fn.start] = 'no saved registers'
            return none
        cand = set(saved)
        calls = []
        any_hle_call = False
        for a, i in insns.items():
            k = i.kind
            if k == 'jr' and i.rs != 31 and jtab and a in jtab and a not in unknown_jr and all(start <= t_ < end for t_ in jtab[a]):
                continue   # (a switch within the function)
            if k in ('jalr', 'syscall', 'break', 'trap', 'unknown', 'cop0') or (k == 'jr' and i.rs != 31):
                self.stats['cs elide no: indirect call, system call or jump'] += 1; self.elide_why[fn.start] = 'indirect call, system call or jump'
                return none
            if k == 'jump' and not (start <= i.target < end):
                self.stats['cs elide no: tail jump'] += 1; self.elide_why[fn.start] = 'tail jump'
                return none
            if k == 'branch' and not i.link and not (start <= i.branch_target < end):
                self.stats['cs elide no: branch out'] += 1; self.elide_why[fn.start] = 'branch out'
                return none
            if k == 'call' or (k == 'branch' and i.link):
                t = i.target if k == 'call' else i.branch_target
                if start < t < end:   # (a call into its own middle: a piece of it run on another frame)
                    self.stats['cs elide no: calls into itself'] += 1; self.elide_why[fn.start] = 'calls into itself'
                    return none
                if t in self.hle_abi and a not in HLE_SITE:
                    any_hle_call = True
                    continue   # (a library call: s0-s7 / fp left alone)
                if t in self.hle or a in HLE_SITE or t not in self.entries or t not in getattr(self, 'sin', {}):
                    self.stats['cs elide no: HLE or unknown call'] += 1; self.elide_why[fn.start] = 'HLE or unknown call'
                    return none
                calls.append(t)
        for t in calls:
            cand -= set(self.sin.get(t, ())) | set(self.sout.get(t, ()))
        if 31 in cand:
            if getattr(self, 'ra_out', None) is None:
                self.analyze_ra_out()
            if any_hle_call or any(self.ra_out.get(t, True) for t in calls):
                cand.discard(31)
        if not cand:
            self.stats['cs elide no: callees read or change them'] += 1; self.elide_why[fn.start] = 'callees read or change them'
        li = insns[nodes[-1]]
        if li.kind not in ('jump', 'jr') and not (li.kind == 'branch' and li.op == 'beq' and li.rs == 0 and li.rt == 0):
            return none   # (falls off the end: a tail call)
        # fp: set from sp (move fp, sp / addiu fp, sp, k) or not at all (then the caller's frame, above this one)
        fp_delta = None
        for a, i in insns.items():
            if 30 in regs_of(i)[1]:
                if i.kind == 'load' and i.rs == 29:
                    continue   # (its restore)
                if i.op in ('addu', 'daddu', 'or') and i.rd == 30 and {i.rs, i.rt} == {29, 0}:
                    d_ = 0
                elif i.op in ('addiu', 'daddiu') and i.rs == 29 and i.rt == 30:
                    d_ = i.imm
                else:
                    self.stats['cs elide no: fp set otherwise'] += 1; self.elide_why[fn.start] = 'fp set otherwise'
                    return none
                if fp_delta not in (None, d_):
                    self.stats['cs elide no: fp set two ways'] += 1; self.elide_why[fn.start] = 'fp set two ways'
                    return none
                fp_delta = d_
        # the slots: each candidate's saves and restores at one offset, one width (8 or 16 bytes)
        slot, sites = {}, {}
        for a, i in sorted(insns.items()):
            if i.kind in ('store', 'load') and i.rs == 29 and i.rt in cand:
                w_ = self.W_ACC.get(i.op)
                if w_ not in (8, 16) or slot.setdefault(i.rt, (i.imm, w_)) != (i.imm, w_):
                    cand.discard(i.rt)
                else:
                    sites[a] = i.rt
        cand &= set(slot)
        if not cand:
            self.stats['cs elide no: slots not one offset and width'] += 1; self.elide_why[fn.start] = 'slots not one offset and width'
            return none
        # saves only while the register still holds what the caller left there: nothing before writes it, no loop
        # back to before the save
        for a, r in sites.items():
            if insns[a].kind == 'store':
                if any(x <= a for x in labels) or any(r in regs_of(insns[x])[1] for x in insns if x < a):
                    cand.discard(r)
        lo_slot = min(slot[r][0] for r in cand) if cand else 0
        for a, i in insns.items():
            if not cand:
                break
            if i.kind in ('load', 'store') and i.rs in (29, 30) and sites.get(a) not in cand:
                if i.rs == 30 and fp_delta is None:
                    if i.imm < 0:
                        self.stats['cs elide no: fp below its frame'] += 1; self.elide_why[fn.start] = 'fp below its frame'
                        return none
                    continue   # (the caller's frame)
                off = i.imm + (fp_delta if i.rs == 30 else 0)
                w_ = self.W_ACC.get(i.op)
                if w_ is None:   # (lwl / lwr / ldl / ldr / sdl ...: the aligned doubleword around it, and the next)
                    off, w_ = (off & ~7) - 8, 24
                for r in list(cand):
                    so, sw_ = slot[r]
                    if off < so + sw_ and so < off + w_:
                        cand.discard(r)
            rd_, wr = regs_of(i)
            # the frame's address taken: below the save area only
            if i.kind not in ('load', 'store') and not (wr & {29, 30}) and (29 in rd_ or (30 in rd_ and fp_delta is not None)):
                if i.op in ('addiu', 'daddiu') and i.rs in (29, 30):
                    if i.imm + (fp_delta if i.rs == 30 else 0) >= lo_slot:
                        self.stats['cs elide no: frame address taken at the save area'] += 1; self.elide_why[fn.start] = 'frame address taken at the save area'
                        return none
                elif i.op in ('addu', 'daddu', 'or') and 0 in (i.rs, i.rt) and ({i.rs, i.rt} & {29, 30}):
                    if (fp_delta if 30 in (i.rs, i.rt) else 0) >= lo_slot:   # (move rd, sp: the frame's bottom)
                        self.stats['cs elide no: frame address taken at the save area'] += 1; self.elide_why[fn.start] = 'frame address taken at the save area'
                        return none
                else:
                    self.stats['cs elide no: frame address taken otherwise'] += 1; self.elide_why[fn.start] = 'frame address taken otherwise'
                    return none
            # the upper halves
            if (i.kind == 'mmi' or i.op in ('lq', 'qmfc2')) and (wr & cand) and sites.get(a) is None:
                cand -= wr
        if not cand:
            self.stats['cs elide no: slots touched otherwise or upper halves written'] += 1; self.elide_why[fn.start] = 'slots touched otherwise or upper halves written'
            return none
        # every return: each register restored in straight-line code before it (or in its delay slot), nothing
        # reading it after; every restore one of those
        used_restores = set()
        for j in [a for a, i in insns.items() if i.kind == 'jr' and i.rs == 31]:
            if (j + 4) in labels:
                self.stats['cs elide no: branch into a return delay slot'] += 1; self.elide_why[fn.start] = 'branch into a return delay slot'
                return none
            win = [j, j + 4]
            if j not in labels:
                p = j - 4
                while p >= start and p in insns:
                    q = insns[p]
                    if has_delay_slot(q) or ((p - 4) in insns and has_delay_slot(insns[p - 4])):
                        break
                    win.insert(0, p)
                    if p in labels:
                        break
                    p -= 4
            for r in list(cand):
                rs_ = [x for x in win if sites.get(x) == r and insns[x].kind == 'load']
                if not rs_:
                    cand.discard(r)
                    continue
                used_restores.update(rs_)
                if any(r in (regs_of(insns[x])[0] | regs_of(insns[x])[1]) for x in win if x > rs_[-1] and x in insns and not (r == 31 and x == j)):
                    cand.discard(r)
        for a, r in sites.items():
            if insns[a].kind == 'load' and a not in used_restores:
                cand.discard(r)
        if not cand:
            self.stats['cs elide no: returns without straight-line restores'] += 1; self.elide_why[fn.start] = 'returns without straight-line restores'
            return none
        return frozenset(cand), {a: r for a, r in sites.items() if r in cand}

    def call_regs(self, t):
        """(caller-saved registers a call to t must store when dirty, those it reads back) or None: all"""
        rw = getattr(self, 'rw', None)
        if rw is None or t in self.hle_abi or t not in self.entries or t not in rw:
            return None
        return self.rin[t] | rw[t], rw[t]

    def function(self, fn, out):
        start, end = fn.start, fn.end
        insns, nodes, succ, labels, jtab, unknown_jr, ds_of = self.cfg(fn, record=True)
        sout_f = self.sout.get(start, frozenset())
        saved_f = getattr(self, 'saved', {}).get(start, frozenset())
        node_set = set(nodes)
        elide, elide_at = self.cs_elide_set(fn, insns, nodes, labels, jtab, unknown_jr)
        if elide:
            self.elide_why[start] = 'elided %s' % ','.join(str(x) for x in sorted(elide))
            self.stats['cs elide: functions'] += 1
            self.stats['cs elide: registers'] += len(elide)
            if not getattr(self, 'cs_elide_check', False):
                saved_f = saved_f - elide
        # registers
        used = set()
        for a, i in insns.items():
            r, w = regs_of(i)
            used |= r | w
        gprs = sorted(x for x in used if 0 < x < 32)
        fprs = sorted(x - FBASE for x in used if FBASE <= x < FBASE + 32)
        # VU0 registers in locals when the function does enough VU0 work for it to pay
        nvu, vfs = 0, set()
        for a, i in insns.items():
            if i.kind == 'vu' or i.op in ('lqc2', 'sqc2'):
                nvu += 1
                w = i.word
                if i.op in ('lqc2', 'sqc2'):
                    vfs.add(i.rt)
                elif i.op not in ('qmfc2', 'qmtc2', 'cfc2', 'ctc2'):
                    vfs |= {(w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31}
                else:
                    vfs.add((w >> 11) & 31)
        vfs.discard(0)
        ncalls = sum(1 for i in insns.values() if i.kind in ('call', 'jalr', 'syscall') or (i.kind == 'branch' and i.link))
        # (each call puts them back into c and reads them again; NEON has 16 registers of four floats)
        self.vfl = frozenset(vfs) if nvu >= self.VFL_MIN and ncalls <= 2 and len(vfs) <= 12 else frozenset()
        if self.vfl:
            self.stats['vu: functions with VU0 registers in locals'] += 1
        uses_lohi = LO in used or HI in used
        uses_facc = FACC in used
        uses_fcond = FCOND in used
        # dirty analysis (forward, may): set of registers written since the last store-back
        def written(i):
            return regs_of(i)[1]
        dirty_in = {a: None for a in nodes}
        if nodes:
            dirty_in[nodes[0]] = frozenset()
        work = collections.deque([nodes[0]] if nodes else [])
        if nodes and nodes[0] != start:
            pass
        # every label and the start can be entered with nothing dirty; seed all nodes reachable
        dirty_out = {}
        while work:
            a = work.popleft()
            i = insns[a]
            d = set(dirty_in[a])
            if i.kind in ('call', 'jalr', 'syscall'):
                # stored before the call and read back after, except the callee-saved ones (see analyze_cs) and the
                # caller-saved ones the callee does not touch (analyze_rw)
                d = d | written(i)
                if has_delay_slot(i) and (a + 4) in insns:
                    d |= written(insns[a + 4])
                cr = self.call_regs(i.target) if i.kind == 'call' else None
                if cr is None:
                    d &= CS
                else:
                    d = {x for x in d if x in CS or (0 < x < 32 and x not in cr[0])}
            else:
                d |= written(i)
                if has_delay_slot(i) and (a + 4) in insns:
                    d |= written(insns[a + 4])
            d = frozenset(d)
            dirty_out[a] = d
            for s in succ.get(a, []):
                if s not in dirty_in:
                    continue
                old = dirty_in[s]
                new = d if old is None else (old | d)
                if new != old:
                    dirty_in[s] = new
                    work.append(s)
        sx_in = self.sx_flow(fn, insns, nodes, succ)[0]
        self.cur_sx = frozenset()

        # unreachable nodes (no path from the start): assume everything dirty
        alld = frozenset(set(gprs) | {FBASE + f for f in fprs} | ({LO, HI} if uses_lohi else set()) |
                         ({FACC} if uses_facc else set()) | ({FCOND} if uses_fcond else set()))
        for a in nodes:
            if dirty_in[a] is None:
                dirty_in[a] = alld

        def store(regs, sx=frozenset()):
            """the registers back into c; sx: those known sign-extended there (their high words made from r)"""
            parts = [self.vf_spill()] if self.vfl else []
            for x in sorted(regs):
                if 0 < x < 32:
                    if x in sx:
                        parts.append('c->r[%d].w[0] = r%d; c->r[%d].w[1] = SX(r%d);' % (x, x, x, x))
                    else:
                        parts.append('c->r[%d].w[0] = r%d; c->r[%d].w[1] = h%d;' % (x, x, x, x))
                elif x == LO:
                    parts.append('c->lo.w[0] = lo; c->lo.w[1] = loh;')
                elif x == HI:
                    parts.append('c->hi.w[0] = hi; c->hi.w[1] = hih;')
                elif FBASE <= x < FBASE + 32:
                    parts.append('c->f[%d] = f%d;' % (x - FBASE, x - FBASE))
                elif x == FACC:
                    parts.append('c->facc = facc;')
                elif x == FCOND:
                    parts.append('c->fcond = fcond;')
            return ' '.join(parts)

        def reload(extra=frozenset(), only=None):
            parts = ['r%d = c->r[%d].w[0]; h%d = c->r[%d].w[1];' % (x, x, x, x) for x in gprs
                     if (x not in CS and (only is None or x in only)) or x in extra]
            parts += ['f%d = c->f[%d];' % (x, x) for x in fprs]
            if uses_lohi:
                parts.append('lo = c->lo.w[0]; loh = c->lo.w[1]; hi = c->hi.w[0]; hih = c->hi.w[1];')
            if uses_facc:
                parts.append('facc = c->facc;')
            if uses_fcond:
                parts.append('fcond = c->fcond;')
            if self.vfl:
                parts.append(self.vf_fill())
            return ' '.join(parts)

        gset = set(gprs)

        def nocs(regs):
            """what to store when leaving the function or handing c to code that does not read s0-s7 / fp / ra:
            the caller-saved registers, the callee-saved ones this function may change for its caller, and those it
            saves and restores itself (c may hold a value of them it handed on in between)"""
            return {x for x in regs if x not in CS or x in sout_f or x in saved_f}

        def call_store(t, regs):
            """what to store before calling guest function t"""
            cr = self.call_regs(t)
            st = {x for x in regs if x not in CS and (cr is None or not (0 < x < 32) or x in cr[0])}
            if t not in self.hle_abi and t in self.entries:
                st |= set(self.sin.get(t, ())) & gset
            return st

        def call_reload(t):
            cr = self.call_regs(t)
            return reload(self.sout.get(t, frozenset()) if t not in self.hle_abi else frozenset(), None if cr is None else cr[1])

        def call_target(t):
            """C expression calling guest address t"""
            if t in self.hle:
                return '%s(c, m);' % self.hle[t]
            if t in self.entries:
                return '%s(c, m);' % cname(t)
            self.missing[t] += 1
            return 'iw_call(c, m, 0x%08xu, 0x%08xu);' % (t, 0)

        e = out.append
        e('/* %s  %08x-%08x */' % (fn.name, start, end))
        e('void %s(CPU *restrict c, uint8_t *restrict m) {' % cname(start))
        if gprs:
            e('  uint32_t ' + ', '.join('r%d = c->r[%d].w[0], h%d = c->r[%d].w[1]' % (x, x, x, x) for x in gprs) + ';')
        if fprs:
            e('  float ' + ', '.join('f%d = c->f[%d]' % (x, x) for x in fprs) + ';')
        if uses_lohi:
            e('  uint32_t lo = c->lo.w[0], loh = c->lo.w[1], hi = c->hi.w[0], hih = c->hi.w[1];')
        if uses_facc:
            e('  float facc = c->facc;')
        if uses_fcond:
            e('  uint32_t fcond = c->fcond;')
        if self.vfl:
            e('  VV ' + ', '.join('v%d = VLD(&c->vf[%d])' % (r, r) for r in sorted(self.vfl)) + ', vacc_ = VLD(&c->vacc);')
        e('  IW_FN_ENTER(c, 0x%xu);' % start)

        def body(i, sink):
            if i.pc in elide_at:
                if getattr(self, 'cs_elide_check', False):
                    # (the check, PC: done as before, and at each restore c's copy compared with the slot: what the
                    # elision takes for granted)
                    if i.kind == 'load':
                        sink.append('iw_cs_check(c, m, 0x%xu, %d, %s, %d);' % (start, elide_at[i.pc], self.addr(i), self.W_ACC[i.op]))
                    self.insn(i, sink, fn)
                    return
                sink.append('/* %s %s: its save / restore left out (cs-elide) */' % (i.op, 'r%d' % elide_at[i.pc]))
                return
            self.insn(i, sink, fn)

        post = [frozenset()]   # (the registers known sign-extended after the current node's branch and delay slot)

        def tail_jump(t, dirty, sink):
            st = store(nocs(dirty) | call_store(t, dirty), post[0])
            sink.append('  { %s IW_FN_LEAVE(c); %s return; }' % (st, call_target(t)))

        def irq_check(dirty, sink):
            sink.append('  if (IW_UNLIKELY(iw_pending)) { %s iw_irq(c, m); %s }' % (store({x for x in dirty if x not in CS}, post[0]), reload()))

        for a in nodes:
            i = insns[a]
            if a in labels:
                e('L_%x:;' % a)
            d_in = dirty_in[a]
            ds = insns.get(a + 4) if has_delay_slot(i) else None
            ds_lines = []
            if ds is not None:
                if has_delay_slot(ds):
                    ds_lines.append('/* branch in delay slot at %08x */' % ds.pc)
                else:
                    self.cur_sx = self.sx_after(i, sx_in[a])
                    body(ds, ds_lines)
            self.cur_sx = sx_in[a]
            post[0] = self.sx_after(i, sx_in[a])
            if ds is not None and not has_delay_slot(ds):
                post[0] = self.sx_after(ds, post[0])
            elif ds is not None:
                post[0] = frozenset()
            sxp = post[0]
            k = i.kind
            dsw = written(ds) if ds is not None else set()
            if k == 'branch':
                cond = self.branch_cond(i)
                t = i.branch_target
                inside = start <= t < end
                backward = inside and t <= a
                d_taken = set(d_in) | dsw | ({31} if i.link else set())
                if i.link:
                    # bltzal / bgezal: a call when taken
                    e('  { int b_ = %s; r31 = 0x%xu; h31 = 0;' % (cond, a + 8))
                    if i.likely:
                        e('  if (b_) {')
                        for l in ds_lines:
                            e('    ' + l)
                        e('    %s %s %s' % (store(call_store(t, d_taken), sxp), call_target(t), call_reload(t)))
                        e('  } }')
                    else:
                        for l in ds_lines:
                            e('    ' + l)
                        e('  if (b_) { %s %s %s } }' % (store(call_store(t, d_taken), sxp), call_target(t), call_reload(t)))
                    continue
                if i.likely:
                    e('  if (%s) {' % cond)
                    for l in ds_lines:
                        e('    ' + l)
                    if inside:
                        if backward:
                            irq_check(d_taken, out)
                        e('    goto L_%x;' % t)
                    else:
                        tail_jump(t, d_taken, out)
                    e('  }')
                else:
                    e('  { int b_ = %s;' % cond)
                    for l in ds_lines:
                        e('    ' + l)
                    if inside:
                        if backward:
                            e('  if (b_) {')
                            irq_check(d_taken, out)
                            e('    goto L_%x; } }' % t)
                        else:
                            e('  if (b_) goto L_%x; }' % t)
                    else:
                        e('  if (b_) {')
                        tail_jump(t, d_taken, out)
                        e('  } }')
                if (a + 4) in labels:
                    # something branches into this delay slot: run it again on that path
                    e('  goto L_%x;' % (a + 8))
                    e('L_%x:;' % (a + 4))
                    self.cur_sx = frozenset()   # (entered from elsewhere: nothing known)
                    ds_lines = []
                    body(ds, ds_lines)
                    for l in ds_lines:
                        e('  ' + l)
                    labels.add(a + 8)
                    if (a + 8) not in node_set and (a + 8) >= end:
                        pass
                continue
            if k == 'jump':
                t = i.target
                for l in ds_lines:
                    e('  ' + l)
                if start <= t < end:
                    if t <= a:
                        irq_check(set(d_in) | dsw, out)
                    e('  goto L_%x;' % t)
                else:
                    tail_jump(t, set(d_in) | dsw, out)
                continue
            if k == 'call':
                e('  r31 = 0x%xu; h31 = 0;' % (a + 8))
                for l in ds_lines:
                    e('  ' + l)
                e('  %s IW_SETPC(c, 0x%xu); %s %s' % (store(call_store(i.target, set(d_in) | dsw | {31}), sxp), a,
                                                    ('%s(c, m);' % HLE_SITE[a]) if a in HLE_SITE else call_target(i.target),
                                                    call_reload(i.target)))
                continue
            if k == 'jalr':
                e('  { uint32_t t_ = %s;' % R(i.rs))
                if i.rd:
                    e('  r%d = 0x%xu; h%d = 0;' % (i.rd, a + 8, i.rd))
                for l in ds_lines:
                    e('  ' + l)
                e('  %s iw_call(c, m, t_, 0x%xu); %s }' % (store({x for x in set(d_in) | dsw | ({i.rd} - {0}) if x not in CS}, sxp), a, reload()))
                continue
            if k == 'jr':
                d = set(d_in) | dsw
                if i.rs == 31:
                    for l in ds_lines:
                        e('  ' + l)
                    e('  %s IW_FN_LEAVE(c); return;' % store(nocs(d), sxp))
                    continue
                e('  { uint32_t t_ = %s;' % R(i.rs))
                for l in ds_lines:
                    e('  ' + l)
                if a in jtab:
                    self.jtables += 1
                    targets = jtab[a]
                    e('  switch (t_) {')
                    for t in sorted(set(targets)):
                        if start <= t < end:
                            e('    case 0x%xu: goto L_%x;' % (t, t))
                    e('  }')
                e('  %s IW_FN_LEAVE(c); iw_call(c, m, t_, 0x%xu); return; }' % (store(set(d) | (CS & gset) - {31}, sxp), a))
                continue
            if k == 'syscall':
                e('  %s IW_SETPC(c, 0x%xu); iw_syscall(c, m, 0x%xu); %s' % (store({x for x in d_in if x not in CS}, sxp), a, a, reload()))
                continue
            if k == 'cop0' and i.op == 'eret':
                e('  iw_cop0(c, m, 0x%08xu, 0x%08xu); %s IW_FN_LEAVE(c); return;  /* eret: back to (Error)EPC, here the caller */' % (a, i.word, store(set(d_in))))
                continue
            body(i, out_lines := [])
            for l in out_lines:
                e('  ' + l)
        # falling off the end
        lastnode = nodes[-1] if nodes else None
        if lastnode is not None:
            li = insns[lastnode]
            falls = li.kind not in ('jump', 'jr') and li.op != 'eret' and not (li.kind == 'branch' and li.op in ('beq',) and li.rs == 0 and li.rt == 0)
            nxt = lastnode + (8 if has_delay_slot(li) else 4)
            dd = set(dirty_out.get(lastnode, alld))
            if nxt in labels and nxt >= end:
                e('L_%x:;' % nxt)
                falls = True
            if falls:
                e('  /* falls through to %08x */' % nxt)
                e('  { %s IW_FN_LEAVE(c); %s return; }' % (store(nocs(alld) | call_store(nxt, alld)), call_target(nxt)))
        if not nodes:
            e('  IW_FN_LEAVE(c); return;')
        e('}')
        e('')

    def branch_cond(self, i):
        o = i.op
        rs, rt = i.rs, i.rt
        both = self.isx(rs) and self.isx(rt)
        if o in ('beq', 'beql'):
            if rs == rt:
                return '1'
            if both:
                return '%s == %s' % (R(rs), R(rt))
            if rt == 0:
                return '(%s | %s) == 0' % (R(rs), H(rs))
            if rs == 0:
                return '(%s | %s) == 0' % (R(rt), H(rt))
            return '(%s == %s && %s == %s)' % (R(rs), R(rt), H(rs), H(rt))
        if o in ('bne', 'bnel'):
            if rs == rt:
                return '0'
            if both:
                return '%s != %s' % (R(rs), R(rt))
            if rt == 0:
                return '(%s | %s) != 0' % (R(rs), H(rs))
            if rs == 0:
                return '(%s | %s) != 0' % (R(rt), H(rt))
            return '(%s != %s || %s != %s)' % (R(rs), R(rt), H(rs), H(rt))
        if o in ('blez', 'blezl'):
            if self.isx(rs):
                return '(int32_t)%s <= 0' % R(rs)
            return '(int64_t)%s <= 0' % V64(rs)
        if o in ('bgtz', 'bgtzl'):
            if self.isx(rs):
                return '(int32_t)%s > 0' % R(rs)
            return '(int64_t)%s > 0' % V64(rs)
        if self.isx(rs) and o in ('bltz', 'bltzl', 'bltzal', 'bltzall'):
            return '(int32_t)%s < 0' % R(rs)
        if self.isx(rs) and o in ('bgez', 'bgezl', 'bgezal', 'bgezall'):
            return '(int32_t)%s >= 0' % R(rs)
        if o in ('bltz', 'bltzl', 'bltzal', 'bltzall'):
            return '(int32_t)%s < 0' % H(rs)
        if o in ('bgez', 'bgezl', 'bgezal', 'bgezall'):
            return '(int32_t)%s >= 0' % H(rs)
        if o in ('bc1t', 'bc1tl'):
            return 'fcond'
        if o in ('bc1f', 'bc1fl'):
            return '!fcond'
        if o in ('bc0t', 'bc0tl'):
            return 'iw_cpcond0(c)'
        if o in ('bc0f', 'bc0fl'):
            return '!iw_cpcond0(c)'
        if o in ('bc2t', 'bc2tl'):
            return '0'
        if o in ('bc2f', 'bc2fl'):
            return '1'
        raise ValueError(o)

    def find_jump_table(self, insns, jr_pc, start, end):
        r = self.find_jump_table_w(insns, jr_pc, start, end, False)
        if r is None:
            r = self.find_jump_table_w(insns, jr_pc, start, end, True)
        return r

    def find_jump_table_w(self, insns, jr_pc, start, end, wide):
        """Switch tables: evaluate the block before the jr with constants (lui / addiu / ori, $gp) and
        'constant + unknown index' values, to find the table address in   lw rX, k(base); jr rX.
        The number of entries comes from a preceding sltiu bound when there is one."""
        GP = self.prog.gp
        jr = insns[jr_pc]
        first = jr_pc
        while first - 4 >= start and first - 4 >= jr_pc - 96:
            i = insns.get(first - 4)
            # wide: conditional branches are crossed (the bound check jumps away to the default case)
            if i is None or i.kind in ('jump', 'jr', 'call', 'jalr') or (not wide and i.kind == 'branch'):
                break
            first -= 4
        val = {0: ('c', 0), 28: ('c', GP)}
        table = None
        for pc in range(first, jr_pc, 4):
            i = insns[pc]
            o = i.op
            def g(r):
                return val.get(r, ('u', 0))
            if o == 'lui':
                val[i.rt] = ('c', i.uimm << 16)
            elif o in ('addiu', 'daddiu'):
                k, v = g(i.rs)
                val[i.rt] = (k, (v + i.imm) & 0xFFFFFFFF) if k in ('c', 'b') else ('u', 0)
            elif o == 'ori':
                k, v = g(i.rs)
                val[i.rt] = ('c', v | i.uimm) if k == 'c' else ('u', 0)
            elif o in ('addu', 'daddu'):
                (k1, v1), (k2, v2) = g(i.rs), g(i.rt)
                if k1 == 'c' and k2 == 'c':
                    val[i.rd] = ('c', (v1 + v2) & 0xFFFFFFFF)
                elif k1 == 'c' and k2 == 'u':
                    val[i.rd] = ('b', v1)
                elif k2 == 'c' and k1 == 'u':
                    val[i.rd] = ('b', v2)
                else:
                    val[i.rd] = ('u', 0)
            elif o == 'lw':
                k, v = g(i.rs)
                if k == 'b' and i.rt == jr.rs or (k == 'b'):
                    val[i.rt] = ('t', (v + i.imm) & 0xFFFFFFFF)
                else:
                    val[i.rt] = ('u', 0)
            else:
                _, w = regs_of(i)
                for r in w:
                    if r < 32:
                        val[r] = ('u', 0)
        k, table = val.get(jr.rs, ('u', 0))
        if k != 't':
            return None
        # bound
        count = None
        pc = jr_pc - 4
        while pc >= start and pc >= first - 24:
            i = insns.get(pc)
            if i is not None and i.op == 'sltiu':
                count = i.uimm
                break
            pc -= 4
        targets = []
        for n in range(count if count is not None else 1024):
            t = self.prog.word(table + 4 * n)
            if count is None and (not (start <= t < end) or t & 3):
                break
            targets.append(t)
        self.tables_found.append((jr_pc, table, len(targets), count is not None))
        return targets or None


def load_functions(path):
    rows = list(csv.DictReader(open(path)))
    fns = {}
    for r in rows:
        s = int(r['Start'], 16)
        e = int(r['End'], 16)
        if e <= s:
            continue
        fns[s] = Func(r['Name'], s, e)
    return fns


HLE_ASGUEST = set()   # runtime functions standing in for guest code register for register ("asguest" in hle.txt):
                      # calls to them store and reload what calls to the guest function would
HLE_SITE = {}         # ("site <call address> <runtime function>" in hle.txt) one call instruction's target replaced by a
                      # runtime function standing in for the guest one register for register (stores and reloads as
                      # the guest function's); the function itself is still called everywhere else

def load_hle(path):
    hle = {}
    if path and os.path.exists(path):
        for line in open(path):
            line = line.split('#')[0].strip()
            if not line:
                continue
            parts = line.split()
            if parts[0] == 'site':
                HLE_SITE[int(parts[1], 16)] = parts[2]
                continue
            a, n = parts[0], parts[1]
            hle[int(a, 16)] = n
            if 'asguest' in parts[2:]:
                HLE_ASGUEST.add(int(a, 16))
    return hle


def write_if_changed(path, text):
    """leave unchanged files alone, so that make only rebuilds what changed"""
    try:
        if open(path).read() == text:
            return False
    except OSError:
        pass
    with open(path, 'w') as f:
        f.write(text)
    return True


def main():
    elf, fcsv, outdir = sys.argv[1:4]
    nfiles = 64
    hle_path = None
    entries_path = None
    text_end = 0x382700
    boot = 'SLES_553.47'
    merge_tails = False   # (build 221: --merge-tails)
    cs_elide = bool(os.environ.get('IW_CS_ELIDE'))
    cs_elide_check = False
    sp_names = False
    args = sys.argv[4:]
    while args:
        if args[0] == '--hle':
            hle_path = args[1]
            args = args[2:]
        elif args[0] == '--files':
            nfiles = int(args[1])
            args = args[2:]
        elif args[0] == '--entries':
            entries_path = args[1]
            args = args[2:]
        elif args[0] == '--text-end':
            text_end = int(args[1], 16)
            args = args[2:]
        elif args[0] == '--boot':
            boot = args[1]
            args = args[2:]
        elif args[0] == '--merge-tails':
            merge_tails = True
            args = args[1:]
        elif args[0] == '--sp-names':   # (build 226: sp-relative accesses through LWs / SWs ..., iwcpu.h IW_SP_RAW)
            sp_names = True
            args = args[1:]
        elif args[0] == '--cs-elide':   # (build 226)
            cs_elide = True
            args = args[1:]
        elif args[0] == '--cs-elide-check':   # (build 226, PC: the elision's assumption checked at every restore)
            cs_elide = cs_elide_check = True
            args = args[1:]
        else:
            raise SystemExit('unknown argument ' + args[0])
    prog = Program(elf)
    funcs = load_functions(fcsv)
    hle = load_hle(hle_path)
    starts = sorted(funcs)
    # extra entry points: targets of jal / j / branches that leave their function and are not function starts
    owner = {}
    for s in starts:
        owner[s] = funcs[s]
    import bisect

    def containing(a):
        k = bisect.bisect_right(starts, a) - 1
        if k >= 0:
            f = funcs[starts[k]]
            if f.start <= a < f.end:
                return f
        return None

    entries = set(starts)
    added = []

    # switch tables whose cases lie past the function's end (Ghidra split the function there): the function
    # is extended over them (the pieces it swallows stay functions of their own as well)
    tmp = Emitter(prog, funcs, hle, entries)
    grown = 0
    for s_ in starts:
        f = funcs[s_]
        for _ in range(8):
            insns = {pc: decode(prog.word(pc), pc) for pc in range(f.start, f.end + 4, 4)}
            far = 0
            for pc, i in insns.items():
                if pc < f.end and i.kind == 'jr' and i.rs != 31:
                    ts = tmp.find_jump_table(insns, pc, f.start, f.end)
                    for t in ts or ():
                        if f.end <= t < f.end + 0x2000 and not t & 3:
                            far = max(far, t)
            if not far:
                break
            g = containing(far)
            new_end = g.end if g is not None else far + 4
            if new_end <= f.end:
                break
            f.end = new_end
            grown += 1
    print('functions extended over their switch cases: %d' % grown)

    # (build 221) a function the map ends too early: its code branches (a conditional branch) into the next piece of
    # the map, which follows it within a few words and has no prologue: the boundary lies inside one function (the
    # mesh loop FUN_001324a0, its loop's test in "gap_00132750"; ~1100 such pieces in the USA map). Each branch across
    # was a tail call (every live register stored into the CPU state and loaded again), on each turn of a loop across
    # the boundary: the function is extended over the piece (which stays a function of its own as well, for whatever
    # else reaches it). --merge-tails
    tails = 0
    if merge_tails:
        for k_, s_ in enumerate(starts):
            f = funcs[s_]
            k2 = k_ + 1
            for _ in range(32):
                while k2 < len(starts) and starts[k2] < f.end:
                    k2 += 1
                if k2 >= len(starts):
                    break
                g = funcs[starts[k2]]
                if g.start - f.end > 16 or g.end <= g.start:
                    break
                first = decode(prog.word(g.start), g.start)
                if first.op == 'addiu' and first.rt == 29 and first.rs == 29 and first.imm < 0:
                    break
                into = False
                for pc in range(f.start, f.end, 4):
                    i = decode(prog.word(pc), pc)
                    if i.kind == 'branch' and g.start <= i.branch_target < g.end:
                        into = True
                        break
                if not into:
                    break
                f.end = g.end
                tails += 1
    print('functions extended over the pieces of the map their branches reach: %d' % tails)

    def outside_targets(f):
        res = set()
        for pc in range(f.start, f.end, 4):
            i = decode(prog.word(pc), pc)
            t = None
            if i.kind == 'call':
                t = i.target
            elif i.kind == 'jump':
                t = i.target if not (f.start <= i.target < f.end) else None
            elif i.kind == 'branch':
                t = i.branch_target if not (f.start <= i.branch_target < f.end) else None
            if t is not None and TEXT_BASE <= t < prog.end:
                res.add(t)
        # falling through the end (past a delay slot that hangs over the end)
        last = decode(prog.word(f.end - 4), f.end - 4)
        prev = decode(prog.word(f.end - 8), f.end - 8) if f.end - 8 >= f.start else None
        if not (last.kind in ('jr', 'jump') or (prev is not None and prev.kind in ('jr', 'jump')) or last.op == 'eret'):
            res.add(f.end + 4 if has_delay_slot(last) else f.end)
        return res

    extra = entries_path or os.path.join(os.path.dirname(os.path.abspath(fcsv)), 'config', 'entries.txt')
    if os.path.exists(extra):
        for line in open(extra):
            line = line.split('#')[0].strip()
            if line:
                t = int(line, 16)
                cf = containing(t)
                if cf is not None and t not in entries:
                    ef = Func('%s+%x' % (cf.name, t - cf.start), t, cf.end)
                    ef.is_entry = True
                    funcs[t] = ef
                    entries.add(t)
                    added.append(t)
    work = [funcs[s] for s in sorted(funcs)]
    while work:
        f = work.pop()
        for t in outside_targets(f):
            if t in entries:
                continue
            cf = containing(t)
            if cf is None:
                continue
            ef = Func('%s+%x' % (cf.name, t - cf.start), t, cf.end)
            ef.is_entry = True
            funcs[t] = ef
            entries.add(t)
            added.append(t)
            work.append(ef)
    pending = added
    em = Emitter(prog, funcs, hle, entries)
    em.cs_elide = cs_elide
    em.sp_names = sp_names
    em.cs_elide_check = cs_elide_check
    em.analyze_cs()
    em.analyze_rw()
    em.analyze_ret_sx()
    os.makedirs(outdir, exist_ok=True)
    allf = sorted(funcs)
    # files by fixed address ranges, so that a change only rewrites the files it touches
    span = (text_end - TEXT_BASE + nfiles - 1) // nfiles
    groups = [[] for _ in range(nfiles)]
    for s_ in allf:
        groups[min((s_ - TEXT_BASE) // span, nfiles - 1)].append(s_)
    groups = [g for g in groups if g]
    write_if_changed(os.path.join(outdir, 'target.h'),
                     '/* generated by tools/iwrecomp/emit.py: the executable this code was made from */\n'
                     '#define IW_BOOT_ELF "%s"\n#define IW_TEXT_HI 0x%08xu\n#define IW_GP 0x%08xu\n'
                     '#define IW_CHECK_ADDR 0x001001acu\n#define IW_CHECK_WORD 0x%08xu\n'
                     '#define IW_NTSC %d\n'
                     % (boot, (text_end + 0xFF) & ~0xFF, prog.gp, prog.word(0x1001ac),
                        0 if boot.upper().startswith(('SLES', 'SCES')) else 1))
    hdr = os.path.join(outdir, 'iwfuncs.h')
    import io
    with io.StringIO() as h:
        h.write('/* generated by tools/iwrecomp/emit.py */\n#include "iwcpu.h"\nextern volatile uint32_t iw_pending;\n')
        if em.cs_elide_check:
            h.write('void iw_cs_check(CPU *c, uint8_t *m, uint32_t fn, int r, uint32_t a, int w);\n')
        h.write('uint32_t iw_cfc2(CPU *c, int r);\nvoid iw_ctc2(CPU *c, uint8_t *m, int r, uint32_t v);\n')
        h.write('void iw_vclip(CPU *c, int fs, int ft);\nvoid iw_vu0_misc(CPU *c, uint8_t *m, uint32_t w);\nint iw_cpcond0(CPU *c);\n')
        h.write('#include "mmi_ops.h"\n')
        for s in allf:
            h.write('void %s(CPU *restrict c, uint8_t *restrict m);\n' % cname(s))
        write_if_changed(hdr, h.getvalue())
    # the runtime functions standing in for library functions are declared where they are called (so that a
    # change to the list rebuilds only the files calling what changed, not everything through iwfuncs.h)
    def hle_protos(text):
        return ['void %s(CPU *restrict c, uint8_t *restrict m);' % n for n in sorted(set(hle.values()) | set(HLE_SITE.values()))
                if n + '(c, m)' in text]
    for gi, g in enumerate(groups):
        lines = []
        for s in g:
            em.function(funcs[s], lines)
        body = '\n'.join(lines)
        head = ['/* generated by tools/iwrecomp/emit.py */', '#include "iwfuncs.h"'] + hle_protos(body) + ['']
        write_if_changed(os.path.join(outdir, 'code_%03d.c' % gi), '\n'.join(head) + '\n' + body)
    # the table of entry points, for indirect calls
    with io.StringIO() as f:
        f.write('/* generated by tools/iwrecomp/emit.py */\n#include "iwfuncs.h"\n')
        for n in sorted(set(hle.values())):
            f.write('void %s(CPU *restrict c, uint8_t *restrict m);\n' % n)
        f.write('const uint32_t iw_fn_count = %d;\n' % len(allf))
        f.write('const uint32_t iw_fn_addr[] = {\n')
        for s in allf:
            f.write('0x%08xu,\n' % s)
        f.write('};\nconst GuestFn iw_fn_ptr[] = {\n')
        for s in allf:
            f.write('%s,\n' % (hle[s] if s in hle else cname(s)))
        f.write('};\n')
        f.write('const char *const iw_fn_name[] = {\n')
        for s in allf:
            f.write('"%s",\n' % funcs[s].name.replace('"', ''))
        f.write('};\n')
        write_if_changed(os.path.join(outdir, 'table.c'), f.getvalue())
    print('functions %d (entries added %d), files %d, jump tables %d, unresolved jr %d, missing targets %d'
          % (len(allf), len(pending), len(groups), em.jtables, len(em.unresolved_jr), len(em.missing)))
    if em.cs_elide and os.environ.get('IW_CS_ELIDE_WHY'):
        with open(os.environ['IW_CS_ELIDE_WHY'], 'w') as f_:
            for a_, w_ in sorted(em.elide_why.items()):
                f_.write('%08x %s\n' % (a_, w_))
    for k, v in sorted(em.stats.items()):
        print('  %s %d' % (k, v))
    if em.unresolved_jr:
        print('unresolved jr:', ' '.join('%s@%x' % x for x in em.unresolved_jr[:40]))
    if em.missing:
        print('missing:', ' '.join('%x' % x for x in list(em.missing)[:40]))


if __name__ == '__main__':
    main()
