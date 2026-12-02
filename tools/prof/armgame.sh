#!/bin/bash
# armgame.sh BIN TAG FROM:N WHICH [env...] (build 206): the whole game, the ARM build (make armrep), under qemu-arm
# into a fight (the r195c sequence, the PC's IW_GPU_NULL=1) with QEMU's iwcache plugin (lazy: nothing instrumented
# before the first measured step) counting the game's thread over the fight's steps FROM..FROM+N-1 (IW_ARMGATE; WHICH
# 1 drawn, 0 undrawn, 2 both; IW_DEC_MIN_GAP=1: drawn and undrawn by turns). Instructions and misses by function.
set -u
BIN=$1; TAG=$2; RANGE=$3; WHICH=$4; shift 4
D=${OUTDIR:-/tmp/claude-0/-home-claude/9fcb5845-3f1b-5fb8-95e7-b667b2903bb3/scratchpad/armgame}
DATA=${IW_DATA_DIR:-/tmp/claude-0/-home-claude/9fcb5845-3f1b-5fb8-95e7-b667b2903bb3/scratchpad/hp1}
QEMU=${QEMU:-/root/src-ext/qemu-8.2.2/build/qemu-arm}
PLUG=${PLUG:-/root/iwport/tools/prof/qemu/libiwcache.so}
NM=/root/llvm21/LLVM-21.1.8-Linux-X64/bin/llvm-nm
mkdir -p "$D"; cd "$D" || exit 1
mapfile -t E < /root/emu/results/v197fight-1/env.txt
ON=$($NM "$BIN" | awk '$3 == "armrep_on" {print "0x" $1}'); OFF=$($NM "$BIN" | awk '$3 == "armrep_off" {print "0x" $1}')
# (LEAF="sym ...", build 209: as armbench.sh's, those functions counted for their callers too: leaf-TAG.txt, by-caller-TAG.txt)
LF=""
if [ -n "${LEAF:-}" ]; then
  for s in $LEAF; do
    r=$($NM -S "$BIN" | awk -v s="$s" '$4 == s {print $1, $2; exit}')
    [ -n "$r" ] && read la ls <<< "$r" && LF="$LF,leaf=0x$la-0x$(printf %x $((0x$la + 0x$ls)))"
  done
  r=$(readelf -SW "$BIN" | awk '$2 == ".iplt" {print $4, $6}')
  [ -n "$r" ] && read la ls <<< "$r" && LF="$LF,leaf=0x$la-0x$(printf %x $((0x$la + 0x$ls)))"
  LF="$LF,leafout=$D/leaf-$TAG.txt"
fi
: > "$DATA/log.txt"
env "${E[@]}" BT3_GS=gpu IW_DATA=$DATA IW_GPU_NULL=1 IW_DMA_COPY=2 IW_DEC_MIN_GAP=1 IW_ARMGATE=$RANGE IW_ARMGATE_WHICH=$WHICH "$@" \
  timeout ${SECS:-5400} "$QEMU" \
  -plugin "$PLUG,lazy=1,on=$ON,off=$OFF,icachesize=32768,iassoc=4,iblksize=32,dcachesize=32768,dassoc=4,dblksize=32,l2=on,l2cachesize=2097152,l2assoc=16,l2blksize=32,evict=lru,cores=1,limit=1${ADDRS:+,addrs=$D/addrs-$TAG.txt}${TLB:+,tlb=on}$LF" \
  -d plugin -D "$D/cache-$TAG.log" "$BIN" > "$D/run-$TAG.out" 2>&1
cp "$DATA/log.txt" "$D/log-$TAG.txt"
N=$(grep -a "armgate: measured" "$D/log-$TAG.txt" | sed -E 's/.*measured ([0-9]+) drawn and ([0-9]+) undrawn.*/\1 \2/')
echo "$TAG: $(grep -a 'armgate: measured' "$D/log-$TAG.txt")"
python3 - "$D/cache-$TAG.log" $N "$WHICH" <<'PY'
import sys, re, glob
t = open(sys.argv[1]).read(); nd, nu, which = int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
n = nd if which == 1 else nu if which == 0 else nd + nu
names = {}
for f in glob.glob('/root/iwport/gen-usa/code_*.c'):
    for m in re.finditer(r'/\* (\S+)\s+([0-9a-f]{8})-[0-9a-f]{8} \*/\nvoid F_([0-9a-f]{8})\(', open(f).read()):
        names['F_' + m.group(3)] = m.group(1)
m = re.search(r"iwcache totals: instructions (\d+), L1D misses (\d+), L1I misses (\d+), L2 misses (\d+)", t)
I, d, i, l2 = map(int, m.groups())
est = I + 20 * (d + i - l2) + 120 * l2
print(f"a step: {I/n/1e6:.2f} M instructions, L1D misses {d/n/1e3:.1f} k, L1I misses {i/n/1e3:.1f} k, L2 misses {l2/n/1e3:.1f} k; model {est/n/1e6:.2f} M cycles = {est/n/444e3:.1f} ms at 444 MHz")
import os
W = float(os.environ.get('TLBW', '80'))   # (build 225, TLB=1: a page-table walk's cycles)
mt = re.search(r"iwcache TLB: data walks (\d+), instruction walks (\d+), main TLB hits data (\d+), instruction (\d+)", t)
if mt:
    dw, iw, dm, im = map(int, mt.groups())
    print(f"TLB: walks data {dw/n/1e3:.1f} k, instruction {iw/n/1e3:.1f} k a step (main TLB hits {dm/n/1e3:.1f} k / {im/n/1e3:.1f} k); "
          f"with {W:.0f} cycles a walk: model {(est + W*(dw+iw))/n/444e3:.1f} ms")
sec = t[t.index("by function"):].splitlines()[1:]
for line in sec[:60]:
    p = line.split()
    if len(p) < 5 or not p[0].isdigit(): continue
    e, dd, ii, ll = map(int, p[:4]); sym = p[4]
    uc = tw = 0
    if len(p) >= 6 and p[4].isdigit():   # (build 208: the uncached cycles' column before the name)
        uc, sym = int(p[4]), p[5]
    if len(p) >= 7 and p[5].endswith('w') and p[5][:-1].isdigit():   # (build 225, TLB=1: the walks' column)
        tw, sym = int(p[5][:-1]), p[6]
    c = e + 20 * (dd + ii - ll) + 120 * ll + uc + W * tw
    print(f"{c/n/444e3:7.3f} ms {e/n/1e3:9.1f} k instr {dd/n/1e3:6.2f} k L1D {ii/n/1e3:6.2f} k L1I {ll/n/1e3:6.2f} k L2 {tw/n/1e3:6.2f} k walks  {sym} {names.get(sym.split('.')[0], '')}")
PY
# (ADDRS=1, a build with -g: by source line, tools/prof/armlines.py)
[ -n "${ADDRS:-}" ] && python3 /root/iwport/tools/prof/armlines.py "$BIN" "$D/addrs-$TAG.txt" 50 > "$D/lines-$TAG.txt"
[ -n "${LEAF:-}" ] && python3 /root/iwport/tools/prof/armlines.py "$BIN" "$D/leaf-$TAG.txt" 40 > "$D/by-caller-$TAG.txt"
