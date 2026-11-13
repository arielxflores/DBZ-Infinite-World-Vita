/* The 128-bit multimedia instructions the recompiler does not write out inline, as an inline function: at each
   call site the operation is a constant, so the compiler keeps only its case (a call through a switch per
   instruction was a tenth of a movie's time). mmi.c has the out-of-line copy. */
#ifndef MMI_IMPL_H
#define MMI_IMPL_H
#include "mmi_ops.h"
void mmi_unimpl(int op);
#define sat32 mmi_sat32
#define sat16 mmi_sat16
#define sat8 mmi_sat8
#define usat32 mmi_usat32
#define usat16 mmi_usat16
#define usat8 mmi_usat8
static inline int32_t sat32(int64_t v) { return v > 0x7FFFFFFF ? 0x7FFFFFFF : v < -0x7FFFFFFF - 1 ? (int32_t)0x80000000 : (int32_t)v; }
static inline int16_t sat16(int32_t v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v; }
static inline int8_t sat8(int32_t v) { return v > 127 ? 127 : v < -128 ? -128 : (int8_t)v; }
static inline uint32_t usat32(int64_t v) { return v > 0xFFFFFFFFll ? 0xFFFFFFFFu : v < 0 ? 0 : (uint32_t)v; }
static inline uint16_t usat16(int32_t v) { return v > 0xFFFF ? 0xFFFF : v < 0 ? 0 : (uint16_t)v; }
static inline uint8_t usat8(int32_t v) { return v > 0xFF ? 0xFF : v < 0 ? 0 : (uint8_t)v; }

