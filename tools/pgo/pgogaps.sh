#!/bin/bash
# (build 223) pgogaps.sh TREE OUT: the runtime of TREE compiled as the Vita's instrumented build (front end only), for tools/pgo/pgofix.py; TREE needs gen-usa (a link)
# pgogaps.sh TREE OUT: each runtime file of TREE compiled as the Vita's instrumented build is (front end only), the counters each function increments
T=$1; OUT=$2; mkdir -p $OUT
C=/root/llvm21/LLVM-21.1.8-Linux-X64/bin/clang
cd $T || exit 1
for f in $(ls runtime/*.c runtime/gsref/*.c runtime/gpu/*.c runtime/vita/debugScreen.c | grep -v "plat_host.c\|selftest.c\|calltrace.c\|gpu_none.c"); do
  [ "$f" = runtime/plat_host.c ] && continue
  b=$(echo $f | tr '/' '_')
  $C --target=armv7a-none-eabihf --sysroot=/root/vita/sdk/arm-vita-eabi -fno-pic -fno-pie -D__vita__=1 -D__VITA__=1 -std=gnu11 -O2 -fno-strict-aliasing -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -mthumb -Iruntime -Igen-usa -Iruntime/gsref -DIW_GSREF -DPLATFORM_VITA -munaligned-access -DIW_NO_FNPROF -DIW_PGO_GEN -w -fprofile-instr-generate -mllvm -enable-value-profiling=false -S -emit-llvm -Xclang -disable-llvm-passes $f -o $OUT/$b.ll || echo "FAIL $f"
done
