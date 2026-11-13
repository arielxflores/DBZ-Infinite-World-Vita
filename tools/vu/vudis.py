#!/usr/bin/env python3
"""VU1 micro program disassembler (for reading the programs the recompiler compiles).

    python3 tools/vu/vudis.py SLUS_218.42 <hash prefix> [...]     the programs whose FNV hash starts so
    python3 tools/vu/vudis.py SLUS_218.42 --list                    every program: start, end, hash
"""
import os, struct, sys
sys.path.insert(0, os.path.dirname(__file__))
import vurecomp

XYZW = 'xyzw'

def dst(d):
    return '.' + ''.join(XYZW[i] for i in range(4) if (d >> (3 - i)) & 1) if d else ''

def vf(n):
    return 'vf%02d' % n

def vi(n):
    return 'vi%02d' % n

def upper(hi):
    if hi & 0x7FF == 0x2FF and (hi >> 11) & 0x3FFF == 0:
        return 'nop'
    d = (hi >> 21) & 15
    ft, fs, fd = (hi >> 16) & 31, (hi >> 11) & 31, (hi >> 6) & 31
    op, bc = hi & 0x3F, hi & 3
    D = dst(d)
    if op < 0x3C:
        g = op >> 2
        if op < 0x1C:
            n = ['add', 'sub', 'madd', 'msub', 'max', 'mini', 'mul'][g] + XYZW[bc]
            return '%s%s %s, %s, %s%s' % (n, D, vf(fd), vf(fs), vf(ft), '.' + XYZW[bc] if False else '')
        names = {0x1C: ('mulq', 'q'), 0x1D: ('maxi', 'i'), 0x1E: ('muli', 'i'), 0x1F: ('minii', 'i'),
                 0x20: ('addq', 'q'), 0x21: ('maddq', 'q'), 0x22: ('addi', 'i'), 0x23: ('maddi', 'i'),
                 0x24: ('subq', 'q'), 0x25: ('msubq', 'q'), 0x26: ('subi', 'i'), 0x27: ('msubi', 'i'),
                 0x28: ('add', None), 0x29: ('madd', None), 0x2A: ('mul', None), 0x2B: ('max', None),
                 0x2C: ('sub', None), 0x2D: ('msub', None), 0x2E: ('opmsub', None), 0x2F: ('mini', None)}
        if op in names:
            n, s = names[op]
            if s:
                return '%s%s %s, %s, %s' % (n, D, vf(fd), vf(fs), s)
            return '%s%s %s, %s, %s' % (n, D, vf(fd), vf(fs), vf(ft))
        return 'upper?%02x' % op
    sp = (fd << 2) | bc
    if sp < 0x10:
        n = ['adda', 'suba', 'madda', 'msuba'][sp >> 2] + XYZW[bc]
        return '%s%s acc, %s, %s' % (n, D, vf(fs), vf(ft))
    if 0x10 <= sp <= 0x13:
        return 'itof%d%s %s, %s' % ([0, 4, 12, 15][bc], D, vf(ft), vf(fs))
    if 0x14 <= sp <= 0x17:
        return 'ftoi%d%s %s, %s' % ([0, 4, 12, 15][bc], D, vf(ft), vf(fs))
    if 0x18 <= sp <= 0x1B:
        return 'mula%s%s acc, %s, %s' % (XYZW[bc], D, vf(fs), vf(ft))
    names = {0x1C: 'mulaq acc, %s, q', 0x1D: 'abs %s', 0x1E: 'mulai acc, %s, i', 0x1F: 'clip %s',
             0x20: 'addaq acc, %s, q', 0x21: 'maddaq acc, %s, q', 0x22: 'addai acc, %s, i', 0x23: 'maddai acc, %s, i',
             0x24: 'subaq acc, %s, q', 0x25: 'msubaq acc, %s, q', 0x26: 'subai acc, %s, i', 0x27: 'msubai acc, %s, i',
             0x28: 'adda acc, %s, %s', 0x29: 'madda acc, %s, %s', 0x2A: 'mula acc, %s, %s', 0x2C: 'suba acc, %s, %s',
             0x2D: 'msuba acc, %s, %s', 0x2E: 'opmula acc, %s, %s', 0x2F: 'nop'}
    if sp in names:
        f = names[sp]
        if sp == 0x1D:
            return 'abs%s %s, %s' % (D, vf(ft), vf(fs))
        if sp == 0x1F:
            return 'clipw.xyz %s, %s' % (vf(fs), vf(ft))
        if sp == 0x2F:
            return 'nop'
        n, rest = f.split(' ', 1)
        cnt = rest.count('%s')
        return (n + D + ' ' + rest) % ((vf(fs), vf(ft))[:cnt])
    return 'upper-special?%02x' % sp

