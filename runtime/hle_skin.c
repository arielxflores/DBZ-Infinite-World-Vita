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

/* (gs.c's mirror) the 4 KB pages of main memory the skinning writes: never taken for still references */
uint8_t g_skin_pages[IW_RAM_SIZE >> 12];
/* (build 252: written only when not set yet. The marks are set once and never cleared, but were written for every
   vertex (~6500 a step), while the draw thread reads them (gs.c, gs_vu1.c: the still references, the arena's strips)
   on core 1: each write took the line away from the draw thread's cache and waited for it, the same value or not.
   r244a-r251: ~930 ns a vertex in the fight whatever the prefetch or the stores, ~300 before it) */
static inline void skin_page_mark(uint32_t a) {
    uint8_t *p = &g_skin_pages[(IW_UCAB(a) & (IW_RAM_SIZE - 1u)) >> 12];
    if (__builtin_expect(!*p, 0))
        *p = 1;
}
/* the vertices of one bone group (0x139334): t1 position + normal pairs at t2, t4 positions at t5 */
volatile uint32_t g_skin_verts, g_skin_groups;   /* (counted for the perf report) */
#ifndef PLATFORM_VITA
uint16_t *g_skin_mark;   /* IW_HFP_STATS (PC): per 256 bytes of main memory, the skinning count it was last written in */
static uint32_t s_skin_lo = ~0u, s_skin_hi;   /* (IW_SKIN_PAR_CHECK: where the in-order run wrote) */
static int s_skin_span;
static inline void skin_page_mark(uint32_t a);
static inline void skin_mark(uint32_t a) {
    skin_page_mark(a);
    if (g_skin_mark) g_skin_mark[(a & 0x1FFFFFF) >> 8] = (uint16_t)(g_skin_groups >> 6 | 1);
    if (s_skin_span) {
        uint32_t u = IW_UCAB(a & ~15u);
        if (u < s_skin_lo) s_skin_lo = u;
        if (u + 32 > s_skin_hi) s_skin_hi = u + 32;
    }
}
#else
#define skin_mark(a) skin_page_mark(a)
#endif
/* (where a vertex goes is read from its input this many vertices ahead and asked for, for writing: one vertex ahead
   was ~100 ns before the store, a third of the time main memory takes; IW_SKIN_PF, 4; IW_AB=skinpf: 1 ahead)
   (build 244: r242d, the helper on core 0 ~3.3 ms a step for ~6500 vertices, 60% of its samples on the instruction
   after the vertex's two stores: the place asked for 4 ahead not there yet. Up to 32 ahead now, the inputs asked for
   twice as far ahead (at least 256 bytes on, as before); IW_AB_STEP=skinpf: IW_SKIN_PF_B (8) every other step, the
   two halves' time a vertex in the decimation's report) */
static int s_skin_pf = -1, s_skin_pf_b = 8, s_skin_at_b;
/* (build 245) a vertex's place (its input's fourth word) read by the core's own load: the compiler took it out of the
   vector the input was loaded into (vmov r, d[1]), and on the Cortex-A9 a move from NEON to the core waits for the
   NEON unit's queue, every vertex: IW_SKIN_AT=1 (or the B half of IW_AB_STEP=skinpf with IW_SKIN_AT_B=1) */
static inline uint32_t ldr_core(const uint8_t *p) {
#if defined(__arm__)
    uint32_t v;
    __asm__("ldr %0, %1" : "=r"(v) : "m"(*(const uint32_t *)p));
    return v;
#else
    return *(const uint32_t *)p;
#endif
}
static int s_skin_at = -1;
/* (build 250) the vertices written by the core's own block stores (LDM / STM through a slot on the stack), not by NEON:
   the Vita's own start-up figures (plat_vita.c) put a NEON copy between memory not in the cache at 136 MB/s against
   memcpy's 1495; the vertices' places are such memory. Each vertex's results go into a stack slot with NEON (in the
   first-level cache), and the vertex before's slot is copied out by the core a vertex later (the NEON stores drained
   meanwhile): IW_SKIN_STM=2 (1: each vertex copied out at once, the stores in the same order as NEON's), or the B
   half of IW_AB_STEP=skinpf with IW_SKIN_STM_B=1 / 2 */
static int s_skin_stm = -1, s_skin_stm_b;
/* (build 251) the vertices' places asked for by a read prefetch (PLD), not for writing (PLDW): r244a/b and r250a, the
   distance and the store kind made no difference (~930 ns a vertex), as if PLDW did nothing on the Vita's A9 and each
   vertex's stores waited for its line from memory. IW_SKIN_PLD=1, or IW_SKIN_PLD_B=1 (the A/B by steps' B half) */
