/* (build 241) Skel_ApplyParentChainMatrices (0x262970) native: the game thread's second-hottest function in a fight
 * (r238e: 6.3% of its samples). It brings VU0's matrix (vf28 - vf31) down a bone's chain of parents (node +0x40), from
 * the root to the bone: for each one its offset (node +0x10) through the matrix into vf31, then the matrix times the
 * bone's own (the table's entry for node +0x48, the table at a0 + 8) or, without one, its rotation from its quaternion
 * (node +0x00 .. +0x0c: FUN_0013cbb0 / FUN_0013cbd0). The game's code recurses four parents at a time and keeps every
 * VU0 value in its register file (memory, recompiled); here the chain is walked once into a list and done from the
 * root in a loop with the matrix in NEON registers, every operation the recompiled code's own (the same macros, in
 * the same order, so the same results bit for bit). What it leaves in the scratch registers (vf1 - vf7, the
 * accumulator, f0 - f19, facc, fcond, r2, r12 - r14) is left as the game's code leaves it.
 *
 * IW_NATIVE_SKEL=0: the recompiled code. PC: IW_SKEL_CHECK=N runs N calls both ways (the recompiled code, then the
 * native from the same registers) and compares every register it leaves (IW_SKEL_EVERY=k: one call in k). */
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "iwcpu.h"

void F_00262970(CPU *restrict c, uint8_t *restrict m);

typedef struct {
    VV v1, v2, v3, v4, v5, v6, v7, acc;
    float f[20], facc;
    uint32_t fcond, r2, r12, r13, r14;
    int fdone;   /* (FUN_0013cbd0 ran: the f registers and r12 - r14 are its) */
} Scratch;

static inline VV q_ld(uint8_t *m, uint32_t a) {
    Q q;
    LQ(m, a, &q);
    return VLD(&q);
}

/* the bone's own matrix (FUN_00136060): M = M * mat */
static inline void mat_mul(uint8_t *m, uint32_t mat, VV *m28, VV *m29, VV *m30, VV *m31, Scratch *s) {
    s->v1 = q_ld(m, mat);
    s->v2 = q_ld(m, mat + 0x10u);
    s->v3 = q_ld(m, mat + 0x20u);
    s->v4 = q_ld(m, mat + 0x30u);
    VV a;
    a = VMULB(*m28, s->v1, 0); a = VMADDB(a, *m29, s->v1, 1); a = VMADDB(a, *m30, s->v1, 2); s->v5 = VMADDB(a, *m31, s->v1, 3);
    a = VMULB(*m28, s->v2, 0); a = VMADDB(a, *m29, s->v2, 1); a = VMADDB(a, *m30, s->v2, 2); s->v6 = VMADDB(a, *m31, s->v2, 3);
    a = VMULB(*m28, s->v3, 0); a = VMADDB(a, *m29, s->v3, 1); a = VMADDB(a, *m30, s->v3, 2); s->v7 = VMADDB(a, *m31, s->v3, 3);
    a = VMULB(*m28, s->v4, 0); a = VMADDB(a, *m29, s->v4, 1); a = VMADDB(a, *m30, s->v4, 2); *m31 = VMADDB(a, *m31, s->v4, 3);
    s->acc = a;
    *m28 = s->v5;
    *m29 = s->v6;
    *m30 = s->v7;
}

