#!/bin/bash
# armabsweep.sh BIN TAG name... (build 206): armbench.sh's cache model for each named feature off (IW_AB's names,
# gs_vu1.c GsVu1_Report), against the build as it is: which of the draw thread's options still pay, before a round
# on the Vita. Results: DQ/armab-TAG.txt. (build 212: the third mask's names too, N3; ABENV for every run)
set -u
BIN=$1; TAG=$2; shift 2
DQ=${DQ:-/tmp/claude-0/-home-claude/9fcb5845-3f1b-5fb8-95e7-b667b2903bb3/scratchpad/dq3}
N1=(gqpf vifpf tokens bake tail l2pf dtail l2seq picskip upld skinpf evb tailkb dasync dearly dshadow dmix dqpf dpoll pace dgap l2dd vsig upc rbrect rbfast dfrac dahead skinpar vbdmac adxm mixpf)
N3=(nvdir deven nvlean flip pkdual nvstill gscan refpf lrep lhint)
N2=(dmah gs0 gsalone gsswap hvaos vifpf2 rbgpu mdrop masync mdec meven mwait vifnext shstill vlazy vmpgpf gssig kinl vcall mip date3 hoist scull hvmerge qw1 hvco vdsrc dsend strip gsmall vfused native)
OUT=$DQ/armab-$TAG.txt
read -r -a EXTRA <<< "${ABENV:-}"   # (ABENV="X=1 Y=2": the replay's settings for every run, the base's too)
base=$(PASSES=1 bash /root/iwport/tools/prof/armbench.sh "$BIN" "$TAG-base" "${EXTRA[@]}" 2>/dev/null | grep "^a picture")
echo "base: $base" > "$OUT"
for nm in "$@"; do
  m1=0; m2=0; m3=0
  for k in "${!N1[@]}"; do [ "${N1[$k]}" = "$nm" ] && m1=$((1 << k)); done
  for k in "${!N2[@]}"; do [ "${N2[$k]}" = "$nm" ] && m2=$((1 << k)); done
  for k in "${!N3[@]}"; do [ "${N3[$k]}" = "$nm" ] && m3=$((1 << k)); done
  [ $m1 = 0 ] && [ $m2 = 0 ] && [ $m3 = 0 ] && { echo "$nm: unknown" >> "$OUT"; continue; }
  r=$(REF_GSH=$DQ/arm-$TAG-base.gsh PASSES=1 bash /root/iwport/tools/prof/armbench.sh "$BIN" "$TAG-$nm" IW_AB_MASK=$(printf %x $m1) IW_AB_MASK2=$(printf %x $m2) IW_AB_MASK3=$(printf %x $m3) "${EXTRA[@]}" 2>/dev/null | grep -E "^a picture|GS stream: .* from arm-")
  echo "$nm off: $(echo "$r" | tr '\n' ' ')" >> "$OUT"
done
cat "$OUT"
