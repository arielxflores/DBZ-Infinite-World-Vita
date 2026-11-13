/*
 * The game's bone hierarchy and software skinning (guest 0x139150 and its helper 0x139560), natively
 * (config/hle.txt). The guest code walks the scene graph of a model: per node a world matrix in VF28-31 (columns)
 * made from the parent's and the node's local transform (a matrix, or a quaternion and a translation, or for the
 * skinned nodes a blend of the two), and for the skinned nodes the vertices bound to each bone transformed by it and
 * written out (positions, and normals for the first kind), each to the address its position's w holds. It is a
 * fifth of the game thread's time in a fight, recompiled: every VU0 operation reads and writes its registers in
 * memory. Here the registers are C locals and the operations the recompiler's own (iwcpu.h), in the same order, so
 * the results are the ones the recompiled code gives.
 *
 * What it leaves behind as the guest code would: the memory it writes (the vertices), s0 (the list of local
 * transforms, one word per node, read in walk order), VF28-31 (restored to the caller's), a0 = 0. Not kept: the
 * other VU0 registers it uses as scratch, the guest stack and matrix stack words (the caller reads neither).
 *
 * IW_SKIN_CHECK=n (PC): the first n top-level calls run both this and the recompiled function from the same state
 * and compare main memory and the registers above.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"

#define UNC 0x20000000u   /* t9: the uncached mirror the outputs go through */

typedef struct { VV c[4]; } Mat;   /* VF28-31 */

/* acc = c0 * v.x + c1 * v.y + c2 * v.z as mulax / madday / maddz (the last into a register) */
static inline VV m3(const Mat *M, VV v) {
    VV a = VMULB(M->c[0], v, 0);
    a = VMADDB(a, M->c[1], v, 1);
    return VMADDB(a, M->c[2], v, 2);
}
static inline float lane(VV v, int n) {
    float f[4];
    memcpy(f, &v, 16);
    return f[n];
}
static inline VV setlane(VV v, int n, float x) {
    float f[4];
    memcpy(f, &v, 16);
    f[n] = x;
    VV r;
    memcpy(&r, f, 16);
    return r;
}
static inline VV ld(uint8_t *m, uint32_t a) {
    Q q;
    LQ(m, a, &q);
    VV v;
    memcpy(&v, &q, 16);
    return v;
}
static inline void st(uint8_t *m, uint32_t a, VV v) {
    Q q;
    memcpy(&q, &v, 16);
    SQ(m, a, &q);
}
static const VV VF0 = {0.0f, 0.0f, 0.0f, 1.0f};
static const VM XYZ = {~0u, ~0u, ~0u, 0u};

/* 0x139560: the world matrix of a node given by a quaternion q and a translation t (in the parent's space) */
static void quat_node(Mat *M, VV q, VV t) {
    float x = lane(q, 0), y = lane(q, 1), z = lane(q, 2), w = lane(q, 3);
    float x2 = x + x, y2 = y + y, z2 = z + z;                       /* vf4 = q + q */
    VV acc = VMULB(M->c[0], t, 0);
    acc = VMADDB(acc, M->c[1], t, 1);
    acc = VMADDB(acc, M->c[2], t, 2);
    float v5x = x2 * w, v5y = y2 * w, v5z = z2 * w;                 /* vf5 = vf4 * q.w */
    float v6x = x2 * x, v6y = y2 * y, v6z = z2 * z;                 /* vf6 = vf4 * q */
    float v7y = y2 * x, v7z = z2 * x;                               /* vf7.yz = vf4.yz * q.x */
    float v8z = z2 * y;                                             /* vf8.z = vf4.z * q.y */
    M->c[3] = VMADDB(acc, M->c[3], VF0, 3);
    float v10w = (1.0f - v6y) - v6z;
    float v11y = v7y + v5z, v12z = v7z - v5y;
    float v13w = (1.0f - v6x) - v6z;
    float v14y = v7y - v5z, v15z = v8z + v5x;
    float v16w = (1.0f - v6x) - v6y;
    float v17y = v5y + v7z, v18z = v8z - v5x;
    VV r;
    acc = VMULS(M->c[1], v11y);
    acc = VMADDS(acc, M->c[2], v12z);
    VV c0 = VMADDS(acc, M->c[0], v10w);
    acc = VMULS(M->c[1], v13w);
    acc = VMADDS(acc, M->c[0], v14y);
    VV c1 = VMADDS(acc, M->c[2], v15z);
    acc = VMULS(M->c[0], v17y);
    acc = VMADDS(acc, M->c[2], v16w);
    VV c2 = VMADDS(acc, M->c[1], v18z);
    (void)r;
    M->c[0] = c0;
    M->c[1] = c1;
    M->c[2] = c2;
}