/* the bone's rotation from its quaternion (FUN_0013cbb0 -> FUN_0013cbd0 with a1 = 0): M = M * R */
static inline void quat_mul(uint8_t *m, uint32_t node, VV vf0, VV *m28, VV *m29, VV *m30, VV *m31, Scratch *s) {
    float f0 = LWC1(m, node), f1 = LWC1(m, node + 0x4u), f2 = LWC1(m, node + 0x8u), f3 = LWC1(m, node + 0xcu);
    float f4, f5, f6, f7, f8, f9, f10, f11, f12, f13, f14, f15, f16, f17, f18, f19, facc;
    uint32_t fcond;
    f5 = s->f[5];
    facc = f0 * f0;
    facc = facc + f1 * f1;
    facc = facc + f2 * f2;
    f4 = facc + f3 * f3;
    f5 = f5 - f5;
    f16 = I2F(0x3f800000u);
    fcond = f4 <= f5;
    if (fcond) {
        f17 = f5;
    } else {
        f17 = f16 + f16;
        f17 = FDIV(f17, f4);
    }
    f4 = f0 * f17;
    f5 = f1 * f17;
    f6 = f2 * f17;
    f7 = f3 * f4;
    f8 = f3 * f5;
    f9 = f3 * f6;
    f10 = f0 * f4;
    f11 = f1 * f5;
    f12 = f2 * f6;
    f13 = f0 * f5;
    f14 = f0 * f6;
    f15 = f1 * f6;
    VV zero = {0.0f, 0.0f, 0.0f, 0.0f}, v5, v6, v7, v1, v2, v3;
    uint32_t r12, r13, r14;
    f17 = f16 - f11;
    f17 = f17 - f12;
    r12 = F2I(f17);
    v1 = zero; v1[0] = I2F(r12);
    f17 = f13 + f9;
    r12 = F2I(f17);
    v5 = zero; v5[0] = I2F(r12);
    f17 = f14 - f8;
    r12 = F2I(f17);
    v6 = zero; v6[0] = I2F(r12);
    v7 = zero;
    v1 = VSEL(VMASK(0, 1, 0, 0), VADD(vf0, VBC(v5, 0)), v1);
    v1 = VSEL(VMASK(0, 0, 1, 0), VADD(vf0, VBC(v6, 0)), v1);
    v1 = VSEL(VMASK(0, 0, 0, 1), VMULB(vf0, v7, 0), v1);
    f18 = f13 - f9;
    r13 = F2I(f18);
    v2 = zero; v2[0] = I2F(r13);
    f18 = f16 - f10;
    f18 = f18 - f12;
    r13 = F2I(f18);
    v5 = zero; v5[0] = I2F(r13);
    f18 = f15 + f7;
    r13 = F2I(f18);
    v6 = zero; v6[0] = I2F(r13);
    v2 = VSEL(VMASK(0, 1, 0, 0), VADD(vf0, VBC(v5, 0)), v2);
    v2 = VSEL(VMASK(0, 0, 1, 0), VADD(vf0, VBC(v6, 0)), v2);
    v2 = VSEL(VMASK(0, 0, 0, 1), VMULB(vf0, v7, 0), v2);
    f19 = f14 + f8;
    r14 = F2I(f19);
    v3 = zero; v3[0] = I2F(r14);
    f19 = f15 - f7;
    r14 = F2I(f19);
    v5 = zero; v5[0] = I2F(r14);
    f19 = f16 - f10;
    f19 = f19 - f11;
    r14 = F2I(f19);
    v6 = zero; v6[0] = I2F(r14);
    v3 = VSEL(VMASK(0, 1, 0, 0), VADD(vf0, VBC(v5, 0)), v3);
    v3 = VSEL(VMASK(0, 0, 1, 0), VADD(vf0, VBC(v6, 0)), v3);
    v3 = VSEL(VMASK(0, 0, 0, 1), VMULB(vf0, v7, 0), v3);
    VV v4 = vf0, a;
    a = VMULB(*m28, v1, 0); a = VMADDB(a, *m29, v1, 1); a = VMADDB(a, *m30, v1, 2); v5 = VMADDB(a, *m31, v1, 3);
    a = VMULB(*m28, v2, 0); a = VMADDB(a, *m29, v2, 1); a = VMADDB(a, *m30, v2, 2); v6 = VMADDB(a, *m31, v2, 3);
    a = VMULB(*m28, v3, 0); a = VMADDB(a, *m29, v3, 1); a = VMADDB(a, *m30, v3, 2); v7 = VMADDB(a, *m31, v3, 3);
    a = VMULB(*m28, v4, 0); a = VMADDB(a, *m29, v4, 1); a = VMADDB(a, *m30, v4, 2); *m31 = VMADDB(a, *m31, vf0, 3);
    *m28 = v5;
    *m29 = v6;
    *m30 = v7;
    s->v1 = v1; s->v2 = v2; s->v3 = v3; s->v4 = v4; s->v5 = v5; s->v6 = v6; s->v7 = v7; s->acc = a;
    s->f[0] = f0; s->f[1] = f1; s->f[2] = f2; s->f[3] = f3; s->f[4] = f4; s->f[5] = f5; s->f[6] = f6; s->f[7] = f7;
    s->f[8] = f8; s->f[9] = f9; s->f[10] = f10; s->f[11] = f11; s->f[12] = f12; s->f[13] = f13; s->f[14] = f14;
    s->f[15] = f15; s->f[16] = f16; s->f[17] = f17; s->f[18] = f18; s->f[19] = f19;
    s->facc = facc;
    s->fcond = fcond;
    s->r12 = r12; s->r13 = r13; s->r14 = r14;
    s->r2 = 0x3f800000u;
    s->fdone = 1;
}

