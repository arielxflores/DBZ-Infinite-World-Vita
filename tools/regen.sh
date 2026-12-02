#!/bin/bash
# Regenerate gen-usa (the recompiled game code) from the executable: only files whose text changes are rewritten.
# (build 221: --merge-tails, emit.py: functions the map ends too early extended over the pieces they branch into)
# (build 226: --cs-elide, the callee-saved registers' saves and restores left out where nothing sees them;
#  --sp-names, the sp-relative accesses through iwcpu.h's LWs ... (unchecked with the Makefile's SP_RAW=1);
#  --cs-elide-check instead of --cs-elide: the PC's check of what the elision assumes, runtime/calltrace.c)
cd "$(dirname "$0")/iwrecomp" && python3 emit.py ../../SLUS_218.42 ../../iw_funcs_usa.csv ../../gen-usa --hle ../../config/hle.txt \
    --files 96 --entries ../../config/entries_usa.txt --boot SLUS_218.42 --text-end 382000 --merge-tails --cs-elide --sp-names "$@"