/* a node with a local matrix (rows at a1, scale at a1 + 96); trans: added to its translation row first (0x1391ac)
   or not (0x1394c0); scale_bc: the scale's components broadcast per column (mulx / muly / mulz) or lane by lane */
static void matrix_node(uint8_t *m, Mat *M, uint32_t a1, VV vf8, int trans, int scale_bc) {
    VV r1 = ld(m, a1), r2 = ld(m, a1 + 16), r3 = ld(m, a1 + 32), r4 = ld(m, a1 + 48);
    VV v5 = m3(M, r1);
    if (trans)
        r4 = VSEL(XYZ, VADD(r4, vf8), r4);
    VV v6 = m3(M, r2);
    VV sc = ld(m, a1 + 96);
    VV v7 = m3(M, r3);
    VV acc = VMULB(M->c[0], r4, 0);
    acc = VMADDB(acc, M->c[1], r4, 1);
    acc = VMADDB(acc, M->c[2], r4, 2);
    M->c[3] = trans ? VMADDB(acc, M->c[3], r4, 3) : VMADDB(acc, M->c[3], VF0, 3);
    if (scale_bc) {
        M->c[0] = VMULB(v5, sc, 0);
        M->c[1] = VMULB(v6, sc, 1);
        M->c[2] = VMULB(v7, sc, 2);
    } else {
        M->c[0] = VMUL(v5, sc);
        M->c[1] = VMUL(v6, sc);
        M->c[2] = VMUL(v7, sc);
    }
}

/* the vertices of one bone group (0x139334): t1 position + normal pairs at t2, t4 positions at t5 */
volatile uint32_t g_skin_verts, g_skin_groups;   /* (counted for the perf report) */
#ifndef PLATFORM_VITA
uint16_t *g_skin_mark;   /* IW_HFP_STATS (PC): per 256 bytes of main memory, the skinning count it was last written in */
static inline void skin_mark(uint32_t a) {
    if (g_skin_mark) g_skin_mark[(a & 0x1FFFFFF) >> 8] = (uint16_t)(g_skin_groups >> 6 | 1);
}
#else
#define skin_mark(a) ((void)0)
#endif
/* (where a vertex goes is read from its input this many vertices ahead and asked for, for writing: one vertex ahead
   was ~100 ns before the store, a third of the time main memory takes; IW_SKIN_PF, 4; IW_AB=skinpf: 1 ahead) */