def lower(lo, pc):
    op = lo >> 25
    ft, fs, fd = (lo >> 16) & 31, (lo >> 11) & 31, (lo >> 6) & 31
    d = (lo >> 21) & 15
    D = dst(d)
    imm11 = ((lo & 0x7FF) ^ 0x400) - 0x400
    imm15 = (lo & 0x7FF) | ((lo >> 10) & 0x7800)
    imm24 = lo & 0xFFFFFF
    tgt = (pc + 1 + imm11) & 0x7FF
    if op == 0x00: return 'lq%s %s, %d(%s)' % (D, vf(ft), imm11, vi(fs))
    if op == 0x01: return 'sq%s %s, %d(%s)' % (D, vf(fs), imm11, vi(ft))
    if op == 0x04: return 'ilw%s %s, %d(%s)' % (D, vi(ft), imm11, vi(fs))
    if op == 0x05: return 'isw%s %s, %d(%s)' % (D, vi(ft), imm11, vi(fs))
    if op == 0x08: return 'iaddiu %s, %s, %d' % (vi(ft), vi(fs), imm15)
    if op == 0x09: return 'isubiu %s, %s, %d' % (vi(ft), vi(fs), imm15)
    if op == 0x10: return 'fceq vi01, 0x%06x' % imm24
    if op == 0x11: return 'fcset 0x%06x' % imm24
    if op == 0x12: return 'fcand vi01, 0x%06x' % imm24
    if op == 0x13: return 'fcor vi01, 0x%06x' % imm24
    if op == 0x14: return 'fseq %s, 0x%03x' % (vi(ft), imm15 & 0xFFF)
    if op == 0x15: return 'fsset 0x%03x' % (imm15 & 0xFFF)
    if op == 0x16: return 'fsand %s, 0x%03x' % (vi(ft), imm15 & 0xFFF)
    if op == 0x17: return 'fsor %s, 0x%03x' % (vi(ft), imm15 & 0xFFF)
    if op == 0x18: return 'fmeq %s, %s' % (vi(ft), vi(fs))
    if op == 0x1A: return 'fmand %s, %s' % (vi(ft), vi(fs))
    if op == 0x1B: return 'fmor %s, %s' % (vi(ft), vi(fs))
    if op == 0x1C: return 'fcget %s' % vi(ft)
    if op == 0x20: return 'b %d' % tgt
    if op == 0x21: return 'bal %s, %d' % (vi(ft), tgt)
    if op == 0x24: return 'jr %s' % vi(fs)
    if op == 0x25: return 'jalr %s, %s' % (vi(ft), vi(fs))
    if op == 0x28: return 'ibeq %s, %s, %d' % (vi(ft), vi(fs), tgt)
    if op == 0x29: return 'ibne %s, %s, %d' % (vi(ft), vi(fs), tgt)
    if op == 0x2C: return 'ibltz %s, %d' % (vi(fs), tgt)
    if op == 0x2D: return 'ibgtz %s, %d' % (vi(fs), tgt)
    if op == 0x2E: return 'iblez %s, %d' % (vi(fs), tgt)
    if op == 0x2F: return 'ibgez %s, %d' % (vi(fs), tgt)
    if op == 0x40:
        f = lo & 0x3F
        if f == 0x30: return 'iadd %s, %s, %s' % (vi(fd), vi(fs), vi(ft))
        if f == 0x31: return 'isub %s, %s, %s' % (vi(fd), vi(fs), vi(ft))
        if f == 0x32: return 'iaddi %s, %s, %d' % (vi(ft), vi(fs), ((fd ^ 16) - 16))
        if f == 0x34: return 'iand %s, %s, %s' % (vi(fd), vi(fs), vi(ft))
        if f == 0x35: return 'ior %s, %s, %s' % (vi(fd), vi(fs), vi(ft))
        if f >= 0x3C:
            sp = (fd << 2) | (lo & 3)
            fsf, ftf = XYZW[(lo >> 21) & 3], XYZW[(lo >> 23) & 3]
            t = {0x30: 'move%s %s, %s' % (D, vf(ft), vf(fs)), 0x31: 'mr32%s %s, %s' % (D, vf(ft), vf(fs)),
                 0x34: 'lqi%s %s, (%s++)' % (D, vf(ft), vi(fs)), 0x35: 'sqi%s %s, (%s++)' % (D, vf(fs), vi(ft)),
                 0x36: 'lqd%s %s, (--%s)' % (D, vf(ft), vi(fs)), 0x37: 'sqd%s %s, (--%s)' % (D, vf(fs), vi(ft)),
                 0x38: 'div q, %s.%s, %s.%s' % (vf(fs), fsf, vf(ft), ftf), 0x39: 'sqrt q, %s.%s' % (vf(ft), ftf),
                 0x3A: 'rsqrt q, %s.%s, %s.%s' % (vf(fs), fsf, vf(ft), ftf), 0x3B: 'waitq',
                 0x3C: 'mtir %s, %s.%s' % (vi(ft), vf(fs), fsf), 0x3D: 'mfir%s %s, %s' % (D, vf(ft), vi(fs)),
                 0x3E: 'ilwr%s %s, (%s)' % (D, vi(ft), vi(fs)), 0x3F: 'iswr%s %s, (%s)' % (D, vi(ft), vi(fs)),
                 0x40: 'rnext', 0x41: 'rget', 0x42: 'rinit', 0x43: 'rxor', 0x64: 'mfp%s %s, p' % (D, vf(ft)),
                 0x68: 'xtop %s' % vi(ft), 0x69: 'xitop %s' % vi(ft), 0x6C: 'xgkick %s' % vi(fs),
                 0x70: 'esadd p, %s' % vf(fs), 0x71: 'ersadd p, %s' % vf(fs), 0x72: 'eleng p, %s' % vf(fs),
                 0x73: 'erleng p, %s' % vf(fs), 0x74: 'eatanxy p, %s' % vf(fs), 0x75: 'eatanxz p, %s' % vf(fs),
                 0x76: 'esum p, %s' % vf(fs), 0x78: 'esqrt p, %s.%s' % (vf(fs), fsf), 0x79: 'ersqrt p, %s.%s' % (vf(fs), fsf),
                 0x7A: 'ercpr p, %s.%s' % (vf(fs), fsf), 0x7B: 'waitp', 0x7C: 'esin p, %s.%s' % (vf(fs), fsf),
                 0x7D: 'eatan p, %s.%s' % (vf(fs), fsf), 0x7E: 'eexp p, %s.%s' % (vf(fs), fsf)}
            if sp == 0x30 and lo == 0x8000033c:
                return 'nop'
            return t.get(sp, 'lower-special?%02x' % sp)
        return 'lower40?%02x' % f
    return 'lower?%02x' % op

def dis(words, start):
    out = []
    for k in range(len(words) // 2):
        lo, hi = words[2 * k], words[2 * k + 1]
        pc = start // 8 + k
        flags = ''.join(c for c, b in (('I', 31), ('E', 30), ('M', 29), ('D', 28), ('T', 27)) if (hi >> b) & 1)
        u = upper(hi)
        if hi & 0x80000000:
            l = 'loi %r' % struct.unpack('<f', struct.pack('<I', lo))[0]
        else:
            l = lower(lo, pc)
        out.append('%4d %-2s  %-36s %s' % (pc, flags, u, l))
    return out

def main():
    progs = vurecomp.programs_from_elf(sys.argv[1])
    if sys.argv[2] == '--list':
        for p in progs:
            print('%04x-%04x %016x %d instr' % (p['start'], p['end'], vurecomp.fnv64(p['words']), len(p['words']) // 2))
        return
    for pre in sys.argv[2:]:
        for p in progs:
            h = '%016x' % vurecomp.fnv64(p['words'])
            if h.startswith(pre):
                print('; program %04x-%04x hash %s' % (p['start'], p['end'], h))
                print('\n'.join(dis(p['words'], p['start'])))

if __name__ == '__main__':
    main()
