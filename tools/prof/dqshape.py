#!/usr/bin/env python3
import struct, sys, collections
buf = open(sys.argv[1], 'rb').read()
first = int(sys.argv[2]); want_pic = int(sys.argv[3]); maxr = int(sys.argv[4])
q = first; pic = 0; shown = 0
while q + 16 <= len(buf) and shown < maxr:
    op, n, ro, fl = struct.unpack_from('<IIII', buf, q)
    b = n * 4 if op == 1 else n * 16 if op == 2 else n
    d = q + 16
    q += 16 + ((b + 15) & ~15)
    if op == 3: pic += 1; continue
    if pic != want_pic: continue
    if op != 1: print('GIF %d qw' % n); shown += 1; continue
    w = struct.unpack_from('<%dI' % n, buf, d)
    i = 0; out = []; strips = 0; sv = 0
    def flush():
        global strips, sv
        if strips: out.append('[%d strips %d v]' % (strips, sv)); strips = 0; sv = 0
    while i < n:
        c = w[i]; cmd = (c >> 24) & 0x7F; num = (c >> 16) & 0xFF; imm = c & 0xFFFF; i += 1
        if cmd == 0: continue
        if cmd == 0x6C:
            cnt = num or 256
            if (imm >> 15) & 1 and i + 1 < n:
                nv = w[i + 1] & 0xFFFF; j = i + cnt * 4
                if cnt == 1 + 3 * nv and j < n and (w[j] >> 24) & 0x7F == 0x17:
                    strips += 1; sv += nv; i = j + 1; continue
            flush(); out.append('V4 %d@%03x%s' % (cnt, imm & 0x3ff, 'T' if (imm >> 15) & 1 else '')); i += cnt * 4; continue
        flush()
        if cmd >= 0x60: out.append('UNP%02x %d' % (cmd, num)); vn=(cmd>>2)&3; vl=cmd&3; cnt=num or 256; i += (cnt*(vn+1)*(32>>vl)+31)//32; continue
        if cmd in (0x50, 0x51): out.append('DIR %d' % (imm or 65536)); i += (imm or 65536) * 4; continue
        if cmd == 0x4A: out.append('MPG %d' % (num or 256)); i += (num or 256) * 2; continue
        if cmd == 0x20: i += 1
        elif cmd in (0x30, 0x31): i += 4
        out.append({0x01:'CYC',0x02:'OFS',0x03:'BASE',0x04:'ITOP',0x05:'MODE',0x10:'FLUSHE',0x11:'FLUSH',0x13:'FLUSHA',0x14:'MSCAL%x'%imm,0x15:'MSCALF',0x17:'MSCNT',0x20:'MASK',0x30:'ROW',0x31:'COL',0x06:'MARK',0x07:'MSKP',0x00:'NOP'}.get(cmd, 'c%02x' % cmd))
    flush()
    print('VIF %6d w ref %08x: %s' % (n, ro, ' '.join(out)[:400]))
    shown += 1