static int s_skin_pf = -1;
static void skin_group(uint8_t *m, const Mat *M, uint32_t a3) {
    uint32_t t1 = LW(m, a3 + 4), t2 = LW(m, a3 + 8), t4 = LW(m, a3 + 12), t5 = LW(m, a3 + 16);
    g_skin_verts += t1 + t4;
    g_skin_groups++;
    VV base = VMULB(M->c[3], VF0, 3);   /* mulaw acc, vf31, vf00 */
    if (__builtin_expect(s_skin_pf < 0, 0)) {
        const char *e = getenv("IW_SKIN_PF");
        s_skin_pf = e ? atoi(e) : 4;
        if (s_skin_pf < 1) s_skin_pf = 1;
        if (s_skin_pf > 7) s_skin_pf = 7;
    }
    extern volatile uint32_t g_ab_mask;
    uint32_t pfd = (g_ab_mask & 1024u) ? 1u : (uint32_t)s_skin_pf;
    /* (prefetching: the inputs a few vertices on, and where the vertices pfd on go, for writing: the vertices are a
       fifth of the game thread's fight, which starts each picture alone, the draw thread waiting for its packets) */
    if (pfd > 1)   /* (the first ones' places, before the loop asks for those pfd on) */
        for (uint32_t k = 1; k < pfd && k < t1; k++)
            __builtin_prefetch(m + ((LW(m, t2 + 32 * k + 12) | UNC) & (IW_RAM_SIZE - 1u)), 1);
    /* (the matrix in registers, the vertices read and written where they are when the whole group's inputs and
       each output lie in main memory: the helpers went through a quadword on the stack each way, and the matrix was
       read again each vertex, the compiler not knowing the stores leave it alone; the same operations in the same
       order: the same results) */
    const VV c0 = M->c[0], c1 = M->c[1], c2 = M->c[2];
    int fast1 = !(t2 & 15u) && t2 < IW_RAM_SIZE && t1 <= (IW_RAM_SIZE - t2) / 32u;
    for (; t1; t1--, t2 += 32) {
        if (t1 > pfd) {
            uint32_t na = (LW(m, t2 + 32 * pfd + 12) | UNC) & (IW_RAM_SIZE - 1u);
            __builtin_prefetch(m + na, 1);
            __builtin_prefetch(m + ((t2 + 256) & (IW_RAM_SIZE - 1u)));
        } else if (t1 > 1)
            __builtin_prefetch(m + ((t2 + 256) & (IW_RAM_SIZE - 1u)));
        VV p, n;
        uint32_t at;
        if (fast1) {
            p = VLD(m + t2);
            n = VLD(m + t2 + 16);
            at = LWr(m, t2 + 12) | UNC;
        } else {
            p = ld(m, t2);
            n = ld(m, t2 + 16);
            at = LW(m, t2 + 12) | UNC;
        }
        VV a = VMADDB(base, c0, p, 0);
        a = VMADDB(a, c1, p, 1);
        VV op = VMADDB(a, c2, p, 2);
        a = VSEL(XYZ, VMULB(c0, n, 0), a);   /* mulax.xyz acc: w carried over from the position */
        a = VMADDB(a, c1, n, 1);
        VV on = VMADDB(a, c2, n, 2);
        uint32_t u = IW_UCAB(at & ~15u);
        if (u <= IW_RAM_SIZE - 32u) {
            VST(m + u, op);
            VST(m + u + 16, on);
        } else {
            st(m, at, op);
            st(m, at + 16, on);
        }
        skin_mark(at);
    }
    if (pfd > 1)
        for (uint32_t k = 1; k < pfd && k < t4; k++)
            __builtin_prefetch(m + ((LW(m, t5 + 16 * k + 12) | UNC) & (IW_RAM_SIZE - 1u)), 1);
    int fast4 = !(t5 & 15u) && t5 < IW_RAM_SIZE && t4 <= (IW_RAM_SIZE - t5) / 16u;
    for (; t4; t4--, t5 += 16) {
        if (t4 > pfd) {
            uint32_t na = (LW(m, t5 + 16 * pfd + 12) | UNC) & (IW_RAM_SIZE - 1u);
            __builtin_prefetch(m + na, 1);
            __builtin_prefetch(m + ((t5 + 256) & (IW_RAM_SIZE - 1u)));
        } else if (t4 > 1)
            __builtin_prefetch(m + ((t5 + 256) & (IW_RAM_SIZE - 1u)));
        VV p;
        uint32_t at;
        if (fast4) {
            p = VLD(m + t5);
            at = LWr(m, t5 + 12) | UNC;
        } else {
            p = ld(m, t5);
            at = LW(m, t5 + 12) | UNC;
        }
        VV a = VMADDB(base, c0, p, 0);
        a = VMADDB(a, c1, p, 1);
        VV r = VMADDB(a, c2, p, 2);
        uint32_t u = IW_UCAB(at & ~15u);
        if (u <= IW_RAM_SIZE - 16u)
            VST(m + u, r);
        else
            st(m, at, r);
        skin_mark(at);
    }
}

/* 0x139150: a chain of sibling nodes from a0 and everything below them; M: the parent's world matrix (VF28-31),
   left as it came */
