#!/bin/bash
# armbench.sh BIN TAG [env...] (build 206): the draw thread's recorded fight (fight.dq, IW_DQREC) replayed by an ARM
# Linux build of the port (make armrep: the Vita's compiler, options and profile) under qemu-arm: first plain, its GS
# stream hashed against the recording's (the ARM code does what the game did), then under QEMU's cache plugin with a
# Cortex-A9's caches (32 KB L1 I and D, 4-way, 32-byte lines; the Vita's 2 MB L2, 16-way), counting only inside each
# picture's replay (armrep_on / armrep_off): instructions and misses a picture, by function. A model, not the Vita's
# clock: for comparing builds and options before a round on the Vita.
#   DQ=dir with fight.dq and rec.gsh (default scratchpad dq3); PASSES (2); QEMU (the plugin-enabled qemu-arm)
set -u
BIN=$1; TAG=$2; shift 2
DQ=${DQ:-/tmp/claude-0/-home-claude/9fcb5845-3f1b-5fb8-95e7-b667b2903bb3/scratchpad/dq3}
DATA=${IW_DATA_DIR:-/tmp/claude-0/-home-claude/9fcb5845-3f1b-5fb8-95e7-b667b2903bb3/scratchpad/hp1}
QEMU=${QEMU:-/root/src-ext/qemu-8.2.2/build/qemu-arm}
PLUG=${PLUG:-/root/iwport/tools/prof/qemu/libiwcache.so}
NM=/root/llvm21/LLVM-21.1.8-Linux-X64/bin/llvm-nm
PASSES=${PASSES:-2}
OUT=$DQ/arm-$TAG.txt
E="BT3_GS=gpu IW_DATA=$DATA IW_VU_WORKER=0 IW_GQ_KB=256 IW_GPU_NULL=1 IW_ARMREP_FROM=${FROM:-0} $*"   # (FROM=p, build 217: passes p on counted)
cd "$DQ" || exit 1
: > "$DATA/log.txt"
env $E IW_DQPLAY=$DQ/fight.dq:2 IW_GSHASH=$DQ/arm-$TAG.gsh timeout 900 "$QEMU" "$BIN" > arm-$TAG.out 2>&1
grep -a "dqplay: pass" "$DATA/log.txt" | sed 's/^/qemu (no cache model) /' > "$OUT"
F=$(grep -a "dqrec: recording" "$DQ/run.out" | sed 's/.*frame \([0-9]*\).*/\1/')
N=$(grep -a "dqplay: .*pictures" "$DATA/log.txt" | sed 's/.*: \([0-9]*\) pictures.*/\1/')
sed -n "$((F + 1)),$((F + N))p" "$DQ/rec.gsh" | awk '{print $2, $3}' > "$DQ/.rec.txt"
bad=$(sed -n "$((N + 1)),$((N + N))p" "$DQ/arm-$TAG.gsh" | awk '{print $2, $3}' | diff - "$DQ/.rec.txt" | grep -c "^>")
echo "GS stream: $bad of $N pictures differ from the recording (pass 2; the PC's floats are not the ARM's)" >> "$OUT"
if [ -n "${REF_GSH:-}" ]; then   # (another ARM run's hashes: what this one changes)
  bad2=$(diff <(sed -n "$((N + 1)),$((N + N))p" "$DQ/arm-$TAG.gsh" | awk '{print $2, $3}') <(sed -n "$((N + 1)),$((N + N))p" "$REF_GSH" | awk '{print $2, $3}') | grep -c "^>")
  echo "GS stream: $bad2 of $N pictures differ from $(basename $REF_GSH) (pass 2)" >> "$OUT"
fi
ON=$($NM "$BIN" | awk '$3 == "armrep_on" {print "0x" $1}'); OFF=$($NM "$BIN" | awk '$3 == "armrep_off" {print "0x" $1}')
# (LEAF="sym ...", build 208: those functions' costs counted for their call sites too, leaf-TAG.txt and, through
# armlines.py, by-caller-TAG.txt: memcpy's callers, say; the symbols' sizes from the binary)
LF=""
if [ -n "${LEAF:-}" ]; then
  for s in $LEAF; do
    r=$($NM -S "$BIN" | awk -v s="$s" '$4 == s {print $1, $2; exit}')
    [ -n "$r" ] && read la ls <<< "$r" && LF="$LF,leaf=0x$la-0x$(printf %x $((0x$la + 0x$ls)))"
  done
  # (the static C library's memcpy / memset are called through the .iplt stubs (IFUNCs): those count as the leaf too,
  # so the caller is the BL before them)
  r=$(readelf -SW "$BIN" | awk '$2 == ".iplt" {print $4, $6}')
  [ -n "$r" ] && read la ls <<< "$r" && LF="$LF,leaf=0x$la-0x$(printf %x $((0x$la + 0x$ls)))"
  LF="$LF,leafout=$DQ/leaf-$TAG.txt"
