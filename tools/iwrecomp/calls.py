import struct, csv, sys, bisect
from r5900 import decode
data=open('/root/iwport/SLES_553.47','rb').read()
def word(a): return struct.unpack_from('<I',data,a-0x100000+0x80)[0]
rows=list(csv.DictReader(open('/root/iwport/iw_funcs_full.csv')))
F={int(r['Start'],16):(int(r['End'],16),r['Name']) for r in rows}
names={}
for line in open('/root/iwport/analyzer.toml'):
    import re
    for n,a in re.findall(r'"([A-Za-z_0-9]+)@0x([0-9A-Fa-f]+)"', line): names[int(a,16)]=n
def nm(a): return names.get(a) or (F[a][1] if a in F else hex(a))
def calls(a, depth, maxd, seen):
    if a not in F or a in seen: return
    seen.add(a)
    e,n=F[a]
    for pc in range(a,e,4):
        i=decode(word(pc),pc)
        if i.kind=='call':
            print('  '*depth + '%08x -> %08x %s'%(pc, i.target, nm(i.target)))
            if depth<maxd and i.target not in names: calls(i.target, depth+1, maxd, seen)
        elif i.kind=='syscall':
            # v1 value
            v=None
            for p in range(pc-8,pc+8,4):
                j=decode(word(p),p)
                if j.op=='addiu' and j.rt==3 and j.rs==0: v=j.imm
            print('  '*depth + '%08x syscall %s'%(pc, v))
calls(int(sys.argv[1],16), 0, int(sys.argv[2]), set())
