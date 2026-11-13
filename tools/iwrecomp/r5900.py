"""R5900 (PS2 Emotion Engine) instruction decoder.

decode(word, pc) -> Insn with:
  op      mnemonic (lower case, e.g. 'addiu', 'pextlw', 'vmaddx')
  rs rt rd sa imm (sign-extended 16-bit) uimm (zero-extended) target (for j/jal) funct
  kind    one of: 'alu', 'load', 'store', 'branch', 'jump', 'call', 'jr', 'jalr', 'syscall', 'break',
          'cop0', 'fpu', 'vu', 'mmi', 'nop', 'sync', 'cache', 'unknown'
  likely  True for branch-likely (delay slot only executed when taken)
  link    True when the instruction writes $ra (or rd for jalr)
"""

REG = ['zero', 'at', 'v0', 'v1', 'a0', 'a1', 'a2', 'a3', 't0', 't1', 't2', 't3', 't4', 't5', 't6', 't7',
       's0', 's1', 's2', 's3', 's4', 's5', 's6', 's7', 't8', 't9', 'k0', 'k1', 'gp', 'sp', 'fp', 'ra']


class Insn:
    __slots__ = ('pc', 'word', 'op', 'rs', 'rt', 'rd', 'sa', 'imm', 'uimm', 'target', 'funct', 'kind',
                 'likely', 'link', 'fmt', 'ft', 'fs', 'fd', 'dest', 'bc')

    def __init__(self, pc, word):
        self.pc = pc
        self.word = word
        self.rs = (word >> 21) & 31
        self.rt = (word >> 16) & 31
        self.rd = (word >> 11) & 31
        self.sa = (word >> 6) & 31
        self.funct = word & 63
        self.uimm = word & 0xFFFF
        self.imm = self.uimm - 0x10000 if self.uimm & 0x8000 else self.uimm
        self.target = ((pc + 4) & 0xF0000000) | ((word & 0x03FFFFFF) << 2)
        self.op = 'unknown'
        self.kind = 'unknown'
        self.likely = False
        self.link = False
        # FPU/VU field aliases
        self.fmt = self.rs
        self.ft = self.rt
        self.fs = self.rd
        self.fd = self.sa
        self.dest = (word >> 21) & 15   # VU xyzw mask (x = bit 3)
        self.bc = word & 3              # VU broadcast field

    def __repr__(self):
        return '%08x: %08x %s' % (self.pc, self.word, self.op)

    @property
    def branch_target(self):
        return (self.pc + 4 + (self.imm << 2)) & 0xFFFFFFFF


SPECIAL = {
    0: 'sll', 2: 'srl', 3: 'sra', 4: 'sllv', 6: 'srlv', 7: 'srav', 8: 'jr', 9: 'jalr', 10: 'movz', 11: 'movn',
    12: 'syscall', 13: 'break', 15: 'sync', 16: 'mfhi', 17: 'mthi', 18: 'mflo', 19: 'mtlo', 20: 'dsllv',
    22: 'dsrlv', 23: 'dsrav', 24: 'mult', 25: 'multu', 26: 'div', 27: 'divu', 32: 'add', 33: 'addu',
    34: 'sub', 35: 'subu', 36: 'and', 37: 'or', 38: 'xor', 39: 'nor', 40: 'mfsa', 41: 'mtsa', 42: 'slt',
    43: 'sltu', 44: 'dadd', 45: 'daddu', 46: 'dsub', 47: 'dsubu', 48: 'tge', 49: 'tgeu', 50: 'tlt',
    51: 'tltu', 52: 'teq', 54: 'tne', 56: 'dsll', 58: 'dsrl', 59: 'dsra', 60: 'dsll32', 62: 'dsrl32',
    63: 'dsra32',
}
REGIMM = {0: 'bltz', 1: 'bgez', 2: 'bltzl', 3: 'bgezl', 8: 'tgei', 9: 'tgeiu', 10: 'tlti', 11: 'tltiu',
          12: 'teqi', 14: 'tnei', 16: 'bltzal', 17: 'bgezal', 18: 'bltzall', 19: 'bgezall', 24: 'mtsab',
          25: 'mtsah'}