static int s_skin_pld, s_skin_pld_b;
static inline void touch_line(const uint8_t *p) {   /* (IW_SKIN_PLD=2: a load whose result goes unused: the A9 goes on past it) */
#if defined(__arm__)
    uint32_t v;
    __asm__ volatile("ldr %0, [%1]" : "=r"(v) : "r"(p));
#else
    (void)p;
#endif
}
#define PF_OUT(p) do { if (pld == 2) touch_line(p); else if (pld) __builtin_prefetch((p), 0); else __builtin_prefetch((p), 1); } while (0)
static inline void copy16_core(uint8_t *d, const void *s) {
#if defined(__arm__)
    __asm__ volatile("ldm %1, {r0, r1, r2, r3}\n\tstm %0, {r0, r1, r2, r3}" : : "r"(d), "r"(s) : "r0", "r1", "r2", "r3", "memory");
#else
    memcpy(d, s, 16);
#endif
}
static inline void copy32_core(uint8_t *d, const void *s) {
#if defined(__arm__)
    __asm__ volatile("ldm %1, {r0, r1, r2, r3}\n\tstm %0, {r0, r1, r2, r3}\n\t"
                     "ldrd r0, r1, [%1, #16]\n\tldrd r2, r3, [%1, #24]\n\tstrd r0, r1, [%0, #16]\n\tstrd r2, r3, [%0, #24]"
                     : : "r"(d), "r"(s) : "r0", "r1", "r2", "r3", "memory");
#else
    memcpy(d, s, 32);
#endif
}
static uint64_t s_pfab_us[2];
static uint32_t s_pfab_v[2];
/* (tasks.c's report) the A/B's two halves since the last call */
void hle_skin_ab_report(void) {
    rt_log("skinning: A/B by steps (IW_AB_STEP=skinpf): %d ahead%s%s %.1f ns a vertex (%u vertices), %d ahead%s%s %.1f ns a vertex (%u)",
           s_skin_pf, s_skin_at ? ", place by the core" : "", s_skin_stm == 1 ? ", core stores" : s_skin_stm ? ", core stores a vertex on" : s_skin_pld == 2 ? ", loads" : s_skin_pld ? ", PLD" : "", s_pfab_v[0] ? s_pfab_us[0] * 1000.0 / s_pfab_v[0] : 0.0, s_pfab_v[0],
           s_skin_pf_b, s_skin_at_b ? ", place by the core" : "", s_skin_stm_b == 1 ? ", core stores" : s_skin_stm_b ? ", core stores a vertex on" : s_skin_pld_b == 2 ? ", loads" : s_skin_pld_b ? ", PLD" : "", s_pfab_v[1] ? s_pfab_us[1] * 1000.0 / s_pfab_v[1] : 0.0, s_pfab_v[1]);
    memset(s_pfab_us, 0, sizeof s_pfab_us);
    memset(s_pfab_v, 0, sizeof s_pfab_v);
}
/* (build 218, gs_vu1.c's skinned strips' arena) per 4 KB page of main memory, per quadword: the vertex's place in the arena
   whose position goes there (~0: none), or NULL; the step whose skinning last wrote a page into the arena */
