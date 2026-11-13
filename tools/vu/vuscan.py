#!/usr/bin/env python3
"""Find VIF MPG blocks in the executable's data and histogram the VU micro instructions they use,
marking those runtime/gsref/gs_vu1.c does not implement."""
import struct, sys, collections

UP = {}
for i,n in enumerate(['ADD','SUB','MADD','MSUB','MAX','MINI','MUL']):
    for b in range(4): UP[i*4+b] = n+'xyzw'[b]
UP.update({0x1C:'MULq',0x1D:'MAXi',0x1E:'MULi',0x1F:'MINIi',0x20:'ADDq',0x21:'MADDq',0x22:'ADDi',0x23:'MADDi',
 0x24:'SUBq',0x25:'MSUBq',0x26:'SUBi',0x27:'MSUBi',0x28:'ADD',0x29:'MADD',0x2A:'MUL',0x2B:'MAX',0x2C:'SUB',
 0x2D:'MSUB',0x2E:'OPMSUB',0x2F:'MINI'})
US = {}
for i,n in enumerate(['ADDA','SUBA','MADDA','MSUBA']):
    for b in range(4): US[i*4+b] = n+'xyzw'[b]
US.update({0x10:'ITOF0',0x11:'ITOF4',0x12:'ITOF12',0x13:'ITOF15',0x14:'FTOI0',0x15:'FTOI4',0x16:'FTOI12',0x17:'FTOI15'})
for b in range(4): US[0x18+b]='MULA'+'xyzw'[b]
US.update({0x1C:'MULAq',0x1D:'ABS',0x1E:'MULAi',0x1F:'CLIP',0x20:'ADDAq',0x21:'MADDAq',0x22:'ADDAi',0x23:'MADDAi',
 0x24:'SUBAq',0x25:'MSUBAq',0x26:'SUBAi',0x27:'MSUBAi',0x28:'ADDA',0x29:'MADDA',0x2A:'MULA',0x2C:'SUBA',0x2D:'MSUBA',
 0x2E:'OPMULA',0x2F:'NOP'})
LO = {0x00:'LQ',0x01:'SQ',0x04:'ILW',0x05:'ISW',0x08:'IADDIU',0x09:'ISUBIU',0x10:'FCEQ',0x11:'FCSET',0x12:'FCAND',
 0x13:'FCOR',0x14:'FSEQ',0x15:'FSSET',0x16:'FSAND',0x17:'FSOR',0x18:'FMEQ',0x1A:'FMAND',0x1B:'FMOR',0x1C:'FCGET',
 0x20:'B',0x21:'BAL',0x24:'JR',0x25:'JALR',0x28:'IBEQ',0x29:'IBNE',0x2C:'IBLTZ',0x2D:'IBGTZ',0x2E:'IBLEZ',0x2F:'IBGEZ'}
L40 = {0x30:'IADD',0x31:'ISUB',0x32:'IADDI',0x34:'IAND',0x35:'IOR'}
LS = {0x30:'MOVE',0x31:'MR32',0x34:'LQI',0x35:'SQI',0x36:'LQD',0x37:'SQD',0x38:'DIV',0x39:'SQRT',0x3A:'RSQRT',
 0x3B:'WAITQ',0x3C:'MTIR',0x3D:'MFIR',0x3E:'ILWR',0x3F:'ISWR',0x40:'RNEXT',0x41:'RGET',0x42:'RINIT',0x43:'RXOR',
 0x64:'MFP',0x68:'XTOP',0x69:'XITOP',0x6C:'XGKICK',0x70:'ESADD',0x71:'ERSADD',0x72:'ELENG',0x73:'ERLENG',
 0x74:'EATANxy',0x75:'EATANxz',0x76:'ESUM',0x78:'ESQRT',0x79:'ERSQRT',0x7A:'ERCPR',0x7B:'WAITP',0x7C:'ESIN',
 0x7D:'EATAN',0x7E:'EEXP'}
# implemented in gs_vu1.c
IMPL = set(UP.values()) | (set(US.values()) - {'MSUBAq','MSUBAi'}) | set(L40.values()) | \
  {'LQ','SQ','ILW','ISW','IADDIU','ISUBIU','FCEQ','FCSET','FCAND','FCOR','FCGET','B','BAL','JR','JALR','IBEQ','IBNE',
   'IBLTZ','IBGTZ','IBLEZ','IBGEZ','MOVE','MR32','LQI','SQI','LQD','SQD','DIV','SQRT','RSQRT','WAITQ','MTIR','MFIR',
   'ILWR','ISWR','MFP','XTOP','XITOP','XGKICK','WAITP','LOI','MSUBAq','MSUBAi','FMEQ','FMAND','FMOR','FSEQ','FSSET','FSAND','FSOR'}

def dec(lo, hi):
    op = hi & 0x3F
    if op < 0x3C: u = UP.get(op, 'U?%02x'%op)
    else: u = US.get((((hi>>6)&31)<<2)|(hi&3), 'US?%02x'%((((hi>>6)&31)<<2)|(hi&3)))
    flags = ''
    if hi & 0x80000000: return u, 'LOI', flags
    lop = lo >> 25
    if lop == 0x40:
        f = lo & 0x3F
        if f < 0x3C: l = L40.get(f, 'L?%02x'%f)
        else:
            sp = (((lo>>6)&31)<<2)|(lo&3)
            l = LS.get(sp, 'LS?%02x'%sp)
    else: l = LO.get(lop, 'LO?%02x'%lop)
    return u, l, flags

def elf_segments(b):
    phoff, = struct.unpack_from('<I', b, 28); phnum, = struct.unpack_from('<H', b, 44)
    segs = []
    for i in range(phnum):
        t,off,va,pa,fs,ms = struct.unpack_from('<6I', b, phoff+i*32)
        if t == 1: segs.append((va, b[off:off+fs]))
    return segs

def find_mpg(segs):
    out = []
    for va, data in segs:
        n = len(data)//4
        w = struct.unpack_from('<%dI'%n, data)
        for i in range(n):
            c = w[i]
            if (c >> 24) & 0x7F != 0x4A: continue
            num = (c >> 16) & 0xFF or 256
            addr = c & 0xFFFF
            if addr > 0x7FF or (i & 1) == 0: continue   # MPG data must start on an even word (64-bit aligned)
            words = w[i+1:i+1+num*2]
            if len(words) < num*2: continue
            # plausibility: most uppers decode to known ops
            ok = sum(1 for k in range(num) if not dec(words[2*k], words[2*k+1])[0].startswith('U')) 
            if ok < num * 0.95: continue
            if va + i*4 < 0x382700: continue        # inside the EE code: a coincidence
            out.append((va + i*4, num, addr, words))
    return out

if __name__ == '__main__':
    b = open(sys.argv[1],'rb').read()
    blocks = find_mpg(elf_segments(b))
    hist = collections.Counter(); where = collections.defaultdict(set)
    for va, num, addr, words in blocks:
        for k in range(num):
            u, l, _ = dec(words[2*k], words[2*k+1])
            hist[u] += 1; hist[l] += 1
            where[u].add(va); where[l].add(va)
    print(len(blocks), 'MPG blocks,', sum(n for _,n,_,_ in blocks), 'instructions')
    for name, n in sorted(hist.items(), key=lambda x: -x[1]):
        mark = '' if name in IMPL else '   <-- MISSING (%d blocks)' % len(where[name])
        print('%-10s %6d%s' % (name, n, mark))