#define SK_DEPTH 64
/* 1: done; 0: not (a chain too deep: the recompiled code instead) */
static int skel_native(CPU *restrict c, uint8_t *restrict m) {
    uint32_t tab = c->r[4].w[0], chain[SK_DEPTH];
    int n = 0;
    for (uint32_t p = c->r[5].w[0]; p; p = LW(m, p + 0x40u)) {
        if (n == SK_DEPTH) return 0;
        chain[n++] = p;
    }
    VV vf0 = VLD(&c->vf[0]);
    VV m28 = VLD(&c->vf[28]), m29 = VLD(&c->vf[29]), m30 = VLD(&c->vf[30]), m31 = VLD(&c->vf[31]);
    Scratch s;
    s.fdone = 0;
    s.f[5] = c->f[5];
    s.v1 = VLD(&c->vf[1]);
    for (int k = n - 1; k >= 0; k--) {
        uint32_t node = chain[k];
        uint32_t r2 = (LH(m, node + 0x48u) << 2) + tab, mat = LW(m, r2 + 0x8u);
        VV v1 = q_ld(m, node + 0x10u), a;
        a = VMULB(m28, v1, 0); a = VMADDB(a, m29, v1, 1); a = VMADDB(a, m30, v1, 2); m31 = VMADDB(a, m31, vf0, 3);
        s.v1 = v1;
        s.acc = a;
        if (mat) {
            mat_mul(m, mat, &m28, &m29, &m30, &m31, &s);
            s.r2 = r2;
        } else {
            s.f[5] = s.fdone ? s.f[5] : c->f[5];
            quat_mul(m, node, vf0, &m28, &m29, &m30, &m31, &s);
        }
    }
    VST(&c->vf[28], m28); VST(&c->vf[29], m29); VST(&c->vf[30], m30); VST(&c->vf[31], m31);
    if (n) {
        VST(&c->vf[1], s.v1);
        VST(&c->vacc, s.acc);
        /* (vf2 - vf7: as the last bone's operation left them) */
        VST(&c->vf[2], s.v2); VST(&c->vf[3], s.v3); VST(&c->vf[4], s.v4);
        VST(&c->vf[5], s.v5); VST(&c->vf[6], s.v6); VST(&c->vf[7], s.v7);
        c->r[2].w[0] = s.r2;
        c->r[2].w[1] = (uint32_t)((int32_t)s.r2 >> 31);
    }
    if (s.fdone) {
        for (int k = 0; k < 20; k++) c->f[k] = s.f[k];
        c->facc = s.facc;
        c->fcond = s.fcond;
        c->r[12].w[0] = s.r12; c->r[12].w[1] = (uint32_t)((int32_t)s.r12 >> 31);
        c->r[13].w[0] = s.r13; c->r[13].w[1] = (uint32_t)((int32_t)s.r13 >> 31);
        c->r[14].w[0] = s.r14; c->r[14].w[1] = (uint32_t)((int32_t)s.r14 >> 31);
    }
    return 1;
}