PRIMARY = {
    2: 'j', 3: 'jal', 4: 'beq', 5: 'bne', 6: 'blez', 7: 'bgtz', 8: 'addi', 9: 'addiu', 10: 'slti',
    11: 'sltiu', 12: 'andi', 13: 'ori', 14: 'xori', 15: 'lui', 20: 'beql', 21: 'bnel', 22: 'blezl',
    23: 'bgtzl', 24: 'daddi', 25: 'daddiu', 26: 'ldl', 27: 'ldr', 30: 'lq', 31: 'sq', 32: 'lb', 33: 'lh',
    34: 'lwl', 35: 'lw', 36: 'lbu', 37: 'lhu', 38: 'lwr', 39: 'lwu', 40: 'sb', 41: 'sh', 42: 'swl', 43: 'sw',
    44: 'sdl', 45: 'sdr', 46: 'swr', 47: 'cache', 49: 'lwc1', 51: 'pref', 54: 'lqc2', 55: 'ld', 57: 'swc1',
    62: 'sqc2', 63: 'sd',
}
MMI = {0: 'madd', 1: 'maddu', 4: 'plzcw', 16: 'mfhi1', 17: 'mthi1', 18: 'mflo1', 19: 'mtlo1', 24: 'mult1',
       25: 'multu1', 26: 'div1', 27: 'divu1', 32: 'madd1', 33: 'maddu1', 48: 'pmfhl', 49: 'pmthl',
       52: 'psllh', 54: 'psrlh', 55: 'psrah', 60: 'psllw', 62: 'psrlw', 63: 'psraw'}
MMI0 = {0: 'paddw', 1: 'psubw', 2: 'pcgtw', 3: 'pmaxw', 4: 'paddh', 5: 'psubh', 6: 'pcgth', 7: 'pmaxh',
        8: 'paddb', 9: 'psubb', 10: 'pcgtb', 16: 'paddsw', 17: 'psubsw', 18: 'pextlw', 19: 'ppacw',
        20: 'paddsh', 21: 'psubsh', 22: 'pextlh', 23: 'ppach', 24: 'paddsb', 25: 'psubsb', 26: 'pextlb',
        27: 'ppacb', 30: 'pext5', 31: 'ppac5'}
MMI1 = {1: 'pabsw', 2: 'pceqw', 3: 'pminw', 4: 'padsbh', 5: 'pabsh', 6: 'pceqh', 7: 'pminh', 10: 'pceqb',
        16: 'padduw', 17: 'psubuw', 18: 'pextuw', 20: 'padduh', 21: 'psubuh', 22: 'pextuh', 24: 'paddub',
        25: 'psubub', 26: 'pextub', 27: 'qfsrv'}
MMI2 = {0: 'pmaddw', 2: 'psllvw', 3: 'psrlvw', 4: 'pmsubw', 8: 'pmfhi', 9: 'pmflo', 10: 'pinth',
        12: 'pmultw', 13: 'pdivw', 14: 'pcpyld', 16: 'pmaddh', 17: 'phmadh', 18: 'pand', 19: 'pxor',
        20: 'pmsubh', 21: 'phmsbh', 26: 'pexeh', 27: 'prevh', 28: 'pmulth', 29: 'pdivbw', 30: 'pexew',
        31: 'prot3w'}
MMI3 = {0: 'pmadduw', 3: 'psravw', 8: 'pmthi', 9: 'pmtlo', 10: 'pinteh', 12: 'pmultuw', 13: 'pdivuw',
        14: 'pcpyud', 18: 'por', 19: 'pnor', 26: 'pexch', 27: 'pcpyh', 30: 'pexcw'}
FPU_S = {0: 'add.s', 1: 'sub.s', 2: 'mul.s', 3: 'div.s', 4: 'sqrt.s', 5: 'abs.s', 6: 'mov.s', 7: 'neg.s',
         22: 'rsqrt.s', 24: 'adda.s', 25: 'suba.s', 26: 'mula.s', 28: 'madd.s', 29: 'msub.s',
         30: 'madda.s', 31: 'msuba.s', 36: 'cvt.w.s', 40: 'max.s', 41: 'min.s', 48: 'c.f.s', 50: 'c.eq.s',
         52: 'c.lt.s', 54: 'c.le.s'}
