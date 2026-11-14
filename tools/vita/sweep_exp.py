#!/usr/bin/env python3
"""sweep_exp.py OUTDIR: build 191's shader experiments, each a copy of runtime/gpu/gs_gles.c with its GLSL changed
(for tools/vita/gxpsweep.py gen --src; mksweep.sh makes the sweep set from them):

  gs_a.c  the alpha test as one interval test (u_atv = lo, hi + 1, sign) instead of the seven-way chain
  gs_n.c  no clamp at the end of the fragment program
  gs_h.c  lowp colour and fog varyings
  gs_s.c  a vertex program per variant writing only the varyings its fragment program reads (VTEX / VFOG / VBOX),
          the fragment program's varyings guarded the same way
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, '..', '..', 'runtime', 'gpu', 'gs_gles.c')


def sub(s, old, new):
    assert s.count(old) == 1, old[:60]
    return s.replace(old, new)


def main():
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    src = open(SRC).read()

    a = sub(src, '''    "#if ATE\\n"
    "  float a = floor(float(c.a) * 128.0 + 0.5);\\n"
    "  bool keep = true;\\n"
    "  if (u_atst < 0.5) keep = false;\\n"
    "  else if (u_atst < 1.5) keep = true;\\n"
    "  else if (u_atst < 2.5) keep = a < u_aref;\\n"
    "  else if (u_atst < 3.5) keep = a <= u_aref;\\n"
    "  else if (u_atst < 4.5) keep = a == u_aref;\\n"
    "  else if (u_atst < 5.5) keep = a >= u_aref;\\n"
    "  else if (u_atst < 6.5) keep = a > u_aref;\\n"
    "  else keep = a != u_aref;\\n"
    "  if (!keep) discard;\\n"
    "#endif\\n"''', '''    "#if ATE\\n"
    "  float ax = float(c.a) * 128.0 + 0.5;\\n"
    "  if (u_atv.z * (ax - u_atv.x) * (u_atv.y - ax) < 0.0) discard;\\n"
    "#endif\\n"''')
    a = sub(a, '''    "uniform float u_atst;\\n"
    "uniform float u_aref;\\n"
    "uniform float u_fix;\\n"
    "uniform vec4 u_fog;\\n"
    "uniform highp vec2 u_tsz;\\n"''', '''    "uniform vec3 u_atv;\\n"
    "uniform float u_fix;\\n"
    "uniform vec4 u_fog;\\n"
    "uniform highp vec2 u_tsz;\\n"''')
    open(os.path.join(out, 'gs_a.c'), 'w').write(a)

    n = sub(src, '''    "  gl_FragColor = vec4(clamp(c, CF(0.0), CF(1.0)));\\n"''', '''    "  gl_FragColor = vec4(c);\\n"''')
    open(os.path.join(out, 'gs_n.c'), 'w').write(n)

    h = src.replace('"varying vec4 v_col;\\n"', '"varying lowp vec4 v_col;\\n"').replace(
        '"varying float v_fog;\\n"', '"varying lowp float v_fog;\\n"')
    open(os.path.join(out, 'gs_h.c'), 'w').write(h)

    s = src
    s = sub(s, '''    "varying vec3 v_tc;\\n"
    "varying vec4 v_col;\\n"
    "varying float v_fog;\\n"
    "varying vec4 v_box;\\n"
    "uniform vec2 u_xy;\\n"''', '''    "#if VTEX\\n"
    "varying vec3 v_tc;\\n"
    "#endif\\n"
    "varying vec4 v_col;\\n"
    "#if VFOG\\n"
    "varying float v_fog;\\n"
    "#endif\\n"
    "#if VBOX\\n"
    "varying vec4 v_box;\\n"
    "#endif\\n"
    "uniform vec2 u_xy;\\n"''')
    s = sub(s, '''    "  vec3 tc = vec3(a_tc.x * u_tscale.x, a_tc.y * u_tscale.y + a_tc.z * u_tscale.z, a_tc.z);\\n"
    "  v_tc = u_hv > 1.5 ? tc : tc * w;\\n"
    "  v_col = a_col * u_cmul;\\n"
    "  v_fog = a_fog.x;\\n"
    "  vec2 b0 = vec2(a_box.x * u_tscale.x, a_box.y * u_tscale.y + u_tscale.z);\\n"
    "  vec2 b1 = vec2(a_box.z * u_tscale.x, a_box.w * u_tscale.y + u_tscale.z);\\n"
    "  v_box = a_fog.y > 0.5 ? vec4(min(b0, b1), max(b0, b1)) : vec4(-65536.0, -65536.0, 65536.0, 65536.0);\\n"
    "}\\n";''', '''    "#if VTEX\\n"
    "  vec3 tc = vec3(a_tc.x * u_tscale.x, a_tc.y * u_tscale.y + a_tc.z * u_tscale.z, a_tc.z);\\n"
    "  v_tc = u_hv > 1.5 ? tc : tc * w;\\n"
    "#endif\\n"
    "  v_col = a_col * u_cmul;\\n"
    "#if VFOG\\n"
    "  v_fog = a_fog.x;\\n"
    "#endif\\n"
    "#if VBOX\\n"
    "  vec2 b0 = vec2(a_box.x * u_tscale.x, a_box.y * u_tscale.y + u_tscale.z);\\n"
    "  vec2 b1 = vec2(a_box.z * u_tscale.x, a_box.w * u_tscale.y + u_tscale.z);\\n"
    "  v_box = a_fog.y > 0.5 ? vec4(min(b0, b1), max(b0, b1)) : vec4(-65536.0, -65536.0, 65536.0, 65536.0);\\n"
    "#endif\\n"
    "}\\n";''')
    s = sub(s, '''static const char *k_fs_var =
    "precision mediump float;\\n"
    "varying vec3 v_tc;\\n"
    "varying vec4 v_col;\\n"
    "varying float v_fog;\\n"
    "varying vec4 v_box;\\n"''', '''static const char *k_fs_var =
    "precision mediump float;\\n"
    "#if TEX\\n"
    "varying vec3 v_tc;\\n"
    "#endif\\n"
    "varying vec4 v_col;\\n"
    "#if FOG\\n"
    "varying float v_fog;\\n"
    "#endif\\n"
    "#if TEX && (BOX == 0 || BOX == 1)\\n"
    "varying vec4 v_box;\\n"
    "#endif\\n"''')
    open(os.path.join(out, 'gs_s.c'), 'w').write(s)
    print('gs_a.c gs_n.c gs_h.c gs_s.c in', out)


if __name__ == '__main__':
    main()
