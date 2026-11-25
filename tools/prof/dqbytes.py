import struct, sys, collections
buf = open(sys.argv[1], 'rb').read(); q = int(sys.argv[2])
B = collections.Counter(); pics = 0
while q + 16 <= len(buf):
    op, n, ro, fl = struct.unpack_from('<IIII', buf, q)
    b = n * 4 if op == 1 else n * 16 if op == 2 else n
    d = q + 16; q += 16 + ((b + 15) & ~15)
    if op == 3: pics += 1; continue
    if op != 1: B['gif'] += b; continue
    src = 'ref' if ro != 0xFFFFFFFF else 'copy'
    reg = '' if ro == 0xFFFFFFFF else ('stage' if 0xe00000 <= ro < 0xf00000 else 'chr' if 0x1800000 <= ro < 0x2000000 else 'pk' if 0x7af980 <= ro < 0x8af980 else 'other')
    w = struct.unpack_from('<%dI' % n, buf, d); i = 0
    while i < n:
        c = w[i]; cmd = (c >> 24) & 0x7F; num = (c >> 16) & 0xFF; imm = c & 0xFFFF; i += 1
        key = src + ':' + reg
        if cmd == 0: B[key + ' nop'] += 4; continue
        if cmd == 0x6C:
            cnt = num or 256; k = 'v4 tops' if (imm >> 15) & 1 else 'v4 fixed'
            ww = min(cnt * 4, n - i); B[key + ' ' + k] += ww * 4; i += ww; continue
        if cmd >= 0x60:
            vn=(cmd>>2)&3; vl=cmd&3; cnt=num or 256; ww=(cnt*(vn+1)*(32>>vl)+31)//32; B[key+' unpack other'] += ww*4; i += ww; continue
        if cmd in (0x50, 0x51):
            ww = min((imm or 65536) * 4, n - i); B[key + ' direct'] += ww * 4; i += ww; continue
        if cmd == 0x4A: B[key + ' mpg'] += (num or 256) * 8; i += (num or 256) * 2; continue
        B[key + ' codes'] += 4
        if cmd == 0x20: i += 1
        elif cmd in (0x30, 0x31): i += 4
tot = sum(B.values())
for k, v in sorted(B.items(), key=lambda x: -x[1]): print('%-28s %8.1f KB a picture' % (k, v / pics / 1024))
print('total %.1f KB a picture' % (tot / pics / 1024))