BC = 'xyzw'
VU1 = {}
for i, n in enumerate(('vadd', 'vsub', 'vmadd', 'vmsub', 'vmax', 'vmini', 'vmul')):
    for b in range(4):
        VU1[i * 4 + b] = n + BC[b]
VU1.update({28: 'vmulq', 29: 'vmaxi', 30: 'vmuli', 31: 'vminii', 32: 'vaddq', 33: 'vmaddq', 34: 'vaddi',
            35: 'vmaddi', 36: 'vsubq', 37: 'vmsubq', 38: 'vsubi', 39: 'vmsubi', 40: 'vadd', 41: 'vmadd',
            42: 'vmul', 43: 'vmax', 44: 'vsub', 45: 'vmsub', 46: 'vopmsub', 47: 'vmini', 48: 'viadd',
            49: 'visub', 50: 'viaddi', 52: 'viand', 53: 'vior', 56: 'vcallms', 57: 'vcallmsr'})
VU2 = {}
for i, n in enumerate(('vadda', 'vsuba', 'vmadda', 'vmsuba')):
    for b in range(4):
        VU2[i * 4 + b] = n + BC[b]
for b in range(4):
    VU2[24 + b] = 'vmula' + BC[b]
VU2.update({16: 'vitof0', 17: 'vitof4', 18: 'vitof12', 19: 'vitof15', 20: 'vftoi0', 21: 'vftoi4',
            22: 'vftoi12', 23: 'vftoi15', 28: 'vmulaq', 29: 'vabs', 30: 'vmulai', 31: 'vclipw',
            32: 'vaddaq', 33: 'vmaddaq', 34: 'vaddai', 35: 'vmaddai', 36: 'vsubaq', 37: 'vmsubaq',
            38: 'vsubai', 39: 'vmsubai', 40: 'vadda', 41: 'vmadda', 42: 'vmula', 44: 'vsuba', 45: 'vmsuba',
            46: 'vopmula', 47: 'vnop', 48: 'vmove', 49: 'vmr32', 52: 'vlqi', 53: 'vsqi', 54: 'vlqd',
            55: 'vsqd', 56: 'vdiv', 57: 'vsqrt', 58: 'vrsqrt', 59: 'vwaitq', 60: 'vmtir', 61: 'vmfir',
            62: 'vilwr', 63: 'viswr', 64: 'vrnext', 65: 'vrget', 66: 'vrinit', 67: 'vrxor'})

LOADS = {'lb', 'lh', 'lwl', 'lw', 'lbu', 'lhu', 'lwr', 'lwu', 'ldl', 'ldr', 'ld', 'lq', 'lwc1', 'lqc2'}
STORES = {'sb', 'sh', 'swl', 'sw', 'sdl', 'sdr', 'swr', 'sd', 'sq', 'swc1', 'sqc2'}