static inline __attribute__((always_inline)) void mmi_op_inline(CPU *c, int op, int sa, Q *d, const Q *s, const Q *t) {
    Q r = *d;
    int i;
    switch (op) {
    case MMI_PADDW: for (i = 0; i < 4; i++) r.w[i] = s->w[i] + t->w[i]; break;
    case MMI_PSUBW: for (i = 0; i < 4; i++) r.w[i] = s->w[i] - t->w[i]; break;
    case MMI_PADDH: for (i = 0; i < 8; i++) r.h[i] = (uint16_t)(s->h[i] + t->h[i]); break;
    case MMI_PSUBH: for (i = 0; i < 8; i++) r.h[i] = (uint16_t)(s->h[i] - t->h[i]); break;
    case MMI_PADDB: for (i = 0; i < 16; i++) r.b[i] = (uint8_t)(s->b[i] + t->b[i]); break;
    case MMI_PSUBB: for (i = 0; i < 16; i++) r.b[i] = (uint8_t)(s->b[i] - t->b[i]); break;
    case MMI_PADDSW: for (i = 0; i < 4; i++) r.sw[i] = sat32((int64_t)s->sw[i] + t->sw[i]); break;
    case MMI_PSUBSW: for (i = 0; i < 4; i++) r.sw[i] = sat32((int64_t)s->sw[i] - t->sw[i]); break;
    case MMI_PADDSH: for (i = 0; i < 8; i++) r.sh[i] = sat16(s->sh[i] + t->sh[i]); break;
    case MMI_PSUBSH: for (i = 0; i < 8; i++) r.sh[i] = sat16(s->sh[i] - t->sh[i]); break;
    case MMI_PADDSB: for (i = 0; i < 16; i++) r.sb[i] = sat8(s->sb[i] + t->sb[i]); break;
    case MMI_PSUBSB: for (i = 0; i < 16; i++) r.sb[i] = sat8(s->sb[i] - t->sb[i]); break;
    case MMI_PADDUW: for (i = 0; i < 4; i++) r.w[i] = usat32((int64_t)s->w[i] + t->w[i]); break;
    case MMI_PSUBUW: for (i = 0; i < 4; i++) r.w[i] = usat32((int64_t)s->w[i] - t->w[i]); break;
    case MMI_PADDUH: for (i = 0; i < 8; i++) r.h[i] = usat16(s->h[i] + t->h[i]); break;
    case MMI_PSUBUH: for (i = 0; i < 8; i++) r.h[i] = usat16(s->h[i] - t->h[i]); break;
    case MMI_PADDUB: for (i = 0; i < 16; i++) r.b[i] = usat8(s->b[i] + t->b[i]); break;
    case MMI_PSUBUB: for (i = 0; i < 16; i++) r.b[i] = usat8(s->b[i] - t->b[i]); break;
    case MMI_PCGTW: for (i = 0; i < 4; i++) r.w[i] = s->sw[i] > t->sw[i] ? ~0u : 0; break;
    case MMI_PCGTH: for (i = 0; i < 8; i++) r.h[i] = s->sh[i] > t->sh[i] ? 0xFFFF : 0; break;
    case MMI_PCGTB: for (i = 0; i < 16; i++) r.b[i] = s->sb[i] > t->sb[i] ? 0xFF : 0; break;
    case MMI_PCEQW: for (i = 0; i < 4; i++) r.w[i] = s->w[i] == t->w[i] ? ~0u : 0; break;
    case MMI_PCEQH: for (i = 0; i < 8; i++) r.h[i] = s->h[i] == t->h[i] ? 0xFFFF : 0; break;
    case MMI_PCEQB: for (i = 0; i < 16; i++) r.b[i] = s->b[i] == t->b[i] ? 0xFF : 0; break;
    case MMI_PMAXW: for (i = 0; i < 4; i++) r.sw[i] = s->sw[i] > t->sw[i] ? s->sw[i] : t->sw[i]; break;
    case MMI_PMINW: for (i = 0; i < 4; i++) r.sw[i] = s->sw[i] < t->sw[i] ? s->sw[i] : t->sw[i]; break;
    case MMI_PMAXH: for (i = 0; i < 8; i++) r.sh[i] = s->sh[i] > t->sh[i] ? s->sh[i] : t->sh[i]; break;
    case MMI_PMINH: for (i = 0; i < 8; i++) r.sh[i] = s->sh[i] < t->sh[i] ? s->sh[i] : t->sh[i]; break;
    case MMI_PABSW: for (i = 0; i < 4; i++) r.sw[i] = t->sw[i] == (int32_t)0x80000000 ? 0x7FFFFFFF : (t->sw[i] < 0 ? -t->sw[i] : t->sw[i]); break;
    case MMI_PABSH: for (i = 0; i < 8; i++) r.sh[i] = t->sh[i] == -32768 ? 32767 : (int16_t)(t->sh[i] < 0 ? -t->sh[i] : t->sh[i]); break;
    case MMI_PADSBH:
        for (i = 0; i < 4; i++) r.h[i] = (uint16_t)(s->h[i] - t->h[i]);
        for (i = 4; i < 8; i++) r.h[i] = (uint16_t)(s->h[i] + t->h[i]);
        break;
    case MMI_PEXTLW: r.w[0] = t->w[0]; r.w[1] = s->w[0]; r.w[2] = t->w[1]; r.w[3] = s->w[1]; break;
    case MMI_PEXTUW: r.w[0] = t->w[2]; r.w[1] = s->w[2]; r.w[2] = t->w[3]; r.w[3] = s->w[3]; break;
    case MMI_PEXTLH: for (i = 0; i < 4; i++) { r.h[2 * i] = t->h[i]; r.h[2 * i + 1] = s->h[i]; } break;
    case MMI_PEXTUH: for (i = 0; i < 4; i++) { r.h[2 * i] = t->h[4 + i]; r.h[2 * i + 1] = s->h[4 + i]; } break;
    case MMI_PEXTLB: for (i = 0; i < 8; i++) { r.b[2 * i] = t->b[i]; r.b[2 * i + 1] = s->b[i]; } break;
    case MMI_PEXTUB: for (i = 0; i < 8; i++) { r.b[2 * i] = t->b[8 + i]; r.b[2 * i + 1] = s->b[8 + i]; } break;
    case MMI_PPACW: r.w[0] = t->w[0]; r.w[1] = t->w[2]; r.w[2] = s->w[0]; r.w[3] = s->w[2]; break;
    case MMI_PPACH: for (i = 0; i < 4; i++) { r.h[i] = t->h[2 * i]; r.h[4 + i] = s->h[2 * i]; } break;
    case MMI_PPACB: for (i = 0; i < 8; i++) { r.b[i] = t->b[2 * i]; r.b[8 + i] = s->b[2 * i]; } break;
    case MMI_PEXT5:
        for (i = 0; i < 4; i++) {
            uint32_t w = t->w[i];
            r.w[i] = ((w & 0x1F) << 3) | (((w >> 5) & 0x1F) << 11) | (((w >> 10) & 0x1F) << 19) | (((w >> 15) & 1) << 31);
        }
        break;
    case MMI_PPAC5:
        for (i = 0; i < 4; i++) {
            uint32_t w = t->w[i];
            r.w[i] = ((w >> 3) & 0x1F) | (((w >> 11) & 0x1F) << 5) | (((w >> 19) & 0x1F) << 10) | (((w >> 31) & 1) << 15);
        }
        break;
    case MMI_PCPYLD: r.d[0] = t->d[0]; r.d[1] = s->d[0]; break;
    case MMI_PCPYUD: r.d[0] = s->d[1]; r.d[1] = t->d[1]; break;
    case MMI_PCPYH: for (i = 0; i < 4; i++) { r.h[i] = t->h[0]; r.h[4 + i] = t->h[4]; } break;
    case MMI_PAND: r.d[0] = s->d[0] & t->d[0]; r.d[1] = s->d[1] & t->d[1]; break;
    case MMI_POR: r.d[0] = s->d[0] | t->d[0]; r.d[1] = s->d[1] | t->d[1]; break;
    case MMI_PXOR: r.d[0] = s->d[0] ^ t->d[0]; r.d[1] = s->d[1] ^ t->d[1]; break;
    case MMI_PNOR: r.d[0] = ~(s->d[0] | t->d[0]); r.d[1] = ~(s->d[1] | t->d[1]); break;
    case MMI_PINTH: for (i = 0; i < 4; i++) { r.h[2 * i] = t->h[i]; r.h[2 * i + 1] = s->h[4 + i]; } break;
    case MMI_PINTEH: for (i = 0; i < 4; i++) { r.h[2 * i] = t->h[2 * i]; r.h[2 * i + 1] = s->h[2 * i]; } break;
    case MMI_PEXEH: r = *t; r.h[0] = t->h[2]; r.h[2] = t->h[0]; r.h[4] = t->h[6]; r.h[6] = t->h[4]; break;
    case MMI_PREVH: for (i = 0; i < 4; i++) { r.h[i] = t->h[3 - i]; r.h[4 + i] = t->h[7 - i]; } break;
    case MMI_PEXEW: r = *t; r.w[0] = t->w[2]; r.w[2] = t->w[0]; break;
    case MMI_PROT3W: r.w[0] = t->w[1]; r.w[1] = t->w[2]; r.w[2] = t->w[0]; r.w[3] = t->w[3]; break;
    case MMI_PEXCH: r = *t; r.h[1] = t->h[2]; r.h[2] = t->h[1]; r.h[5] = t->h[6]; r.h[6] = t->h[5]; break;
    case MMI_PEXCW: r = *t; r.w[1] = t->w[2]; r.w[2] = t->w[1]; break;
    case MMI_PSLLVW: for (i = 0; i < 2; i++) r.sd[i] = (int32_t)(t->w[2 * i] << (s->w[2 * i] & 31)); break;
    case MMI_PSRLVW: for (i = 0; i < 2; i++) r.sd[i] = (int32_t)(t->w[2 * i] >> (s->w[2 * i] & 31)); break;
    case MMI_PSRAVW: for (i = 0; i < 2; i++) r.sd[i] = (int32_t)(t->sw[2 * i] >> (s->w[2 * i] & 31)); break;
    case MMI_QFSRV: {
        uint32_t sh = c->sa & 0x7F;
        uint8_t buf[32];
        memcpy(buf, t, 16);
        memcpy(buf + 16, s, 16);
        uint32_t bytes = sh / 8;
        memcpy(&r, buf + bytes, 16);   /* sa is a multiple of 8 in practice */
        break;
    }
    case MMI_PLZCW:
        for (i = 0; i < 2; i++) {
            uint32_t w = s->w[i];
            uint32_t x = (w & 0x80000000u) ? ~w : w;
            int n = 0;
            while (n < 32 && !(x & (0x80000000u >> n)))
                n++;
            r.w[i] = (uint32_t)(n - 1);
        }
        break;
    case MMI_PMFHI: r = c->hi; break;
    case MMI_PMFLO: r = c->lo; break;
    case MMI_PMTHI: c->hi = *s; break;
    case MMI_PMTLO: c->lo = *s; break;
    case MMI_PMFHL:
        switch (sa) {
        case 0: r.w[0] = c->lo.w[0]; r.w[1] = c->hi.w[0]; r.w[2] = c->lo.w[2]; r.w[3] = c->hi.w[2]; break;
        case 1: r.w[0] = c->lo.w[1]; r.w[1] = c->hi.w[1]; r.w[2] = c->lo.w[3]; r.w[3] = c->hi.w[3]; break;
        case 2:
            for (i = 0; i < 2; i++) {
                int64_t v = (int64_t)(((uint64_t)c->hi.w[2 * i] << 32) | c->lo.w[2 * i]);
                r.sd[i] = sat32(v);
            }
            break;
        case 3:
            r.h[0] = c->lo.h[0]; r.h[1] = c->lo.h[2]; r.h[2] = c->hi.h[0]; r.h[3] = c->hi.h[2];
            r.h[4] = c->lo.h[4]; r.h[5] = c->lo.h[6]; r.h[6] = c->hi.h[4]; r.h[7] = c->hi.h[6];
            break;
        case 4:
            r.sh[0] = sat16(c->lo.sw[0]); r.sh[1] = sat16(c->lo.sw[1]); r.sh[2] = sat16(c->hi.sw[0]); r.sh[3] = sat16(c->hi.sw[1]);
            r.sh[4] = sat16(c->lo.sw[2]); r.sh[5] = sat16(c->lo.sw[3]); r.sh[6] = sat16(c->hi.sw[2]); r.sh[7] = sat16(c->hi.sw[3]);
            break;
        }
        break;
    case MMI_PMTHL:
        if (sa == 0) { c->lo.w[0] = s->w[0]; c->hi.w[0] = s->w[1]; c->lo.w[2] = s->w[2]; c->hi.w[2] = s->w[3]; }
        break;
    case MMI_PMULTW:
    case MMI_PMULTUW:
        for (i = 0; i < 2; i++) {
            uint64_t p = op == MMI_PMULTW ? (uint64_t)((int64_t)s->sw[2 * i] * t->sw[2 * i])
                                          : (uint64_t)s->w[2 * i] * t->w[2 * i];
            c->lo.sd[i] = (int32_t)(uint32_t)p;
            c->hi.sd[i] = (int32_t)(uint32_t)(p >> 32);
            r.d[i] = p;
        }
        break;
    case MMI_PMADDW:
    case MMI_PMADDUW:
    case MMI_PMSUBW:
        for (i = 0; i < 2; i++) {
            uint64_t acc = ((uint64_t)c->hi.w[2 * i] << 32) | c->lo.w[2 * i];
            uint64_t p = op == MMI_PMADDUW ? (uint64_t)s->w[2 * i] * t->w[2 * i]
                                           : (uint64_t)((int64_t)s->sw[2 * i] * t->sw[2 * i]);
            acc = op == MMI_PMSUBW ? acc - p : acc + p;
            c->lo.sd[i] = (int32_t)(uint32_t)acc;
            c->hi.sd[i] = (int32_t)(uint32_t)(acc >> 32);
            r.d[i] = acc;
        }
        break;
    case MMI_PDIVW:
    case MMI_PDIVUW:
        for (i = 0; i < 2; i++) {
            if (op == MMI_PDIVW) {
                int32_t n = s->sw[2 * i], dd = t->sw[2 * i];
                if (dd == 0) { c->lo.sd[i] = n < 0 ? 1 : -1; c->hi.sd[i] = n; }
                else if (n == (int32_t)0x80000000 && dd == -1) { c->lo.sd[i] = n; c->hi.sd[i] = 0; }
                else { c->lo.sd[i] = n / dd; c->hi.sd[i] = n % dd; }
            } else {
                uint32_t n = s->w[2 * i], dd = t->w[2 * i];
                if (dd == 0) { c->lo.sd[i] = -1; c->hi.sd[i] = (int32_t)n; }
                else { c->lo.sd[i] = (int32_t)(n / dd); c->hi.sd[i] = (int32_t)(n % dd); }
            }
        }
        break;
    case MMI_PMULTH:
    case MMI_PMADDH:
    case MMI_PMSUBH: {
        int32_t p[8];
        for (i = 0; i < 8; i++)
            p[i] = (int32_t)s->sh[i] * t->sh[i];
        int32_t *lo = c->lo.sw, *hi = c->hi.sw;
        static const int lo_idx[4] = {0, 1, 4, 5}, hi_idx[4] = {2, 3, 6, 7};
        for (i = 0; i < 4; i++) {
            if (op == MMI_PMULTH) { lo[i] = p[lo_idx[i]]; hi[i] = p[hi_idx[i]]; }
            else if (op == MMI_PMADDH) { lo[i] += p[lo_idx[i]]; hi[i] += p[hi_idx[i]]; }
            else { lo[i] -= p[lo_idx[i]]; hi[i] -= p[hi_idx[i]]; }
        }
        r.w[0] = c->lo.w[0]; r.w[1] = c->hi.w[0]; r.w[2] = c->lo.w[2]; r.w[3] = c->hi.w[2];
        break;
    }
    case MMI_PHMADH:
    case MMI_PHMSBH: {
        for (i = 0; i < 4; i++) {
            int32_t a = (int32_t)s->sh[2 * i + 1] * t->sh[2 * i + 1];
            int32_t b = (int32_t)s->sh[2 * i] * t->sh[2 * i];
            int32_t v = op == MMI_PHMADH ? a + b : a - b;
            if (i & 1) c->hi.sw[(i / 2) * 2] = v; else c->lo.sw[(i / 2) * 2] = v;
        }
        r.w[0] = c->lo.w[0]; r.w[1] = c->hi.w[0]; r.w[2] = c->lo.w[2]; r.w[3] = c->hi.w[2];
        break;
    }
    case MMI_PDIVBW:
        for (i = 0; i < 4; i++) {
            int16_t dd = t->sh[0];
            if (dd == 0) { c->lo.sw[i] = s->sw[i] < 0 ? 1 : -1; c->hi.sw[i] = s->sw[i]; }
            else { c->lo.sw[i] = s->sw[i] / dd; c->hi.sw[i] = s->sw[i] % dd; }
        }
        break;
    default:
        mmi_unimpl(op);
        break;
    }
    *d = r;
}
#undef sat32
#undef sat16
#undef sat8
#undef usat32
#undef usat16
#undef usat8
#endif
