import struct, sys
from r5900 import decode, REG
import os
data=open(os.environ.get('IW_ELF','/root/iwport/SLUS_218.42'),'rb').read()
def word(a): return struct.unpack_from('<I',data,a-0x100000+0x80)[0]
def fmt(i):
    o=i.op; R=REG
    if i.kind in('load','store'): return '%s %s, %d(%s)'%(o, ('f%d'%i.rt if o in('lwc1','swc1') else ('vf%d'%i.rt if o in ('lqc2','sqc2') else R[i.rt])), i.imm, R[i.rs])
    if o in('lui',): return '%s %s, 0x%x'%(o,R[i.rt],i.uimm)
    if o in('addiu','daddiu','slti','sltiu','addi'): return '%s %s, %s, %d'%(o,R[i.rt],R[i.rs],i.imm)
    if o in('andi','ori','xori'): return '%s %s, %s, 0x%x'%(o,R[i.rt],R[i.rs],i.uimm)
    if i.kind=='branch': return '%s %s, %s, %08x'%(o,R[i.rs],R[i.rt],i.branch_target)
    if i.kind in('jump','call'): return '%s %08x'%(o,i.target)
    if o in('sll','srl','sra','dsll','dsrl','dsra','dsll32','dsrl32','dsra32'): return '%s %s, %s, %d'%(o,R[i.rd],R[i.rt],i.sa)
    if i.kind in ('alu','mmi','jr','jalr'): return '%s %s, %s, %s'%(o,R[i.rd],R[i.rs],R[i.rt])
    if i.kind=='fpu': return '%s fd%d fs%d ft%d rt=%s'%(o,i.fd,i.fs,i.ft,R[i.rt])
    return o
if __name__=='__main__':
    a=int(sys.argv[1],16); n=int(sys.argv[2])
    for pc in range(a,a+4*n,4):
        i=decode(word(pc),pc); print('%08x: %08x  %s'%(pc,i.word,fmt(i)))