static int s_on = -1;
#ifndef PLATFORM_VITA
static int s_checks, s_every = 1;
static uint32_t s_seen, s_checked, s_bad;
static int s_in_check;   /* (the recompiled run's own recursive calls: the recompiled code too) */
static void check(CPU *restrict c, uint8_t *restrict m) {
    static CPU c0, cA;
    memcpy(&c0, c, sizeof c0);
    s_in_check = 1;
    F_00262970(c, m);
    s_in_check = 0;
    memcpy(&cA, c, sizeof cA);
    memcpy(c, &c0, sizeof c0);
    if (!skel_native(c, m)) { memcpy(c, &cA, sizeof cA); return; }
    s_checked++;
    int bad = 0;
    for (int k = 1; k < 32; k++)
        if (memcmp(&c->vf[k], &cA.vf[k], 16)) {
            if (s_bad < 8) rt_log("skel check: call %u: vf%d native %08x %08x %08x %08x recompiled %08x %08x %08x %08x", s_checked, k,
                                  c->vf[k].w[0], c->vf[k].w[1], c->vf[k].w[2], c->vf[k].w[3], cA.vf[k].w[0], cA.vf[k].w[1], cA.vf[k].w[2], cA.vf[k].w[3]);
            bad |= k >= 28 ? 1 : 2;
        }
    if (memcmp(&c->vacc, &cA.vacc, 16)) bad |= 2;
    for (int k = 0; k < 20; k++)
        if (F2I(c->f[k]) != F2I(cA.f[k])) bad |= 4;
    if (c->r[2].w[0] != cA.r[2].w[0] || c->r[12].w[0] != cA.r[12].w[0] || c->r[13].w[0] != cA.r[13].w[0] || c->r[14].w[0] != cA.r[14].w[0]) bad |= 8;
    if (bad && s_bad++ < 8)
        rt_log("skel check: call %u differs (%d: 1 the matrix, 2 vf1-7 / acc, 4 f regs, 8 r2 / r12-14)", s_checked, bad);
    memcpy(c, &cA, sizeof cA);   /* (the game goes on with the recompiled code's result) */
    if (s_checked % 2000 == 0 || s_checks == 1) rt_log("skel check: %u calls, %u differed", s_checked, s_bad);
}
#endif

/* (config/hle.txt: every call of 0x262970) */
volatile uint32_t g_skel_calls;
void hle_skel_chain(CPU *restrict c, uint8_t *restrict m) {
    if (IW_UNLIKELY(s_on < 0)) {
        const char *e = getenv("IW_NATIVE_SKEL");
        s_on = !(e && atoi(e) == 0);
#ifndef PLATFORM_VITA
        s_checks = getenv("IW_SKEL_CHECK") ? atoi(getenv("IW_SKEL_CHECK")) : 0;
        s_every = getenv("IW_SKEL_EVERY") ? atoi(getenv("IW_SKEL_EVERY")) : 1;
        if (s_every < 1) s_every = 1;
#endif
        rt_log("bone chains (Skel_ApplyParentChainMatrices 0x262970) %s", s_on ? "native (IW_NATIVE_SKEL=0: the recompiled code)" : "the recompiled code (IW_NATIVE_SKEL=0)");
    }
    g_skel_calls++;
    extern volatile int g_ab_step;
    extern int g_ab_step_on;
    if (!s_on || (g_ab_step_on == 1 && g_ab_step)) {   /* (IW_AB_STEP=skel: every other step the recompiled code) */
        F_00262970(c, m);
        return;
    }
#ifndef PLATFORM_VITA
    if (s_in_check) {
        F_00262970(c, m);
        return;
    }
    if (s_checks > 0 && s_seen++ % (uint32_t)s_every == 0) {
        s_checks--;
        check(c, m);
        return;
    }
#endif
    if (!skel_native(c, m))
        F_00262970(c, m);
}
