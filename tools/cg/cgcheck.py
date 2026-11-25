#!/usr/bin/env python3
"""Offline check of the GLSL shaders in runtime/gpu/gs_gles.c the way vitaGL's GLSL->CG translator sees them:
vitaGL's translation header (minus the shacccg-only bit_cast helpers) + the shader with varyings given semantics,
compiled with NVIDIA's cgc (same Cg language as the Vita's shacccg). Usage: cgcheck.py [gs_gles.c] [vitaGL hdr]"""
import re, subprocess, sys, tempfile, os
src = open(sys.argv[1] if len(sys.argv) > 1 else 'runtime/gpu/gs_gles.c').read()
hdr = open(sys.argv[2] if len(sys.argv) > 2 else '/root/vitaGL-src/source/shaders/glsl_translator_hdr.h').read()
hdr = re.search(r'glsl_hdr =\s*R"\((.*?)\)";', hdr, re.S).group(1)
# drop the helpers that use shacccg's bit_cast (cgc does not know it); they are unused here
hdr = re.sub(r'#define GLFixedToFloat.*?\n', '', hdr)
hdr = re.sub(r'inline float\d? vglUnpack\(.*?\n}\n', '', hdr, flags=re.S)
hdr = re.sub(r'inline float\d vglUnpack\(.*?\n}\n', '', hdr, flags=re.S)
def cstr(name):
    m = re.search(r'static const char \*' + name + r' =\s*((?:\s*"(?:[^"\\]|\\.)*"\s*)+);', src)
    return ''.join(bytes(s, 'utf-8').decode('unicode_escape') for s in re.findall(r'"((?:[^"\\]|\\.)*)"', m.group(1)))
def to_cg(glsl, vertex):
    out, tc = [], 0
    for line in glsl.split('\n'):
        m = re.match(r'\s*(attribute|varying)\s+(\w+)\s+(\w+)\s*;', line)
        if m:
            kind, ty, name = m.groups()
            if kind == 'attribute':
                line = 'varying in %s %s;' % (ty, name)   # (vertex inputs: vitaGL leaves them to the binder)
            else:
                line = 'varying %s %s %s : TEXCOORD%d;' % ('out' if vertex else 'in', ty, name, tc); tc += 1
        line = re.sub(r'^\s*precision\s+\w+\s+float\s*;', '', line)
        out.append(line)
    pre = ('#define VGL_IS_VERTEX_SHADER\n' if vertex else '')
    if vertex and 'gl_PointSize' in glsl: pre += 'varying out float gl_PointSize : PSIZE;\n'
    return pre + hdr + '\n'.join(out)
bad = 0
jobs = []
for vs, fs in (('k_vs', 'k_fs'), ('k_blit_vs', 'k_blit_fs'), ('k_blit_vs', 'k_grade_fs'), ('k_blit_vs', 'k_grade_lin_fs'), ('k_blit_vs', 'k_defl_fs'), ('k_blit_vs', 'k_defl_grade_fs')):
    for name, vertex in ((vs, True), (fs, False)):
        jobs.append((name, vertex, cstr(name)))
# the fragment program variants (k_fs_var with each combination's #defines, as prog_for makes them)
for key in range(64):
    tex, tfx, tcc, fog, ate = key & 1, (key >> 1) & 3, (key >> 3) & 1, (key >> 4) & 1, (key >> 5) & 1
    if not tex and (tfx or tcc):
        continue
    d = '#define TEX %d\n#define TFX %d\n#define TCC %d\n#define FOG %d\n#define ATE %d\n' % (tex, tfx, tcc, fog, ate)
    jobs.append(('var %02x' % key, False, d + cstr('k_fs_var')))
    if tex and not fog:   # (the 2D box variants in half precision, sharp or not, and the colour-times-alpha one)
        for box, sharp in ((1, 0), (1, 1), (2, 0), (3, 0)):
            jobs.append(('var %02x b%d%s' % (key, box, 's' if sharp else ''), False,
                         d + '#define BOX %d\n#define HALF 1\n#define SHARP %d\n#define PREMUL %d\n#define MIPB %d\n#define MIPBIAS -1.00\n' % (box, sharp, box == 2, box == 2) + cstr('k_fs_var')))
# the native draws' vertex programs (build 207: prog_for_nat), each kind, textured with fog, with and without the box
for natk in range(1, 6):
    for vtex, vfog, vbox in ((1, 1, 0), (1, 1, 1), (0, 0, 0)):
        jobs.append(('nat %d %d%d%d' % (natk, vtex, vfog, vbox), True,
                     '#define VTEX %d\n#define VFOG %d\n#define VBOX %d\n#define NATK %d\n' % (vtex, vfog, vbox, natk) + cstr('k_vs_nat')))
for name, vertex, glsl in jobs:
        cg = to_cg(glsl, vertex)
        with tempfile.NamedTemporaryFile('w', suffix='.cg', delete=False) as f:
            f.write(cg); p = f.name
        r = subprocess.run(['cgc', '-quiet', '-profile', 'gp4vp' if vertex else 'gp4fp', '-entry', 'main', p, '-o', os.devnull],
                           capture_output=True, text=True)
        msg = (r.stdout + r.stderr).strip()
        ok = r.returncode == 0
        bad += not ok
        print('%-10s %s' % (name, 'ok' if ok else 'FAILS'))
        if msg and not ok:
            hl = cg.count('\n', 0, cg.find('\n'.join(cg.split('\n')[-1:])))
            print('   ' + msg.replace('\n', '\n   '))
        os.unlink(p)
sys.exit(1 if bad else 0)
