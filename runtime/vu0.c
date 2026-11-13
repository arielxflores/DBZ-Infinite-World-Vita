/* COP2 (VU0 in macro mode): control registers and the instructions the recompiler hands over. */
#include <string.h>
#include "rt.h"

uint32_t iw_cfc2(CPU *c, int r) {
    switch (r) {
    case 20: { uint32_t v; memcpy(&v, &c->vR, 4); return v; }
    case 21: { uint32_t v; memcpy(&v, &c->vI, 4); return v; }
    case 22: { uint32_t v; memcpy(&v, &c->vq, 4); return v; }
    case 29: return 0;   /* VPU-STAT: VU0 and VU1 idle */
    default: return r < 32 ? c->vi[r] : 0;
    }
}

void iw_ctc2(CPU *c, uint8_t *m, int r, uint32_t v) {
    (void)m;
    switch (r) {
    case 0: return;
    case 20: memcpy(&c->vR, &v, 4); return;
    case 21: memcpy(&c->vI, &v, 4); return;
    case 22: memcpy(&c->vq, &v, 4); return;
    case 31:
        rt_log_once("cmsar1", "ctc2 CMSAR1: VU1 microprogram start at %04x (not run)", (v & 0xFFFF) * 8);
        c->vi[31] = v;
        return;
    default:
        if (r < 16)
            c->vi[r] = v & 0xFFFF;
        else if (r < 32)
            c->vi[r] = v;
        return;
    }
}

void iw_vclip(CPU *c, int fs, int ft) {
    float w = fabsf(c->vf[ft].f[3]);
    uint32_t flags = 0;
    const float *x = c->vf[fs].f;
    if (x[0] > w) flags |= 1;
    if (x[0] < -w) flags |= 2;
    if (x[1] > w) flags |= 4;
    if (x[1] < -w) flags |= 8;
    if (x[2] > w) flags |= 16;
    if (x[2] < -w) flags |= 32;
    c->vi[18] = ((c->vi[18] << 6) | flags) & 0xFFFFFF;
}

void iw_vu0_misc(CPU *c, uint8_t *m, uint32_t w) {
    (void)m;
    uint32_t idx = (((w >> 6) & 31) << 2) | (w & 3);
    uint32_t ft = (w >> 16) & 31, fs = (w >> 11) & 31;
    uint32_t dest = (w >> 21) & 15;
    switch (idx) {
    case 60: /* vmtir it, fs.fsf */
        if (ft & 15)
            c->vi[ft & 15] = c->vf[fs].w[(w >> 21) & 3] & 0xFFFF;
        break;
    case 61: /* vmfir ft, is */
        for (int k = 0; k < 4; k++)
            if (ft && (dest & (8 >> k)))
                c->vf[ft].sw[k] = (int16_t)c->vi[fs & 15];
        break;
    case 62: /* vilwr it, (is) */
    case 63: /* viswr */
    case 52: case 53: case 54: case 55: /* vlqi vsqi vlqd vsqd */
    {
        uint32_t is = fs & 15, it = ft & 15;
        uint32_t addr;
        if (idx == 54 || idx == 55) {
            c->vi[is] = (c->vi[is] - 1) & 0xFFFF;
        }
        addr = (c->vi[is] * 16) & 0xFFF;
        if (idx == 62) {
            for (int k = 0; k < 4; k++)
                if (dest & (8 >> k)) { uint32_t v; memcpy(&v, g_vu0mem + addr + k * 4, 4); if (it) c->vi[it] = v & 0xFFFF; }
        } else if (idx == 63) {
            for (int k = 0; k < 4; k++)
                if (dest & (8 >> k)) { uint32_t v = c->vi[it] & 0xFFFF; memcpy(g_vu0mem + addr + k * 4, &v, 4); }
        } else if (idx == 52 || idx == 54) {
            for (int k = 0; k < 4; k++)
                if (ft && (dest & (8 >> k))) memcpy(&c->vf[ft].w[k], g_vu0mem + addr + k * 4, 4);
        } else {
            for (int k = 0; k < 4; k++)
                if (dest & (8 >> k)) memcpy(g_vu0mem + addr + k * 4, &c->vf[fs].w[k], 4);
        }
        if (idx == 52 || idx == 53)
            c->vi[is] = (c->vi[is] + 1) & 0xFFFF;
        break;
    }
    case 66: { /* vrinit R, fs.fsf */
        uint32_t v = (c->vf[fs].w[(w >> 21) & 3] & 0x7FFFFF) | 0x3F800000u;
        memcpy(&c->vR, &v, 4);
        break;
    }
    case 64: /* vrnext */
    case 65: { /* vrget */
        uint32_t r;
        memcpy(&r, &c->vR, 4);
        if (idx == 64) {
            int x = (r >> 4) & 1, y = (r >> 22) & 1;
            r = ((r << 1) | (uint32_t)(x ^ y)) & 0x7FFFFF;
            r |= 0x3F800000u;
            memcpy(&c->vR, &r, 4);
        }
        for (int k = 0; k < 4; k++)
            if (ft && (dest & (8 >> k)))
                c->vf[ft].w[k] = r;
        break;
    }
    case 67: { /* vrxor */
        uint32_t r;
        memcpy(&r, &c->vR, 4);
        r = ((r ^ c->vf[fs].w[(w >> 21) & 3]) & 0x7FFFFF) | 0x3F800000u;
        memcpy(&c->vR, &r, 4);
        break;
    }
    default:
        rt_log_once("vu0misc", "VU0 macro instruction %08x not handled", w);
        break;
    }
}

void iw_vu0_callms(CPU *c, uint8_t *m, uint32_t addr) {
    (void)c;
    (void)m;
    char key[32];
    snprintf(key, sizeof key, "callms%x", addr);
    rt_log_once(key, "VU0 microprogram at %04x called (not run)", addr);
}