static void chain(uint8_t *m, uint32_t a0, uint32_t *s0, Mat *M, uint32_t gp) {
    const Mat P = *M;
    for (;;) {
        uint32_t a2 = LW(m, a0 + 52), a1 = LW(m, *s0);
        *s0 += 4;
        VV vf8 = ld(m, a0 + 16);
        uint32_t a3 = a2 ? LW(m, a2 + 8) : 0;
        if (a3) {
            /* skinned (0x139208) */
            if (!a1)
                a1 = LW(m, gp - 32688);
            VV acc = VMULB(M->c[0], vf8, 0);
            acc = VMADDB(acc, M->c[1], vf8, 1);
            acc = VMADDB(acc, M->c[2], vf8, 2);
            M->c[3] = VMADDB(acc, M->c[3], vf8, 3);
            uint32_t t0 = LW(m, a3 + 12);
            a3 += 16;
            const Mat S = *M;   /* vf24-27 */
            for (; t0; t0--, a3 += 32) {
                float f12 = LWC1(m, a3);
                VV q = ld(m, a0), q2 = ld(m, a1 + 64), wv = ld(m, a3);
                if (f12 == 1.0f) {
                    VV r1 = ld(m, a1), r2 = ld(m, a1 + 16), r3 = ld(m, a1 + 32), r4 = ld(m, a1 + 48);
                    VV v5 = m3(M, r1);
                    VV sc = ld(m, a1 + 96);
                    VV v6 = m3(M, r2);
                    VV v7 = m3(M, r3);
                    acc = VMULB(M->c[0], r4, 0);
                    acc = VMADDB(acc, M->c[1], r4, 1);
                    acc = VMADDB(acc, M->c[2], r4, 2);
                    M->c[3] = VMADDB(acc, M->c[3], r4, 3);
                    M->c[0] = VMULB(v5, sc, 0);
                    M->c[1] = VMULB(v6, sc, 1);
                    M->c[2] = VMULB(v7, sc, 2);
                } else {
                    /* the node's quaternion blended towards the animation's by the weight (signs aligned),
                       normalised */
                    VV v3 = VMUL(q, q2);
                    float dot = ((lane(v3, 0) + lane(v3, 1)) + 1.0f * lane(v3, 2)) + 1.0f * lane(v3, 3);
                    float w1 = 1.0f - lane(wv, 0);
                    VV a = VMULS(q, w1);
                    if (!(F2I(dot) & 0x80000000u))
                        q = VMADDB(a, q2, wv, 0);
                    else
                        q = VMSUBB(a, q2, wv, 0);
                    VV v2 = VMUL(q, q);
                    float len = ((lane(v2, 0) + lane(v2, 1)) + 1.0f * lane(v2, 2)) + 1.0f * lane(v2, 3);
                    float qr = FRSQRT(1.0f, len);
                    if (F2I(len) != 0)
                        q = VMULS(q, qr);
                    VV sc = ld(m, a1 + 96);
                    VV t = ld(m, a1 + 48);
                    quat_node(M, q, t);
                    M->c[0] = VSEL(XYZ, VMULB(M->c[0], sc, 0), M->c[0]);
                    M->c[1] = VSEL(XYZ, VMULB(M->c[1], sc, 1), M->c[1]);
                    M->c[2] = VSEL(XYZ, VMULB(M->c[2], sc, 2), M->c[2]);
                }
                skin_group(m, M, a3);
                *M = S;
            }
            matrix_node(m, M, a1, vf8, 0, 1);
        } else if (!a1) {
            quat_node(M, ld(m, a0), ld(m, a0 + 16));
        } else {
            matrix_node(m, M, a1, vf8, 1, 0);
        }
        uint32_t child = LW(m, a0 + 56);
        if (child)
            chain(m, child, s0, M, gp);
        a0 = LW(m, a0 + 60);
        *M = P;
        if (!a0)
            break;
    }
}

volatile uint64_t g_skin_us;   /* (the perf report's tasks line: the skinning's time and calls) */
volatile uint32_t g_skin_calls;
static int s_orig = 0;   /* (IW_SKIN_CHECK: the recompiled code's run, its recursive calls included) */
void F_00139150(CPU *restrict c, uint8_t *restrict m);

