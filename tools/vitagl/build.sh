#!/bin/sh
# vitaGL at the SDK package's revision, built with the package's flags (NO_DEBUG=1) plus HAVE_SHARK_LOG=1, and
# keep_depth.patch: a framebuffer with a depth renderbuffer keeps its depth from one scene to the next, as in GL
# (vitaGL's default starts every scene at the background depth: a frame drawn in several scenes lost its depth
# test against what it had drawn before, so the game's later draws in that frame failed it)
set -e
REV=2bdbe895ddc6a7e410a9ea55a8f53d8173c61ad8
HERE=$(cd "$(dirname "$0")" && pwd)
D=${VITAGL_SRC:-/root/vitaGL-src}
[ -d "$D" ] || git clone -q https://github.com/Rinnegatamante/vitaGL.git "$D"
cd "$D" && git checkout -q -f $REV && git apply "$HERE/keep_depth.patch"
make clean >/dev/null && make NO_DEBUG=1 HAVE_SHARK_LOG=1 -j"$(nproc)" >/dev/null
cd - >/dev/null && mkdir -p build/vitagl && cp "$D/libvitaGL.a" build/vitagl/