extern uint32_t *volatile g_ska_tab[];
extern uint32_t *volatile g_ska_vst[4];
static inline void ska_put(uint8_t *ska, uint32_t p, uint32_t u, VV a, const VV *b) {
    /* (build 253: relaxed, the group's one acquire fence before its vertices (skin_group_): an acquire load is a DMB on
       the A9, which waits for the stores before it, the vertex's two just made, at every vertex of an arena's group;
       the table's own words then read through the pointer, an address dependency the core keeps in order) */
    uint32_t *t = __atomic_load_n(&g_ska_tab[u >> 12], __ATOMIC_RELAXED);
    if (!t)
        return;
    uint32_t vi = __atomic_load_n(&t[(u & 4095u) >> 4], __ATOMIC_RELAXED);
    if (vi == ~0u)
        return;
    VST(ska + 48u * vi, a);
    if (b)
        VST(ska + 48u * vi + 16u, *b);
    g_ska_vst[p & 3u][vi] = p;
}
static void skin_group_(uint8_t *m, const Mat *M, uint32_t a3, uint8_t *ska, uint32_t skp);
static inline void skin_group(uint8_t *m, const Mat *M, uint32_t a3) { skin_group_(m, M, a3, NULL, 0); }
static void skin_group_(uint8_t *m, const Mat *M, uint32_t a3, uint8_t *ska, uint32_t skp) {
    uint32_t t1 = LW(m, a3 + 4), t2 = LW(m, a3 + 8), t4 = LW(m, a3 + 12), t5 = LW(m, a3 + 16);
    __atomic_fetch_add(&g_skin_verts, t1 + t4, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_skin_groups, 1, __ATOMIC_RELAXED);
    VV base = VMULB(M->c[3], VF0, 3);   /* mulaw acc, vf31, vf00 */
    if (__builtin_expect(s_skin_pf < 0, 0)) {
        const char *e = getenv("IW_SKIN_PF");
        int v = e ? atoi(e) : 4;
        s_skin_pf_b = getenv("IW_SKIN_PF_B") ? atoi(getenv("IW_SKIN_PF_B")) : 8;
        if (s_skin_pf_b < 1) s_skin_pf_b = 1;
        if (s_skin_pf_b > 32) s_skin_pf_b = 32;
        s_skin_pf = v < 1 ? 1 : v > 32 ? 32 : v;
        s_skin_at = getenv("IW_SKIN_AT") ? atoi(getenv("IW_SKIN_AT")) != 0 : 0;
        s_skin_stm = getenv("IW_SKIN_STM") ? atoi(getenv("IW_SKIN_STM")) : 0;
        s_skin_stm_b = getenv("IW_SKIN_STM_B") ? atoi(getenv("IW_SKIN_STM_B")) : 0;
        s_skin_pld = getenv("IW_SKIN_PLD") ? atoi(getenv("IW_SKIN_PLD")) : 0;
        s_skin_pld_b = getenv("IW_SKIN_PLD_B") ? atoi(getenv("IW_SKIN_PLD_B")) : 0;
        s_skin_at_b = getenv("IW_SKIN_AT_B") ? atoi(getenv("IW_SKIN_AT_B")) != 0 : 0;
    }
    extern volatile uint32_t g_ab_mask;
    extern volatile int g_ab_step;
    extern int g_ab_step_on;
    const int ab = g_ab_step_on == 2;
    const int half = ab && g_ab_step;
    const uint64_t ab_t0 = ab ? rt_now_us() : 0;
    const uint32_t nverts = t1 + t4;
    uint32_t pfd = (g_ab_mask & 1024u) ? 1u : (uint32_t)(half ? s_skin_pf_b : s_skin_pf);
    const int core_at = half ? s_skin_at_b : s_skin_at;
    const int stm = half ? s_skin_stm_b : s_skin_stm;
    const int pld = half ? s_skin_pld_b : s_skin_pld;
    VV slot[2][2] __attribute__((aligned(32)));   /* (stm: two vertices' results, the one written last copied out a vertex on) */
    uint32_t pend_u = ~0u;
    int ps = 0;
    /* (the inputs asked for this far on: twice the places' distance, at least 256 bytes as before) */
    const uint32_t in1 = 64u * pfd > 256u ? 64u * pfd : 256u, in4 = 32u * pfd > 256u ? 32u * pfd : 256u;
    /* (prefetching: the inputs a few vertices on, and where the vertices pfd on go, for writing: the vertices are a
       fifth of the game thread's fight, which starts each picture alone, the draw thread waiting for its packets) */
    if (pfd > 1)   /* (the first ones' places, before the loop asks for those pfd on) */
        for (uint32_t k = 1; k < pfd && k < t1; k++)
            PF_OUT(m + ((LW(m, t2 + 32 * k + 12) | UNC) & (IW_RAM_SIZE - 1u)));
    /* (the matrix in registers, the vertices read and written where they are when the whole group's inputs and
       each output lie in main memory: the helpers went through a quadword on the stack each way, and the matrix was
       read again each vertex, the compiler not knowing the stores leave it alone; the same operations in the same
       order: the same results) */
    const VV c0 = M->c[0], c1 = M->c[1], c2 = M->c[2];
    if (ska)
        __atomic_thread_fence(__ATOMIC_ACQUIRE);   /* (the arena's page tables made before this group: ska_put's loads relaxed) */
    int fast1 = !(t2 & 15u) && t2 < IW_RAM_SIZE && t1 <= (IW_RAM_SIZE - t2) / 32u;
    for (; t1; t1--, t2 += 32) {
        if (t1 > pfd) {
            uint32_t na = (LW(m, t2 + 32 * pfd + 12) | UNC) & (IW_RAM_SIZE - 1u);
            PF_OUT(m + na);
            __builtin_prefetch(m + ((t2 + in1) & (IW_RAM_SIZE - 1u)));
        } else if (t1 > 1)
            __builtin_prefetch(m + ((t2 + in1) & (IW_RAM_SIZE - 1u)));
        VV p, n;
        uint32_t at;
        if (fast1) {
            if (core_at) {
                at = ldr_core(m + t2 + 12) | UNC;
                p = VLD(m + t2);
                n = VLD(m + t2 + 16);
            } else {
                p = VLD(m + t2);
                n = VLD(m + t2 + 16);
                at = LWr(m, t2 + 12) | UNC;
            }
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
        if (u <= IW_RAM_SIZE - 32u && stm == 1) {
            VST((uint8_t *)slot[0], op);
            VST((uint8_t *)slot[0] + 16, on);
            copy32_core(m + u, slot[0]);
            if (ska)
                ska_put(ska, skp, u, op, &on);
        } else if (u <= IW_RAM_SIZE - 32u && stm) {
            VST((uint8_t *)slot[ps ^ 1], op);
            VST((uint8_t *)slot[ps ^ 1] + 16, on);
            if (pend_u != ~0u)
                copy32_core(m + pend_u, slot[ps]);
            ps ^= 1;
            pend_u = u;
            if (ska)
                ska_put(ska, skp, u, op, &on);
        } else if (u <= IW_RAM_SIZE - 32u) {
            VST(m + u, op);
            VST(m + u + 16, on);
            if (ska)
                ska_put(ska, skp, u, op, &on);
        } else {
            st(m, at, op);
            st(m, at + 16, on);
        }
        skin_mark(at);
    }
    if (pend_u != ~0u) {
        copy32_core(m + pend_u, slot[ps]);
        pend_u = ~0u;
    }
    if (pfd > 1)
        for (uint32_t k = 1; k < pfd && k < t4; k++)
            PF_OUT(m + ((LW(m, t5 + 16 * k + 12) | UNC) & (IW_RAM_SIZE - 1u)));
    int fast4 = !(t5 & 15u) && t5 < IW_RAM_SIZE && t4 <= (IW_RAM_SIZE - t5) / 16u;
    for (; t4; t4--, t5 += 16) {
        if (t4 > pfd) {
            uint32_t na = (LW(m, t5 + 16 * pfd + 12) | UNC) & (IW_RAM_SIZE - 1u);
            PF_OUT(m + na);
            __builtin_prefetch(m + ((t5 + in4) & (IW_RAM_SIZE - 1u)));
        } else if (t4 > 1)
            __builtin_prefetch(m + ((t5 + in4) & (IW_RAM_SIZE - 1u)));
        VV p;
        uint32_t at;
        if (fast4) {
            if (core_at) {
                at = ldr_core(m + t5 + 12) | UNC;
                p = VLD(m + t5);
            } else {
                p = VLD(m + t5);
                at = LWr(m, t5 + 12) | UNC;
            }
        } else {
            p = ld(m, t5);
            at = LW(m, t5 + 12) | UNC;
        }
        VV a = VMADDB(base, c0, p, 0);
        a = VMADDB(a, c1, p, 1);
        VV r = VMADDB(a, c2, p, 2);
        uint32_t u = IW_UCAB(at & ~15u);
        if (u <= IW_RAM_SIZE - 16u && stm == 1) {
            VST((uint8_t *)slot[0], r);
            copy16_core(m + u, slot[0]);
            if (ska)
                ska_put(ska, skp, u, r, NULL);
        } else if (u <= IW_RAM_SIZE - 16u && stm) {
            VST((uint8_t *)slot[ps ^ 1], r);
            if (pend_u != ~0u)
                copy16_core(m + pend_u, slot[ps]);
            ps ^= 1;
            pend_u = u;
            if (ska)
                ska_put(ska, skp, u, r, NULL);
        } else if (u <= IW_RAM_SIZE - 16u) {
            VST(m + u, r);
            if (ska)
                ska_put(ska, skp, u, r, NULL);
        } else
            st(m, at, r);
        skin_mark(at);
    }
    if (pend_u != ~0u)
        copy16_core(m + pend_u, slot[ps]);
    if (ab) {
        __atomic_fetch_add(&s_pfab_us[half], rt_now_us() - ab_t0, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s_pfab_v[half], nverts, __ATOMIC_RELAXED);
    }
}

/* ---- The bone groups' vertices on two cores (IW_SKIN_PAR=1, the default on the Vita; IW_AB=skinpar: not every
   other period). The walk (the matrices, in the guest's order) stays on the game's thread and notes each group with
   its matrix; then the game's thread and a helper on core 0 take the groups in turns from a counter till all are
   done, and the call returns only then. Each group writes vertices of its own (the same results, whichever core:
   IW_SKIN_PAR_CHECK=n on the PC compares with the groups done in order). ---- */
typedef struct { Mat M; uint32_t a3; uint32_t pad[3]; } SkinJob;
#define SKJ_MAX 1024
static SkinJob s_jobs[SKJ_MAX];
static uint32_t s_njobs;
static int s_collect;
static volatile uint32_t s_jnext, s_jdone, s_jn, s_jgen;   /* (s_jnext and s_jn: the batch's tag (its generation's low 16
                                                               bits) above the next group / the groups) */
static uint8_t *s_jm;
static PlatMutex *s_jmx;
static PlatCond *s_jcv;
volatile uint32_t g_skin_par_calls, g_skin_par_helped;   /* (the report: calls split, groups the helper did) */
/* (build 213) the groups of batch gen taken one at a time. A group is taken only by a compare-and-swap of the
   whole tagged counter, so only for the batch the taker knows: before, the helper read the batch's size, could be
   held off there (core 0's audio and render threads come first), the game's thread meanwhile did that batch alone and
   began the next, and the helper then counted on in the new batch with the old size: a group it took past the old
   size it left undone (the game's thread waited for it for ever: a fight frozen in its skinning, Vita3K's 212p
   attract run at 190 s), or one within the old size but past the new it did from the last batch's notes. */
static void skin_take(uint32_t gen, uint32_t *mine) {
    const uint32_t tag = (gen & 0xFFFFu) << 16;
    for (;;) {
        uint32_t v = __atomic_load_n(&s_jnext, __ATOMIC_ACQUIRE), jn = __atomic_load_n(&s_jn, __ATOMIC_ACQUIRE);
#ifdef IW_PC_DEBUG
        {   /* IW_SKIN_STRESS=n (PC): the taker held off here now and then (up to n us), as core 0's threads hold the helper
               off on the Vita: the race above made likely */
            static int st = -1;
            if (st < 0) st = getenv("IW_SKIN_STRESS") ? atoi(getenv("IW_SKIN_STRESS")) : 0;
            static __thread uint32_t r = 12345;
            r = r * 1103515245u + 12345u;
            if (st && (r >> 24) < 40)
                plat_sleep_us((r >> 8) % (uint32_t)st);
        }
#endif
        if ((v & 0xFFFF0000u) != tag || (jn & 0xFFFF0000u) != tag || (v & 0xFFFFu) >= (jn & 0xFFFFu))
            break;
        if (!__atomic_compare_exchange_n(&s_jnext, &v, v + 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            continue;
        uint32_t i = v & 0xFFFFu;
        skin_group(s_jm, &s_jobs[i].M, s_jobs[i].a3);
        (*mine)++;
        __atomic_fetch_add(&s_jdone, 1, __ATOMIC_ACQ_REL);
    }
}
/* ---- (build 217) The skinning left to run beside the game in fights (IW_SKIN_ASYNC=1, the default on the Vita;
   IW_AB=skasync: not every other period). r216a: the skinning 79 ms/s of the game's thread (8%, its groups half on
   the helper, the thread waiting for them). Now the walk (the matrices, in the guest's order) notes each group with
   its matrix in a ring and the call returns: the helper (core 0) does the groups while the game goes on, and the
   draw thread meets a fence in its queue (Q_SKINWAIT, gs.c) after the call's groups and before anything the game
   queues after the call (the transfers that send those vertices), where it takes whatever groups are left itself.
   The game's thread waits for (or does) the groups left before it next lets anything read or write those vertices:
   at the next skinning call of another step, at a drawn step's mirror copy (tasks.c), when the decimation ends, and
   before a read from the disc into main memory (gs_ram_will_write). A group is taken by a compare-and-swap of the
   ring's counter; each marks itself done (its number + 1 in its slot), and a waiter for the groups below n reads
   those marks, taking groups as it goes. Each group writes vertices of its own (the same results, whichever
   thread). Only where the draw thread runs on its own (IW_GS_THREAD) and the game's thread writes its queue (no
   copier). IW_SKIN_ASYNC_DELAY_US=n (PC): the helper waits n us before each turn (the fences and waits then do
   the groups). ---- */
#define SKR_N 4096u
typedef struct { Mat M; uint32_t a3; volatile uint32_t seq; uint32_t pad[2]; } SkinRJob;
static SkinRJob s_rj[SKR_N];
static uint32_t s_rprod, s_rstep = ~0u;          /* (the game's thread: groups noted; the step of its last call) */
static uint32_t s_skp, s_skc;                    /* (build 218: the skinning's step number, 1 on; the arena's copy + 1 its
                                                    groups write, 0: none) */
static volatile uint32_t s_rpub, s_rclaim, s_rlow;   /* (groups handed on, taken, known done below) */
static uint8_t *s_rm;
static int s_async = -1, s_async_delay;
volatile uint32_t g_skin_async_calls, g_skin_draw_helped, g_skin_game_helped, g_skin_draw_waits, g_skin_game_waits, g_skin_ska_off;
volatile uint64_t g_skin_draw_wait_us, g_skin_game_wait_us;
/* one group of the ring taken and done: 2; another thread took the one looked at: 1; none left to take: 0 */
extern uint8_t *gpu_ska_at(uint32_t c, uint32_t i);
static int ring_claim_one(void) {
    uint32_t c = __atomic_load_n(&s_rclaim, __ATOMIC_ACQUIRE);
    if (c == __atomic_load_n(&s_rpub, __ATOMIC_ACQUIRE))
        return 0;
    if (!__atomic_compare_exchange_n(&s_rclaim, &c, c + 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return 1;
    SkinRJob *j = &s_rj[c & (SKR_N - 1u)];
    uint8_t *ska = NULL;
    if (j->pad[1]) {
        ska = gpu_ska_at(j->pad[1] - 1u, 0);
    }
    skin_group_(s_rm, &j->M, j->a3, ska, j->pad[0]);
    __atomic_store_n(&j->seq, c + 1u, __ATOMIC_RELEASE);
    return 2;
}
/* the groups below target done (taking those left as it goes); who: 0 the game's (or another guest) thread, 1 the
   draw thread. A target past what was handed on (a replayed queue's fence) is what was handed on. */
void hle_skin_wait(uint32_t target, int who) {
    uint32_t pub = __atomic_load_n(&s_rpub, __ATOMIC_ACQUIRE);
    if ((int32_t)(target - pub) > 0)
        target = pub;
    uint32_t lo = __atomic_load_n(&s_rlow, __ATOMIC_ACQUIRE);
    if ((int32_t)(target - lo) <= 0)
        return;
    uint64_t t0 = 0;
    uint32_t helped = 0;
    int spin = 0;
    while ((int32_t)(target - lo) > 0) {
        if (__atomic_load_n(&s_rj[lo & (SKR_N - 1u)].seq, __ATOMIC_ACQUIRE) == lo + 1u) {
            lo++;
            continue;
        }
        if (!t0)
            t0 = rt_now_us();
        int r = ring_claim_one();
        if (r == 2) {
            helped++;
            continue;
        }
        if (r == 1)
            continue;
#if defined(__arm__)
        __asm__ volatile("yield");
#endif
        if (++spin > 20000) {   /* (the rest being done by others) */
            plat_sleep_us(20);
            spin = 0;
        }
    }
    uint32_t cur = __atomic_load_n(&s_rlow, __ATOMIC_RELAXED);
    while ((int32_t)(lo - cur) > 0 && !__atomic_compare_exchange_n(&s_rlow, &cur, lo, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        ;
    if (t0) {
        uint64_t dt = rt_now_us() - t0;
        if (who) {
            __atomic_fetch_add(&g_skin_draw_wait_us, dt, __ATOMIC_RELAXED);
            __atomic_fetch_add(&g_skin_draw_helped, helped, __ATOMIC_RELAXED);
            __atomic_fetch_add(&g_skin_draw_waits, 1, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&g_skin_game_wait_us, dt, __ATOMIC_RELAXED);
            __atomic_fetch_add(&g_skin_game_helped, helped, __ATOMIC_RELAXED);
            __atomic_fetch_add(&g_skin_game_waits, 1, __ATOMIC_RELAXED);
        }
    }
}
/* every group handed on done (any thread; at once when none is left) */
void hle_skin_sync(void) {
    hle_skin_wait(__atomic_load_n(&s_rpub, __ATOMIC_ACQUIRE), 0);
}
static void ring_publish(void) {
    __atomic_store_n(&s_rpub, s_rprod, __ATOMIC_RELEASE);
    plat_mutex_lock(s_jmx);
    plat_cond_broadcast(s_jcv);   /* (build 246: both helpers) */
    plat_mutex_unlock(s_jmx);
}
/* (chain, async) a group noted in the ring; the ring full: what is noted handed on, and room waited for */
static inline void ring_put(const Mat *M, uint32_t a3) {
    uint32_t i = s_rprod;
    if (i - __atomic_load_n(&s_rlow, __ATOMIC_ACQUIRE) >= SKR_N) {
        ring_publish();
        hle_skin_wait(i - SKR_N + 1u, 0);
    }
    SkinRJob *j = &s_rj[i & (SKR_N - 1u)];
    j->M = *M;
    j->a3 = a3;
    j->pad[0] = s_skp;
    j->pad[1] = s_skc;
    s_rprod = i + 1u;
}
int gs_defer_pending(void);
void gs_defer_help(void);
static void skin_helper(void *arg) {
    (void)arg;
    uint32_t seen = 0;
    for (;;) {
        plat_mutex_lock(s_jmx);
        while (__atomic_load_n(&s_jgen, __ATOMIC_ACQUIRE) == seen &&
               __atomic_load_n(&s_rclaim, __ATOMIC_ACQUIRE) == __atomic_load_n(&s_rpub, __ATOMIC_ACQUIRE) && !gs_defer_pending())
            plat_cond_wait(s_jcv, s_jmx);
        uint32_t g = __atomic_load_n(&s_jgen, __ATOMIC_ACQUIRE);
        plat_mutex_unlock(s_jmx);
        uint32_t mine = 0;
        if (g != seen) {
            seen = g;
            skin_take(seen, &mine);
        }
#ifndef PLATFORM_VITA
        if (s_async_delay > 0)
            plat_sleep_us((uint32_t)s_async_delay);
#endif
        for (int r; (r = ring_claim_one()) != 0;)
            mine += r == 2;
        __atomic_fetch_add(&g_skin_par_helped, mine, __ATOMIC_RELAXED);
        gs_defer_help();   /* (build 219: the models' chains kicked, walked) */
    }
}
/* (gs.c, build 219) the helper there to walk the models' chains; woken for one */
static int skin_par_on(void);
int skin_helper_on(void) { return skin_par_on(); }
void skin_helper_kick(void) {
    plat_mutex_lock(s_jmx);
    plat_cond_broadcast(s_jcv);   /* (build 246: both helpers) */
    plat_mutex_unlock(s_jmx);
}
static int skin_par_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("IW_SKIN_PAR");
#ifdef PLATFORM_VITA
        on = e ? atoi(e) != 0 : 1;
#else
        on = e ? atoi(e) != 0 : 0;
#endif
        /* (build 246: r245b, the helper on core 2 (IW_SKIN_CORE=2): a fight's pictures 42.2 a second against 33.7 with it
           on core 0, where it ran half the time it had work (~1000 ns a vertex by the clock, ~500 run), the draw thread
           at its fence doing 6-44% of the groups itself; but on core 2, above the game's thread, it made the game's
           drawn steps 21 ms (13 before) and core 2 96% busy. IW_SKIN_HELPERS=2: a second helper on core 2 below the
           game's thread (it runs while the game waits), beside the one on core 0) */
        int helpers = 1;
        if (on) {
            /* (build 249: two by default, both at 150. A fight's pictures a second (r247, same fight sequence): one
               helper on core 0 33.0; one on core 2 41.8; core 2 at 150 + core 0 at 170 43.4; core 0 + core 2 both
               at 150 44.8 (the draw thread 93% busy, cores 66/93/95/71). IW_SKIN_HELPERS=1: core 0's alone) */
            const char *h = getenv("IW_SKIN_HELPERS");
            helpers = h ? atoi(h) : 2;
            s_jmx = plat_mutex_create();
            s_jcv = plat_cond_create();
            plat_thread_create("skin", skin_helper, NULL, 64, 0);
            if (helpers >= 2)
                plat_thread_create("skin2", skin_helper, NULL, 64, 0);
        }
        rt_log("skinning: the bone groups %s", !on ? "on the game's thread" : helpers >= 2 ? "on three threads (helpers on cores 0 and 2; IW_SKIN_HELPERS=1: core 0's alone)" :
               "on two cores (a helper on core 0; IW_SKIN_PAR=0: not)");
    }
    extern volatile uint32_t g_ab_mask;
    return on && !(g_ab_mask & (1u << 28));
}
/* (build 217) this call's groups left to the helper (above): in a decimated fight, the draw thread on its own */
int gs_skin_fence_ok(void);
static int skin_async_now(void) {
    if (s_async < 0) {
        const char *e = getenv("IW_SKIN_ASYNC");
#ifdef PLATFORM_VITA
        s_async = e ? atoi(e) != 0 : 1;
#else
        s_async = e ? atoi(e) != 0 : 0;
        if (getenv("IW_SKIN_CHECK") || getenv("IW_SKIN_PAR_CHECK"))
            s_async = 0;   /* (the checks compare memory as the call returns) */
        s_async_delay = getenv("IW_SKIN_ASYNC_DELAY_US") ? atoi(getenv("IW_SKIN_ASYNC_DELAY_US")) : 0;
#endif
        rt_log("skinning: %s", s_async ? "in fights beside the game, the draw thread waiting for it in its queue (IW_SKIN_ASYNC=0: not)" :
               "done before the call returns (IW_SKIN_ASYNC=0)");
    }
    extern int g_dec_active;
    extern volatile uint32_t g_ab_mask3;
    return s_async > 0 && g_dec_active && !(g_ab_mask3 & 2048u) && skin_par_on() && gs_skin_fence_ok();
}
/* the groups noted, done by both threads */
static void skin_run_jobs(uint8_t *m) {
    uint32_t n = s_njobs;
    if (n < 4) {   /* (too few to be worth the helper's wake) */
        for (uint32_t i = 0; i < n; i++)
            skin_group(m, &s_jobs[i].M, s_jobs[i].a3);
        return;
    }
    s_jm = m;
    const uint32_t gen = s_jgen + 1u, tag = (gen & 0xFFFFu) << 16;   /* (only this thread writes s_jgen) */
    __atomic_store_n(&s_jdone, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_jn, tag | n, __ATOMIC_RELEASE);
    __atomic_store_n(&s_jnext, tag, __ATOMIC_RELEASE);
    plat_mutex_lock(s_jmx);
    __atomic_store_n(&s_jgen, gen, __ATOMIC_RELEASE);
    plat_cond_broadcast(s_jcv);   /* (build 246: both helpers) */
    plat_mutex_unlock(s_jmx);
    uint32_t mine = 0;
    skin_take(gen, &mine);
    for (int spin = 0; __atomic_load_n(&s_jdone, __ATOMIC_ACQUIRE) < n; spin++) {
#if defined(__arm__)
        __asm__ volatile("yield");
#endif
        if (spin > 20000) { plat_sleep_us(20); spin = 0; }
    }
    __atomic_store_n(&s_jn, tag, __ATOMIC_RELEASE);   /* (a helper late to wake finds nothing: no groups) */
    g_skin_par_calls++;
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
                if (s_collect == 2)
                    ring_put(M, a3);
                else if (s_collect && s_njobs < SKJ_MAX) {
                    s_jobs[s_njobs].M = *M;
                    s_jobs[s_njobs].a3 = a3;
                    s_njobs++;
                } else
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

extern uint32_t gpu_ska_cap(void);
extern int gpu_raw_done(uint32_t mark);
void gs_skin_fence(uint32_t target, uint32_t step);
static void native(CPU *restrict c, uint8_t *restrict m) {
    Mat M;
    for (int i = 0; i < 4; i++)
        M.c[i] = VLD(&c->vf[28 + i]);
    uint32_t s0 = c->r[16].w[0];
#ifndef PLATFORM_VITA
    static int parchk = -1;
    if (parchk < 0) parchk = getenv("IW_SKIN_PAR_CHECK") ? atoi(getenv("IW_SKIN_PAR_CHECK")) : 0;
    static uint8_t *m2;
    int chk = parchk > 0 && skin_par_on();
    if (chk) {   /* (the groups in order on a copy first) */
        parchk--;
        if (!m2) m2 = malloc(IW_RAM_SIZE);
        memcpy(m2, m, IW_RAM_SIZE);
        Mat M2 = M;
        uint32_t s02 = s0;
        s_skin_lo = ~0u; s_skin_hi = 0; s_skin_span = 1;
        s_collect = 0;
        chain(m2, c->r[4].w[0], &s02, &M2, c->r[28].w[0]);
        s_skin_span = 0;
    }
#endif
    if (skin_async_now()) {
        /* (the groups to the ring, the fence after them in the draw queue; a call of another step first waits for
           the last step's groups: a group of each may write the same vertices) */
        extern volatile uint32_t g_task_steps;
        if (s_rstep != g_task_steps) {
            s_rstep = g_task_steps;
            hle_skin_sync();
            /* (build 218: the step's number, and the arena's copy its groups write when the draw thread's picture is not
               drawing from it and the GPU is past the last picture that did) */
            extern volatile uint32_t g_ska_busy[4], g_ska_draw_c;
            s_skp++;
            if (!s_skp)
                s_skp = 1;
            uint32_t c = s_skp & 3u;
            s_skc = gpu_ska_cap() && __atomic_load_n(&g_ska_draw_c, __ATOMIC_ACQUIRE) != c &&
                    gpu_raw_done(__atomic_load_n(&g_ska_busy[c], __ATOMIC_ACQUIRE)) ? c + 1u : 0u;
            if (!s_skc)
                g_skin_ska_off++;
        }
        s_rm = m;
        s_collect = 2;
        chain(m, c->r[4].w[0], &s0, &M, c->r[28].w[0]);
        s_collect = 0;
        if (s_rprod != s_rpub) {
            ring_publish();
            gs_skin_fence(s_rprod, s_skc ? s_skp : 0u);
        }
        g_skin_async_calls++;
    } else if (skin_par_on()) {
        hle_skin_sync();   /* (groups of an asynchronous call still to do: before these, which may write the same vertices) */
        s_njobs = 0;
        s_collect = 1;
        chain(m, c->r[4].w[0], &s0, &M, c->r[28].w[0]);
        s_collect = 0;
        skin_run_jobs(m);
#ifndef PLATFORM_VITA
        if (chk && s_skin_hi > s_skin_lo && s_skin_hi <= IW_RAM_SIZE) {
            unsigned d = 0;
            for (uint32_t a = s_skin_lo; a < s_skin_hi; a += 4)
                d += memcmp(m + a, m2 + a, 4) != 0;
            static unsigned nchk, nbad;
            nchk++;
            if (d) nbad++;
            if (d || nchk % 50 == 0)
                rt_log("skin par check %u: %u words differ in %08x-%08x (%u groups; %u of %u checks differed)", nchk, d, s_skin_lo, s_skin_hi, s_njobs, nbad, nchk);
        }
#endif
    } else {
        hle_skin_sync();
        chain(m, c->r[4].w[0], &s0, &M, c->r[28].w[0]);
    }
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
    EEW_PUSH(EEW_SKIN);
    native(c, m);
    EEW_POP();
    g_skin_us += rt_now_us() - t0;
    g_skin_calls++;
    IW_FN_LEAVE(c);
}