static void native(CPU *restrict c, uint8_t *restrict m) {
    Mat M;
    for (int i = 0; i < 4; i++)
        M.c[i] = VLD(&c->vf[28 + i]);
    uint32_t s0 = c->r[16].w[0];
    chain(m, c->r[4].w[0], &s0, &M, c->r[28].w[0]);
    c->r[16].w[0] = s0;
    c->r[16].w[1] = SX(s0);
    c->r[4].w[0] = 0;
    c->r[4].w[1] = 0;
    c->r[2].w[1] = SX(c->r[2].w[0]);   /* (v0 sign-extended, as the guest code leaves it) */
    for (int i = 0; i < 4; i++)
        VST(&c->vf[28 + i], M.c[i]);
}

void hle_skin_tree(CPU *restrict c, uint8_t *restrict m) {
    IW_FN_ENTER(c, 0x139150u);
#ifndef PLATFORM_VITA
    if (s_orig) {
        F_00139150(c, m);
        IW_FN_LEAVE(c);
        return;
    }
    static int checks = -1;
    if (checks < 0)
        checks = getenv("IW_SKIN_CHECK") ? atoi(getenv("IW_SKIN_CHECK")) : 0;
    if (checks > 0) {
        checks--;
        static uint8_t *ram0, *ramA;
        static CPU c0, cA;
        if (!ram0) { ram0 = malloc(IW_RAM_SIZE); ramA = malloc(IW_RAM_SIZE); }
        memcpy(ram0, m, IW_RAM_SIZE);
        memcpy(&c0, c, sizeof c0);
        native(c, m);
        memcpy(ramA, m, IW_RAM_SIZE);
        memcpy(&cA, c, sizeof cA);
        memcpy(m, ram0, IW_RAM_SIZE);
        memcpy(c, &c0, sizeof c0);
        s_orig = 1;
        F_00139150(c, m);
        s_orig = 0;
        /* main memory, except the guest stack and matrix stack the recompiled code wrote (below sp; above s1) */
        uint32_t sp = c0.r[29].w[0] & (IW_RAM_SIZE - 1), s1 = c0.r[17].w[0] & (IW_RAM_SIZE - 1);
        unsigned diffs = 0, first = 0, maxrel = 0;
        for (uint32_t a = 0; a < IW_RAM_SIZE; a += 4) {
            if ((a >= sp - 0x4000 && a < sp) || (a >= s1 && a < s1 + 0x4000))
                continue;
            uint32_t x, y;
            memcpy(&x, ramA + a, 4);
            memcpy(&y, m + a, 4);
            if (x != y) {
                if (diffs < 24 && checks % 50 == 0)
                    rt_log("skin check:   %08x: native %08x (%g) recompiled %08x (%g)", a, x, I2F(x), y, I2F(y));
                if (!diffs++) first = a;
                float fx = I2F(x), fy = I2F(y);
                float d = fx > fy ? fx - fy : fy - fx, s = (fx > 0 ? fx : -fx) + 1e-6f;
                unsigned rel = (unsigned)(d / s * 1e6f);
                if (rel > maxrel) maxrel = rel;
            }
        }
        int regs = memcmp(&cA.vf[28], &c->vf[28], 64) != 0 || cA.r[16].w[0] != c->r[16].w[0];
        rt_log("skin check: %u words differ (first at %08x, largest relative difference %u ppm)%s, s0 %08x / %08x (from %08x; a0 %08x s1 %08x ra %08x pc %08x)", diffs, first,
               maxrel, regs ? ", registers differ" : "", cA.r[16].w[0], c->r[16].w[0], c0.r[16].w[0], c0.r[4].w[0], c0.r[17].w[0], c0.r[31].w[0], c0.pc);
        IW_FN_LEAVE(c);
        return;
    }
#endif
    uint64_t t0 = rt_now_us();
    native(c, m);
    g_skin_us += rt_now_us() - t0;
    g_skin_calls++;
    IW_FN_LEAVE(c);
}