fi
# (UNC=1, build 208: the GPU's arena and raw ring at IW_ARENA_AT (60000000, 32 MB) and taken by the plugin as the Vita's
# uncached memory: what the threads write there is not counted as cache traffic but as the write buffer's)
if [ -n "${UNC:-}" ]; then
  E="$E IW_ARENA_AT=60000000"
  LF="$LF,uncached=0x60000000-0x62000000"
fi
# (GS=1, build 207: the GS thread's work instead, each entry of the replay's GS stream; IW_DQPLAY_GS=1 then)
if [ -n "${GS:-}" ]; then
  ON=$($NM "$BIN" | awk '$3 == "armrep_gs_on" {print "0x" $1}'); OFF=$($NM "$BIN" | awk '$3 == "armrep_gs_off" {print "0x" $1}')
  E="$E IW_DQPLAY_GS=1"
fi
: > "$DATA/log.txt"
env $E IW_DQPLAY=$DQ/fight.dq:$PASSES timeout 3600 "$QEMU" \
  -plugin "$PLUG,on=$ON,off=$OFF,icachesize=32768,iassoc=4,iblksize=32,dcachesize=32768,dassoc=4,dblksize=32,l2=on,l2cachesize=2097152,l2assoc=16,l2blksize=32,evict=${EVICT:-lru},cores=1,limit=1${ADDRS:+,addrs=$DQ/addrs-$TAG.txt}${TLB:+,tlb=on}$LF" \
  -d plugin -D "$DQ/armcache-$TAG.log" "$BIN" > /dev/null 2>&1
python3 - "$DQ/armcache-$TAG.log" "$((N * (PASSES - ${FROM:-0})))" >> "$OUT" <<'PY'
import sys, re
t = open(sys.argv[1]).read(); n = int(sys.argv[2])
m = re.search(r"iwcache totals: instructions (\d+), L1D misses (\d+), L1I misses (\d+), L2 misses (\d+)(?:, uncached cycles (\d+))?", t)
I, d, i, l2 = map(int, m.groups()[:4])
uc = int(m.group(5) or 0)
est = I + 20 * (d + i - l2) + 120 * l2 + uc   # (cycles, roughly: an L2 hit ~20, main memory ~120 at 444 MHz; uncached as the plugin has them)
print(f"a picture: {I/n/1e6:.2f} M instructions, L1D misses {d/n/1e3:.1f} k, L1I misses {i/n/1e3:.1f} k, L2 misses {l2/n/1e3:.1f} k; "
      f"uncached {uc/n/1e6:.2f} M cycles; model {est/n/1e6:.2f} M cycles = {est/n/444e3:.1f} ms at 444 MHz")
import os
W = float(os.environ.get('TLBW', '80'))   # (build 225, TLB=1: a page-table walk's cycles)
mt = re.search(r"iwcache TLB: data walks (\d+), instruction walks (\d+), main TLB hits data (\d+), instruction (\d+)", t)
if mt:
    dw, iw, dm, im = map(int, mt.groups())
    print(f"TLB: walks data {dw/n/1e3:.1f} k, instruction {iw/n/1e3:.1f} k a picture (main TLB hits {dm/n/1e3:.1f} k / {im/n/1e3:.1f} k); "
          f"with {W:.0f} cycles a walk: model {(est + W*(dw+iw))/n/444e3:.1f} ms")
sec = t[t.index("by function"):]
print("\n".join(sec.splitlines()[:41]))
PY
# (ADDRS=1, a build with -g: by source line, tools/prof/armlines.py)
[ -n "${ADDRS:-}" ] && python3 /root/iwport/tools/prof/armlines.py "$BIN" "$DQ/addrs-$TAG.txt" 40 > "$DQ/lines-$TAG.txt"
[ -n "${LEAF:-}" ] && python3 /root/iwport/tools/prof/armlines.py "$BIN" "$DQ/leaf-$TAG.txt" 40 > "$DQ/by-caller-$TAG.txt"
cat "$OUT"
