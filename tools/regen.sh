#!/bin/bash
# Regenerate gen-usa (the recompiled game code) from the executable: only files whose text changes are rewritten.
# (build 221: --merge-tails, emit.py: functions the map ends too early extended over the pieces they branch into)
cd "$(dirname "$0")/iwrecomp" && python3 emit.py ../../SLUS_218.42 ../../iw_funcs_usa.csv ../../gen-usa --hle ../../config/hle.txt \
    --files 96 --entries ../../config/entries_usa.txt --boot SLUS_218.42 --text-end 382000 --merge-tails
