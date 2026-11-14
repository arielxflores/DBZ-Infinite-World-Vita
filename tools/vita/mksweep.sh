#!/bin/bash
# mksweep.sh OUT [--host]: the build-191 sweep set (current variants, the four experiments, the blits)
# (EXP: where tools/vita/sweep_exp.py wrote the experiments)
OUT=$1; H=${2:-}
G="python3 /root/iwport/tools/vita/gxpsweep.py gen"
KEYS=000,009,010,019,020,041,043,049,059,069,079,081,083,089,099,0a9,0b9,0c1,0c3,0c9,0cb,0d9,0e9,0f9,100,249,259,289,2c9,441,443,449,469
ATE=020,069,079,0a9,0b9,0e9,0f9,469
TOP=000,089,0c9,0c3,100,0e9,049,2c9,059,069
rm -rf "$OUT"; mkdir -p "$OUT"
$G "$OUT" --keys $KEYS --prefix v --blits $H
$G "$OUT" --src ${EXP:-/root/emu/exp}/gs_a.c --keys $ATE --prefix a $H
$G "$OUT" --src ${EXP:-/root/emu/exp}/gs_n.c --keys $TOP --prefix n $H
$G "$OUT" --src ${EXP:-/root/emu/exp}/gs_h.c --keys $TOP --prefix h $H
$G "$OUT" --src ${EXP:-/root/emu/exp}/gs_s.c --keys $KEYS --prefix s $H
wc -l < "$OUT/list.txt"
