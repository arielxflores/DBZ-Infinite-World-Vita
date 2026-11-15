#!/bin/sh
# vitaGL at the SDK package's revision, built with the package's flags (NO_DEBUG=1) plus HAVE_SHARK_LOG=1, and
# vitagl-iw.patch: a framebuffer with a depth renderbuffer keeps its depth
# from one scene to the next, as in GL (vitaGL's default starts every scene at the background depth: a frame drawn
# in several scenes lost its depth test against what it had drawn before, so the game's later draws in that frame
# failed it); vglFramebufferValidRegion(fb, w, h): a framebuffer's scenes cover only its first w columns and h rows
# (the GPU neither draws nor loads and stores the tiles beyond); vglFramebufferDepthMode(fb, load, store): whether its
# depth is loaded and stored at its scenes (off for a scene that neither tests nor writes it); vglEndOpenScene(): the
# scene open ended without another begun (the render thread, idle, for the vertex arena); a draw's GXM state calls (programs,
# textures, vertex streams) that set what is set already left out, all set again when a scene begins (vgl_iw_gxm_cache, after
# manumastro's for the BT3 port); with HAVE_SHADER_CACHE, a shader that does not
# compile is not cached. (The cache itself stays off: in
# the shader-pair mode a vertex shader taken from it is not translated, and the fragment shader compiled next pairs
# its varyings with whichever vertex shader was translated last.)
set -e
REV=2bdbe895ddc6a7e410a9ea55a8f53d8173c61ad8
HERE=$(cd "$(dirname "$0")" && pwd)
D=${VITAGL_SRC:-/root/vitaGL-src}
[ -d "$D" ] || git clone -q https://github.com/Rinnegatamante/vitaGL.git "$D"
cd "$D" && git checkout -q -f $REV && git apply "$HERE/vitagl-iw.patch"
make clean >/dev/null && make NO_DEBUG=1 HAVE_SHARK_LOG=1 -j"$(nproc)" >/dev/null
cd - >/dev/null && mkdir -p build/vitagl && cp "$D/libvitaGL.a" build/vitagl/