def decode(word, pc):
    i = Insn(pc, word)
    opc = word >> 26
    if word == 0:
        i.op, i.kind = 'nop', 'nop'
        return i
    if opc == 0:
        n = SPECIAL.get(i.funct)
        if n is None:
            return i
        i.op = n
        if n == 'jr':
            i.kind = 'jr'
        elif n == 'jalr':
            i.kind, i.link = 'jalr', True
        elif n == 'syscall':
            i.kind = 'syscall'
        elif n == 'break':
            i.kind = 'break'
        elif n == 'sync':
            i.kind = 'sync'
        elif n in ('mult', 'multu', 'div', 'divu', 'mfhi', 'mthi', 'mflo', 'mtlo', 'mfsa', 'mtsa'):
            i.kind = 'alu'
        elif n[0] == 't' and n not in ():
            i.kind = 'trap'
        else:
            i.kind = 'alu'
            if n == 'sll' and i.rd == 0:
                i.op, i.kind = 'nop', 'nop'
        return i
    if opc == 1:
        n = REGIMM.get(i.rt)
        if n is None:
            return i
        i.op = n
        if n.startswith('b'):
            i.kind = 'branch'
            i.likely = n.endswith('l') and n not in ('bltzal', 'bgezal')
            if n in ('bltzall', 'bgezall'):
                i.likely = True
            i.link = 'al' in n
        elif n.startswith('t'):
            i.kind = 'trap'
        else:
            i.kind = 'alu'
        return i
    if opc == 16:
        i.kind = 'cop0'
        if i.rs == 0:
            i.op = 'mfc0'
        elif i.rs == 4:
            i.op = 'mtc0'
        elif i.rs == 8:
            i.op = ('bc0f', 'bc0t', 'bc0fl', 'bc0tl')[i.rt & 3]
            i.kind = 'branch'
            i.likely = (i.rt & 2) != 0
        elif i.rs == 16:
            i.op = {1: 'tlbr', 2: 'tlbwi', 6: 'tlbwr', 8: 'tlbp', 24: 'eret', 56: 'ei', 57: 'di'}.get(i.funct, 'c0?')
        else:
            i.op = 'cop0?'
        return i
    if opc == 17:
        i.kind = 'fpu'
        if i.rs == 0:
            i.op = 'mfc1'
        elif i.rs == 2:
            i.op = 'cfc1'
        elif i.rs == 4:
            i.op = 'mtc1'
        elif i.rs == 6:
            i.op = 'ctc1'
        elif i.rs == 8:
            i.op = ('bc1f', 'bc1t', 'bc1fl', 'bc1tl')[i.rt & 3]
            i.kind = 'branch'
            i.likely = (i.rt & 2) != 0
        elif i.rs == 16:
            i.op = FPU_S.get(i.funct, 'fpu.s?')
        elif i.rs == 20:
            i.op = 'cvt.s.w' if i.funct == 32 else 'fpu.w?'
        else:
            i.op = 'fpu?'
        if i.op.endswith('?'):
            i.kind = 'unknown'
        return i
    if opc == 18:
        i.kind = 'vu'
        if i.rs & 16:
            if i.funct >= 60:
                idx = (((word >> 6) & 31) << 2) | (word & 3)
                i.op = VU2.get(idx, 'vu2?')
            else:
                i.op = VU1.get(i.funct, 'vu1?')
        else:
            i.op = {1: 'qmfc2', 2: 'cfc2', 5: 'qmtc2', 6: 'ctc2'}.get(i.rs)
            if i.rs == 8:
                i.op = ('bc2f', 'bc2t', 'bc2fl', 'bc2tl')[i.rt & 3]
                i.kind = 'branch'
                i.likely = (i.rt & 2) != 0
            if i.op is None:
                i.op = 'cop2?'
        if i.op.endswith('?'):
            i.kind = 'unknown'
        return i
    if opc == 28:
        i.kind = 'mmi'
        f = i.funct
        if f == 8:
            n = MMI0.get(i.sa)
        elif f == 40:
            n = MMI1.get(i.sa)
        elif f == 9:
            n = MMI2.get(i.sa)
        elif f == 41:
            n = MMI3.get(i.sa)
        else:
            n = MMI.get(f)
        if n is None:
            i.kind = 'unknown'
            return i
        i.op = n
        return i
    n = PRIMARY.get(opc)
    if n is None:
        return i
    i.op = n
    if n == 'j':
        i.kind = 'jump'
    elif n == 'jal':
        i.kind, i.link = 'call', True
    elif n in ('beq', 'bne', 'blez', 'bgtz', 'beql', 'bnel', 'blezl', 'bgtzl'):
        i.kind = 'branch'
        i.likely = n.endswith('l')
    elif n in LOADS:
        i.kind = 'load'
    elif n in STORES:
        i.kind = 'store'
    elif n == 'cache':
        i.kind = 'cache'
    elif n == 'pref':
        i.kind = 'nop'
    else:
        i.kind = 'alu'
    return i


def has_delay_slot(i):
    return i.kind in ('branch', 'jump', 'call', 'jr', 'jalr')
