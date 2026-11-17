import struct, sys
f = open(sys.argv[1], 'rb').read()
vusz = struct.unpack_from('<I', f, 8)[0]
pos = 16 + 32 + 4 + 4 + 0x100 + vusz
start = int(sys.argv[2]); count = int(sys.argv[3])
k = 0; need = 0; direct = 0; out = []
while pos + 16 <= len(f) and len(out) < start + count:
    op, n, ramoff, flags = struct.unpack_from('<IIII', f, pos); pos += 16
    nbytes = n*4 if op == 1 else n*16 if op == 2 else n
    data = f[pos:pos+nbytes]; pos += (nbytes + 15) & ~15
    if op == 3: out.append('FRAME'); continue
    if op != 1: out.append('GIF %d' % n); continue
    out.append('-- run %d words ram %08x' % (n, ramoff))
    w = struct.unpack_from('<%dI' % n, data); i = 0
    while i < n:
        if direct: k2 = min(direct, (n-i)//4); i += k2*4; direct -= k2; continue
        if need: k2 = min(need, n-i); i += k2; need -= k2; continue
        c = w[i]; i += 1
        cmd = (c >> 24) & 0x7f; num = (c >> 16) & 0xff; imm = c & 0xffff
        if c == 0: 
            if out and out[-1].startswith('NOP'): out[-1] = 'NOP x%d' % (int(out[-1][5:] or 1) + 1)
            else: out.append('NOP x1')
            continue
        s = '%02x num %3d imm %04x' % (cmd, num, imm)
        if cmd in (0x50, 0x51): direct = imm or 65536; s += ' DIRECT'
        elif cmd == 0x20: need = 1
        elif cmd in (0x30, 0x31): need = 4
        elif cmd == 0x4a: need = (num or 256) * 2; s += ' MPG'
        elif cmd >= 0x60:
            vn = ((cmd >> 2) & 3) + 1; vl = cmd & 3; nn = num or 256
            need = (nn * vn * (32 >> vl) // 8 + 3) // 4
            if cmd == 0x6c and imm & 0x8000 == 0x8000: s += ' (hdr n=%d)' % (w[i+1] & 0xffff) if i + 1 < n else ''
        elif cmd == 0x17: s += ' MSCNT'
        elif cmd == 0x14: s += ' MSCAL'
        elif cmd == 0x01: s += ' STCYCL'
        out.append(s)
for line in out[start:start+count]: print(line)
