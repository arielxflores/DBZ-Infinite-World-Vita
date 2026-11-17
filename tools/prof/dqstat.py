import struct, sys, collections
f = open(sys.argv[1], 'rb').read()
SNAP = 8 + 4 + 4 + 4*5 + 4 + 8 + 4 + 4 + 0x100   # DqSnap (approx; recomputed below)
# find vusz to locate the first record
vusz = struct.unpack_from('<I', f, 8)[0]
# DqSnap layout: magic8, vusz u32, gs_frames u32, gscan {5 u32 + pad? + u64}, draw_fbp u32, pic_end int, disp[32] u64
# gscan: left,nreg,flg,reg,total (5 u32 =20) then u64 regs aligned to 8 -> offset 24 from struct start; struct size 32
off_gscan = 16
snap_size = 16 + 32 + 4 + 4 + 0x100
pos = snap_size + vusz
cmds = collections.Counter(); direct_sz = collections.Counter(); runs = 0; pics = 0
unpack_n = collections.Counter(); nops = 0; words = 0
need = 0; direct = 0
while pos + 16 <= len(f):
    op, n, ramoff, flags = struct.unpack_from('<IIII', f, pos); pos += 16
    nbytes = n*4 if op == 1 else n*16 if op == 2 else n
    data = f[pos:pos+nbytes]; pos += (nbytes + 15) & ~15
    if op == 3: pics += 1; continue
    if op != 1: continue
    runs += 1
    w = struct.unpack_from('<%dI' % n, data)
    i = 0
    while i < n:
        if direct:
            k = min(direct, (n - i)//4); i += k*4; direct -= k; continue
        if need:
            k = min(need, n - i); i += k; need -= k; continue
        c = w[i]; i += 1; words += 1
        cmd = (c >> 24) & 0x7f; num = (c >> 16) & 0xff; imm = c & 0xffff
        if c == 0: nops += 1; continue
        cmds[cmd] += 1
        if cmd in (0x50, 0x51):
            direct = imm if imm else 65536; direct_sz[min(direct, 64)] += 1
        elif cmd == 0x20: need = 1
        elif cmd in (0x30, 0x31): need = 4
        elif cmd == 0x4a: need = (num if num else 256) * 2
        elif cmd >= 0x60:
            vn = ((cmd >> 2) & 3) + 1; vl = cmd & 3; size = {0:32,1:16,2:8,3:16}[vl]
            nn = num if num else 256
            need = (nn * vn * (32 >> vl) // 8 + 3) // 4 if vl != 3 else nn
            unpack_n[cmd] += 1
print("pictures", pics, "VIF runs", runs, "per picture", runs/pics)
print("NOP words per picture", nops/pics)
for c, k in sorted(cmds.items(), key=lambda x: -x[1]):
    print("cmd %02x: %.0f per picture" % (c, k/pics))
print("DIRECT sizes (qw, capped 64):", sorted(direct_sz.items())[:20])
