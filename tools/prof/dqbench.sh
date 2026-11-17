#!/bin/bash
# dqbench.sh DIR [BIN] [env...] (build 197): the draw thread's recorded work (DIR/fight.dq, IW_DQREC) replayed by the
# PC build: the time a picture (5 passes), the GS stream's hash against the recording's (DIR/rec.gsh, the
# recording's run with IW_GSHASH), and callgrind's instruction count (2 passes, the draw thread's work alone,
# --toggle-collect=dqplay_pic) with its top functions. Results in DIR/bench-<tag>.txt (TAG=..., default "run").
# Record first (a fight, its 2400th picture on, 60 pictures):
#   IW_PAD_SEQ="$(cat fight_seq.txt)" IW_MC=mct BT3_GS=gpu IW_DATA=... IW_DMA_COPY=2 IW_VU_WORKER=0 IW_GQ_KB=256 \
#   IW_GPU_NULL=1 IW_DQREC=DIR/fight.dq:2400:60 IW_GSHASH=DIR/rec.gsh build/host-clang/iw
set -u
D=$1; BIN=${2:-/root/iwport/build/host-clang/iw}; shift; [ $# -gt 0 ] && shift
TAG=${TAG:-run}
DATA=${IW_DATA_DIR:-/tmp/claude-0/-home-claude/9fcb5845-3f1b-5fb8-95e7-b667b2903bb3/scratchpad/hp1}
OUT=$D/bench-$TAG.txt
E="BT3_GS=gpu IW_DATA=$DATA IW_VU_WORKER=0 IW_GQ_KB=256 IW_GPU_NULL=1 $*"
cd "$D" || exit 1
: > "$DATA/log.txt"
env $E IW_DQPLAY=$D/fight.dq:5 IW_GSHASH=$D/play-$TAG.gsh timeout 600 "$BIN" > play-$TAG.out 2>&1
grep -a "dqplay: pass" "$DATA/log.txt" > "$OUT"
F=$(grep -a "dqrec: recording" "$D/run.out" | sed 's/.*frame \([0-9]*\).*/\1/')
N=$(grep -a "dqplay: .*pictures" "$DATA/log.txt" | sed 's/.*: \([0-9]*\) pictures.*/\1/')
sed -n "$((F + 1)),$((F + N))p" "$D/rec.gsh" | awk '{print $2, $3}' > "$D/.rec.txt"
for p in 1 2 3 4; do
  bad=$(sed -n "$((p * N + 1)),$((p * N + N))p" "$D/play-$TAG.gsh" | awk '{print $2, $3}' | diff - "$D/.rec.txt" | grep -c "^>")
  echo "hash pass $p: $bad of $N pictures differ from the recording" >> "$OUT"
done
env $E IW_DQPLAY=$D/fight.dq:2 timeout 1200 valgrind --tool=callgrind --toggle-collect=dqplay_pic --cache-sim=yes \
  --I1=32768,4,32 --D1=32768,4,32 --LL=2097152,8,32 --callgrind-out-file=$D/cg-$TAG.out "$BIN" > cg-$TAG.log 2>&1
callgrind_annotate --inclusive=no --show=Ir,D1mr,DLmr,DLmw $D/cg-$TAG.out 2>/dev/null | sed -n '20,50p' | \
  sed -E 's#/root/iwport/##; s#\[/root/iwport/build/[^]]*\]##; s#\./string/\.\./sysdeps/x86_64/multiarch/##' | cut -c1-170 >> "$OUT"
cat "$OUT"
