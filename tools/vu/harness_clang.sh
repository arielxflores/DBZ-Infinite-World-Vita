#!/bin/bash
# tools/vu/harness_clang.sh: the VU harness with the compiled programs and native loops built by clang-18 with the PGO profile
# (as the Vita's clang build compiles them), the harness itself by gcc; run under qemu-arm with the given args
set -e
cd /root/iwport
B=build/vuharness
mkdir -p $B
CF="--target=arm-linux-gnueabihf -std=gnu11 -O2 -fno-strict-aliasing -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -mthumb -Iruntime -Iruntime/gsref -Igen-usa -DIW_GSREF -w -fprofile-instr-use=$(pwd)/pgo/iw.profdata -funsafe-math-optimizations"
if [ -z "$REUSE" ]; then
  clang-18 $CF -c gen-usa/vu1_rec.c -o $B/clang-rec.o &
  clang-18 $CF -c gen-usa/vu1_native.c -o $B/clang-native.o &
  wait
  for p in gen-usa/vu1_native_p*.c; do clang-18 $CF -c $p -o $B/clang-$(basename ${p%.c}).o & done
  wait
fi
GF="-std=gnu11 -O2 -fno-strict-aliasing -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -mthumb -Iruntime -Iruntime/gsref -Igen-usa -DIW_GSREF -w"
arm-linux-gnueabihf-gcc $GF -c tools/vu/vuharness.c -o $B/vuharness.o
arm-linux-gnueabihf-gcc -static -o $B/vuh-clang $B/vuharness.o $B/clang-rec.o $B/clang-native.o $B/clang-vu1_native_p*.o -lm
[ -n "$NORUN" ] || qemu-arm $B/vuh-clang "$@"
