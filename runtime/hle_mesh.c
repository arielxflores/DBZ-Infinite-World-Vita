/* ---- (build 220) A mesh's packets natively: FUN_001327f0 (the recompiler's F_001327f0 and its tail F_00132c18) and
   FUN_00133770 / FUN_001334a0, which it calls. FUN_00138900 / FUN_00138830 call it for each mesh they draw (~220 a
   fight's drawn step): the mesh's 30 constant quadwords (0x485700) copied to the packet buffer, the REF tag that
   sends them (0x4aac90), one or two 20-quadword headers (GIF tags, the lights' colours, the texture's registers),
   the VU1 program's tag (FUN_00133770: by the mesh's flags from the tables at 0x40f3d0, left out when it is the one
   sent last) and the CALL tags of the mesh's material, textures and strips. The game's own code was compiled without
   optimization (every value through its stack frame): ~2 ms of a drawn step in the game thread's ARM model (r217,
   F_001327f0 1.14 + F_00132c18 1.04), the second biggest after the chains' walk. Here instruction for instruction in
   effect, from the USA executable's code (Ghidra's PAL decompile in re/mesh/packets.c has other addresses): the
   same memory helpers (LW / SW / LQ / SQ, the uncached mirror), the same float products (the VU0 macro's VMUL, the
   FPU's mul.s in their order). What it calls stays the game's: the texture lookups (FUN_001413b0, FUN_00141800) and
   the two hooks (0x4aae70, 0x4aae74) as indirect calls; the guest stack frames are made where they are read (the
   lookups' and the hooks' pointer arguments).
   IW_MESH_PK=0: the recompiled code; IW_AB=meshpk (the third mask's bit 14): by turns. IW_MESHPK_CHECK=N (PC): the
   first N calls each run both ways from the same state, main memory compared (the stacks below sp left out). ---- */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "target.h"

void F_001327f0(CPU *restrict c, uint8_t *restrict m);
void F_00133770(CPU *restrict c, uint8_t *restrict m);
void F_001413b0(CPU *restrict c, uint8_t *restrict m);
void F_00141800(CPU *restrict c, uint8_t *restrict m);

#define GPV(o) (IW_GP + (uint32_t)(int32_t)(o))
#define V_CURSOR GPV(-30664)    /* the packet buffer's write pointer */
#define V_PKMODE GPV(-30596)
#define V_TEXCTX GPV(-30648)
#define V_TEXBASE GPV(-30264)
#define V_LASTPRG GPV(-30636)   /* the VU1 program sent last (FUN_00133770) */
#define V_NOSECOND GPV(-30528)
#define A_CONSTS 0x485700u
#define A_REFTAG 0x4aac90u
#define A_HOOK0 0x4aae70u
#define A_HOOK1 0x4aae74u

static int s_on = -1;
volatile uint32_t g_meshpk_calls, g_meshpk_native;

IW_INLINE void set_r(CPU *c, int r, uint32_t lo) { c->r[r].w[0] = lo; c->r[r].w[1] = SX(lo); }
IW_INLINE void set_r64(CPU *c, int r, uint64_t v) { c->r[r].w[0] = (uint32_t)v; c->r[r].w[1] = (uint32_t)(v >> 32); }
IW_INLINE uint64_t get_r64(const CPU *c, int r) { return U64(c->r[r].w[0], c->r[r].w[1]); }
/* (the packet's stores: the cursor's piece of main memory as a host pointer, mapped once (the uncached mirror as the
   SW / SQ helpers map it): the recompiled code's stores each went through the helpers' checks, and its values through
   its stack frame) */
typedef struct { uint8_t *hp; uint32_t base, cur; } Pk;
IW_INLINE uint8_t *PA(const Pk *k, uint32_t a) { return k->hp + (a - k->base); }
IW_INLINE void pw(const Pk *k, uint32_t a, uint32_t v) { memcpy(PA(k, a), &v, 4); }
IW_INLINE void pd(const Pk *k, uint32_t a, uint64_t v) { memcpy(PA(k, a), &v, 8); }
IW_INLINE void pq(const Pk *k, uint32_t a, uint8_t *m, uint32_t src) { Q q; LQ(m, src, &q); memcpy(PA(k, a), &q, 16); }
IW_INLINE void ptag(Pk *k, uint32_t w0, uint32_t w1) {
    uint32_t t[4] = {w0, w1, 0, 0};
    memcpy(PA(k, k->cur), t, 16);
    k->cur += 16;
}
#define PK_ROOM 2048u   /* (a mesh's packets: 480 + 2 x 320 + its tags, < 1.5 KB) */
/* (the guest's call of what it calls: the arguments as the guest code leaves them, sp its frame, ra the return) */
IW_INLINE uint64_t call_fn(CPU *c, uint8_t *m, void (*fn)(CPU *restrict, uint8_t *restrict), uint32_t sp, uint32_t ra) {
    set_r(c, 29, sp);
    c->r[31].w[0] = ra;
    c->r[31].w[1] = 0;
    fn(c, m);
    return get_r64(c, 2);
}

#ifndef PLATFORM_VITA
/* (the check, PC: the recompiled code's texture lookups recorded (config/hle.txt "site": its calls of 0x1413b0 at
   0x132a34 / 0x132a80 / 0x132ae8 and of 0x141800 at 0x132ab8), the native code's then answered from the record in
   their order, their arguments compared: the lookups keep state of their own (a texture's upload asked for once)) */
typedef struct { uint32_t fn, a0, a1, t0, out; uint64_t v0; } LkRec;
static LkRec s_lk[8];
static int s_lk_mode;   /* 0, 1 recording, 2 replaying */
static unsigned s_lk_n, s_lk_i, s_lk_bad;
static void lk_rec(CPU *c, uint8_t *m, void (*fn)(CPU *restrict, uint8_t *restrict), uint32_t id) {
    uint32_t a0 = c->r[4].w[0], a1 = c->r[5].w[0], t0 = c->r[8].w[0];
    fn(c, m);
    if (s_lk_mode == 1 && s_lk_n < 8)
        s_lk[s_lk_n++] = (LkRec){id, a0, a1, t0, id == 0x1413b0u ? LW(m, t0) : 0, get_r64(c, 2)};
}
void hle_mpk_lookup(CPU *restrict c, uint8_t *restrict m) { lk_rec(c, m, F_001413b0, 0x1413b0u); }
void hle_mpk_lookup2(CPU *restrict c, uint8_t *restrict m) { lk_rec(c, m, F_00141800, 0x141800u); }
#else
void hle_mpk_lookup(CPU *restrict c, uint8_t *restrict m) { F_001413b0(c, m); }
void hle_mpk_lookup2(CPU *restrict c, uint8_t *restrict m) { F_00141800(c, m); }
#endif
/* the texture lookups (FUN_001413b0 with its texture's out-argument in t0, FUN_00141800) */
IW_INLINE uint64_t lookup(CPU *c, uint8_t *m, void (*fn)(CPU *restrict, uint8_t *restrict), uint32_t id, uint32_t sp, uint32_t ra) {
#ifndef PLATFORM_VITA
    if (IW_UNLIKELY(s_lk_mode == 2)) {
        LkRec *r = s_lk_i < s_lk_n ? &s_lk[s_lk_i] : NULL;
        s_lk_i++;
        if (!r || r->fn != id || r->a0 != c->r[4].w[0] || r->a1 != c->r[5].w[0] || (id == 0x1413b0u && r->t0 != c->r[8].w[0])) {
            s_lk_bad++;
            return r ? r->v0 : 0;
        }
        if (id == 0x1413b0u)
            SW(m, r->t0, r->out);
        return r->v0;
    }
#else
    (void)id;
#endif
    return call_fn(c, m, fn, sp, ra);
}

/* FUN_001334a0(&cursor, p, flags): p's two CALL tags as the flags say */
IW_INLINE void pk_334a0(Pk *k, uint8_t *m, uint32_t p, uint64_t fl) {
    if (!p)
        return;
    if (fl & 2)
        ptag(k, 0x50000000u, LW(m, p + 40));
    if (fl & 1)
        ptag(k, 0x50000000u, LW(m, p + 20));
}

/* FUN_00133770(&cursor, kind, flags): the VU1 program's tag; 0 (the one sent last), 1 (sent), -1 (none) */
static int64_t pk_prog(CPU *c, uint8_t *m, uint32_t sp, Pk *k, uint64_t kind, uint64_t fl) {
    uint32_t sp2 = sp - 80, s0 = (uint32_t)fl;
    SW(m, V_NOSECOND, 0);
    SW(m, A_HOOK1, 0);
    uint64_t v0 = 0;
    uint32_t a1 = 0;
    uint32_t hook = (s0 & 0x3c00000u) ? LW(m, A_HOOK0) : 0;
    if (hook) {
        set_r(c, 4, sp2 + 76);
        set_r64(c, 5, kind);
        set_r64(c, 6, fl);
        set_r(c, 29, sp2);
        c->r[31].w[0] = 0x1337d0u;
        c->r[31].w[1] = 0;
        iw_call(c, m, hook, 0x1337c8u);
        v0 = get_r64(c, 2);
        uint32_t v1 = LW(m, sp2 + 76);
        if (v1) {
            if ((uint64_t)(int64_t)(int32_t)LW(m, V_LASTPRG) == v0)
                return 0;
            pq(k, k->cur, m, v1);
            k->cur += 16;
            SW(m, V_LASTPRG, (uint32_t)v0);
            return 1;
        }
        if (v0 == (uint64_t)-1)
            return -1;
    }
    if (kind == 7) {
        a1 = s0 & 7;
        if (s0 & 0x4000) a1 += 96;
        if (s0 & 0x80) a1 += 48;
        if (s0 & 0x40) a1 += 16;
        else if (s0 & 0x2000) a1 += 32;
        if (s0 & 8) a1 += 8;
        v0 = a1 + 1792;
    } else if (kind == 1 || kind == 3) {
        a1 = (s0 & 2) >> 1;
        if (s0 & 0x80) a1 += 2;
        v0 = a1 + (kind == 1 ? 256 : 768);
    } else if (kind == 5) {
        a1 = s0 & 7;
        if (s0 & 0x80) a1 += 8;
        v0 = a1 + 1280;
    } else {
        rt_log_once("meshpk_kind", "mesh packets: FUN_00133770 with kind %u (the game's code loops for ever there)", (unsigned)kind);
        for (;;) plat_sleep_us(1000000);
    }
    if ((uint64_t)(int64_t)(int32_t)LW(m, V_LASTPRG) == v0)
        return 0;
    pq(k, k->cur, m, LW(m, 0x40f3d0u + ((uint32_t)kind << 2)) + (a1 << 4));
    k->cur += 16;
    SW(m, V_LASTPRG, (uint32_t)v0);
    uint32_t v1 = s0 & 0x2008u;
    if (v1 == 0x2000u)
        SW(m, A_HOOK1, LW(m, 0x4aae78u));
    else if (v1 == 0x2008u)
        SW(m, A_HOOK1, LW(m, 0x4aae7cu));
    return 1;
}

/* FUN_001327f0(mesh, flags, flags of the second pass): returns the chain's start (after the headers). 0: the packet
   buffer's cursor not in main memory with room (the recompiled code then) */
static int native(CPU *restrict c, uint8_t *restrict m) {
    const uint32_t cur0 = LW(m, V_CURSOR);
    uint32_t off = cur0;
    if (off >= IW_RAM_SIZE) off = IW_UCAB(off);
    if (IW_UNLIKELY(off > IW_RAM_SIZE - PK_ROOM))
        return 0;
    Pk k = {m + off, cur0, cur0};
    const uint32_t sp = c->r[29].w[0] - 224, ra0 = c->r[31].w[0], ra1 = c->r[31].w[1];
    const uint32_t s4 = c->r[4].w[0];
    uint64_t s5 = get_r64(c, 5), s3 = get_r64(c, 6);
    const uint32_t P216 = sp + 216, P212 = sp + 212;
    /* the constants: 30 quadwords (as the loop's vf1 - vf4 leave them) */
    {   /* (a quadword at a time: a 480-byte memcpy was the library's call, from a copy on the stack) */
        uint8_t *d = PA(&k, cur0);
        for (uint32_t i = 0; i < 30; i++) {
            Q q;
            LQ(m, A_CONSTS + 16 * i, &q);
            memcpy(d + 16 * i, &q, 16);
        }
        LQ(m, A_CONSTS + 16 * 26, &c->vf[3]);
        LQ(m, A_CONSTS + 16 * 27, &c->vf[4]);
        LQ(m, A_CONSTS + 16 * 28, &c->vf[1]);
        LQ(m, A_CONSTS + 16 * 29, &c->vf[2]);
    }
    SW(m, A_REFTAG, 0x3000001eu);
    SW(m, A_REFTAG + 4, cur0 & 0x0FFFFFFFu);
    SD(m, A_REFTAG + 8, 0);
    {
        uint32_t mode = LW(m, V_PKMODE), o = 0, k4 = 0;
        if (mode == 0) { o = 80; k4 = 0x485780u; }
        else if (mode == 1) { o = 272; k4 = 0x485840u; }
        if (k4) {
            static const uint32_t k3[3] = {0x485810u, 0x485820u, 0x485830u};
            for (int i = 0; i < 3; i++) {
                LQ(m, k3[i], &c->vf[1]);
                LQ(m, s4 + 48, &c->vf[2]);
                { VV s_ = VLD(&c->vf[1]), t_ = VLD(&c->vf[2]); VST(&c->vf[1], VMUL(s_, t_)); }
                memcpy(PA(&k, cur0 + o + 16 * i), &c->vf[1], 16);
            }
            LQ(m, k4, &c->vf[1]);
            LQ(m, s4 + 32, &c->vf[2]);
            { VV s_ = VLD(&c->vf[1]), t_ = VLD(&c->vf[2]); VST(&c->vf[1], VMUL(s_, t_)); }
            memcpy(PA(&k, cur0 + o + 48), &c->vf[1], 16);
        }
    }
    k.cur = cur0 + 480;
    int both = 0;   /* (the original's 176(sp): the second texture's CALLs first) */
    uint64_t s6 = 0, s7 = 0;
    SW(m, P216, 0);
    if (LW(m, s4 + 8) != 0xffffffffu && !(s5 & 0x10000000u)) {
        set_r(c, 4, LW(m, V_TEXCTX)); set_r(c, 5, LW(m, s4 + 8)); set_r(c, 6, 0); set_r(c, 7, 1); set_r(c, 8, P216); set_r(c, 9, 0);
        s6 = lookup(c, m, F_001413b0, 0x1413b0u, sp, 0x132a3cu);
    }
    SW(m, P212, 0);
    if (LW(m, s4 + 12) != 0xffffffffu && !(s3 & 0x10000000u)) {
        set_r(c, 4, LW(m, V_TEXCTX)); set_r(c, 5, LW(m, s4 + 12)); set_r(c, 6, 0); set_r(c, 7, 1); set_r(c, 8, P212); set_r(c, 9, 0);
        s7 = lookup(c, m, F_001413b0, 0x1413b0u, sp, 0x132a88u);
        if (LW(m, P216)) {
            set_r(c, 4, 0x4acdc0u + (LW(m, V_TEXCTX) << 6));
            set_r(c, 5, LW(m, s4 + 8) + LW(m, V_TEXBASE));
            if (lookup(c, m, F_00141800, 0x141800u, sp, 0x132ac0u) == 0) {
                both = 1;
                set_r(c, 4, LW(m, V_TEXCTX)); set_r(c, 5, LW(m, s4 + 8)); set_r(c, 6, 0); set_r(c, 7, 1); set_r(c, 8, P216); set_r(c, 9, 0);
                s6 = lookup(c, m, F_001413b0, 0x1413b0u, sp, 0x132af0u);
            }
        }
    }
    const uint32_t tex8 = LW(m, P216), texc = LW(m, P212);   /* (the lookups' textures: local_8, local_c) */
    if ((s5 & 0x2000) || (s5 & 9) != 9)
        s5 &= ~(uint64_t)0x4000;
    /* the headers: the first texture's, then (a second texture) the second's */
    uint64_t a2 = s5;
    uint32_t s1 = tex8, a1 = 0x40f2e0u, s2 = 0, s0 = 0, h0 = 0, fp = 0;
    for (;;) {
        s0 = k.cur;
        uint8_t *h = PA(&k, s0);
        uint32_t a0 = 0, v1 = 0, v0;
        uint32_t fl = (uint32_t)a2;
        if (fl & 0x10) v1 |= 8;
        if (fl & 0x8080) v1 |= 0x20;
        if (fl & 0x800) v1 |= 0x40;
        float f1 = 255.0f, f0 = 128.0f;
        if (fl & 0x20) { v1 |= 0x10; f1 = 128.0f; }
        uint32_t gt;
        if (fl & 4) {
            if (s1 && (int32_t)LW(m, s1 + 28) < 0) { v1 |= 0x200; a0 = 1; }
            gt = 1042;
            v0 = 0x30000000u;
        } else {
            gt = 65;
            v0 = 0x20000000u;
        }
        v0 = (v1 << 15) | v0 | 0x4000u;
        v1 |= v0;
        {
            uint32_t w[18] = {0x60000013u, 0, 0, 0, 0x01000404u, 0x6c0b4030u, 0x8000u, v1 | 0x18000u,
                              gt, 0x3f800000u, 0x8000u, v1 | 0x20000u, gt, 0x3eaaaaabu, 0x8000u, v1 | 0x28000u,
                              gt, 0x3f000000u};
            memcpy(h, w, sizeof w);
        }
        if (fl & 0x4000) {
            pw(&k, s0 + 104, (fl >> 16) & 7);
            pw(&k, s0 + 108, 0x437f0000u);
            f0 = 255.0f;
        }
        float col[4];
        uint32_t a3 = fl & 0x700;
        if (fl & 8) {
            if (a3 == 0x300 || a3 == 0x200) {
                col[0] = LWC1(m, a1) * f1;
                col[1] = LWC1(m, a1 + 4) * f1;
                col[2] = LWC1(m, a1 + 8) * f1;
                col[3] = LWC1(m, a1 + 12) * f0;
            } else {
                col[0] = col[1] = col[2] = f1;
                col[3] = f0;
            }
        } else if (a3 == 0x300) {
            col[0] = f1 * (LWC1(m, s4 + 48) * LWC1(m, a1));
            col[1] = f1 * (LWC1(m, s4 + 52) * LWC1(m, a1 + 4));
            col[2] = f1 * (LWC1(m, s4 + 56) * LWC1(m, a1 + 8));
            col[3] = f0 * (LWC1(m, s4 + 60) * LWC1(m, a1 + 12));
        } else if (a3 == 0x200) {
            col[0] = LWC1(m, a1) * f1;
            col[1] = LWC1(m, a1 + 4) * f1;
            col[2] = LWC1(m, a1 + 8) * f1;
            col[3] = LWC1(m, a1 + 12) * f0;
        } else {
            col[0] = LWC1(m, s4 + 48) * f1;
            col[1] = LWC1(m, s4 + 52) * f1;
            col[2] = LWC1(m, s4 + 56) * f1;
            col[3] = LWC1(m, s4 + 60) * f0;
        }
        memcpy(h + 72, col, 16);
        {
            float sc[4] = {f1, f1, f1, f0};
            memcpy(h + 120, sc, 16);
        }
        if (!(fl & 0x8080))
            pw(&k, s0 + 88, 0);
        else if (fl & 0x80) {
            pw(&k, s0 + 88, LW(m, GPV(-30612)));
            pw(&k, s0 + 92, LW(m, GPV(-32700)));
            pw(&k, s0 + 96, LW(m, GPV(-32704)));
            pw(&k, s0 + 100, LW(m, GPV(-32708)));
            pw(&k, s0 + 288, LW(m, GPV(-30608)));
        } else if (fl & 0x8000) {
            pw(&k, s0 + 88, LW(m, GPV(-30604)));
            pw(&k, s0 + 288, LW(m, GPV(-30600)));
        }
        pw(&k, s0 + 200, 0);
        pw(&k, s0 + 204, 0x50000007u);
        pd(&k, s0 + 208, 0x1000000000008006ull);
        pd(&k, s0 + 216, 14);
        pq(&k, s0 + 224, m, s4 + 64);
        {
            uint32_t w = LW(m, GPV(-32728) + (a0 << 2));
            pw(&k, s0 + 240, (fl & 0x1000) ? (w | 1) : w);
        }
        pd(&k, s0 + 248, (uint64_t)(int64_t)(int32_t)(a0 + 71));
        pd(&k, s0 + 296, 61);
        if (s1) {
            uint32_t t = LW(m, s1 + 8);
            if (!(fl & 0x4000))
                pq(&k, s0 + 304, m, t + 544);
            else {
                pd(&k, s0 + 304, LD(m, t + 544) | (24ull << 32));
                pd(&k, s0 + 312, LD(m, t + 552));
            }
        } else
            pq(&k, s0 + 304, m, s4 + 64);
        if (!s2) {
            pd(&k, s0 + 256, !(fl & 0x20000000u) ? LD(m, s4 + 96) : LD(m, 0x40f2c0u + (a0 << 3)));
            pd(&k, s0 + 264, (uint64_t)(int64_t)(int32_t)(a0 + 66));
            pd(&k, s0 + 272, !(fl & 0x8000000u) ? LD(m, s4 + 80) : LD(m, 0x40f2d0u + (a0 << 3)));
            pd(&k, s0 + 280, (uint64_t)(int64_t)(int32_t)(a0 + 8));
            k.cur = s0 + 320;
            h0 = s0;
            if (!texc)
                break;
            s2 = 1;
            if ((s3 & 0x2000) || (s3 & 9) != 9)
                s3 &= ~(uint64_t)0x4000;
            a2 = s3;
            s1 = texc;
            a1 = 0x40f2f0u;
            continue;
        }
        pd(&k, s0 + 256, !(fl & 0x20000000u) ? LD(m, s4 + 128) : LD(m, 0x40f2c0u + (a0 << 3)));
        pd(&k, s0 + 264, (uint64_t)(int64_t)(int32_t)(a0 + 66));
        pq(&k, s0 + 272, m, s4 + 112);
        pd(&k, s0 + 272, !(fl & 0x8000000u) ? LD(m, s4 + 112) : LD(m, 0x40f2d0u + (a0 << 3)));
        pd(&k, s0 + 280, (uint64_t)(int64_t)(int32_t)(a0 + 8));
        k.cur = s0 + 320;
        fp = s0;
        break;
    }
    /* (0x133124) the chain: the program's tag, the hook, the textures' and the material's CALLs, the strips' */
    const uint32_t ret = k.cur & 0x0FFFFFFFu;
    s1 = tex8;
    s0 = h0;
    a2 = s5;
    s2 = 0;
    int64_t pr;
    for (;;) {
        pr = pk_prog(c, m, sp, &k, 7, a2);
        if (pr >= 0)
            pq(&k, k.cur, m, A_REFTAG);
        else
            ptag(&k, 0x30000004u, 0x4863a0u), k.cur -= 16;
        k.cur += 16;
        uint32_t hook = LW(m, A_HOOK1);
        if (hook) {
            set_r(c, 4, s0);
            set_r(c, 5, tex8);
            set_r(c, 6, texc);
            set_r(c, 29, sp);
            c->r[31].w[0] = 0x1331ecu;
            c->r[31].w[1] = 0;
            iw_call(c, m, hook, 0x1331e4u);
        }
        if (!s2) {
            if (!both) {
                pk_334a0(&k, m, tex8, s6);
                pk_334a0(&k, m, texc, s7);
            } else {
                pk_334a0(&k, m, texc, s7);
                pk_334a0(&k, m, tex8, s6);
            }
            if (texc) {
                ptag(&k, 0x50000000u, LW(m, texc + 24));
                ptag(&k, 0x50000000u, fp & 0x0FFFFFFFu);
            }
        }
        if (s1)
            ptag(&k, 0x50000000u, LW(m, s1 + 24));
        ptag(&k, 0x50000000u, s0 & 0x0FFFFFFFu);
        if (!s2 && texc && !LW(m, V_NOSECOND)) {
            if (pr != -1)
                ptag(&k, 0x50000000u, s4 + 144);
            s1 = texc;
            s0 = fp;
            a2 = s3;
            s2 = 1;
            continue;
        }
        break;
    }
    if (pr != -1)
        ptag(&k, 0x50000000u, s4 + 144);
    ptag(&k, 0x20000000u, 0);
    SW(m, V_CURSOR, k.cur);
    c->r[2].w[0] = ret;
    c->r[2].w[1] = 0;
    c->r[29].w[0] = sp + 224;
    c->r[29].w[1] = SX(sp + 224);
    c->r[31].w[0] = ra0;   /* (its ld ra; the FPU's registers left as what it calls leaves them: the recompiled code's
                              exit stores f0 on one path of two, and leaves ra as the last callee left it) */
    c->r[31].w[1] = ra1;
    return 1;
}

#ifndef PLATFORM_VITA
/* (the check, PC: the recompiled code first (its lookups recorded), then what it wrote put back (the packet buffer
   from its cursor, the globals) and the native code from the same state, its lookups answered from the record;
   compared: the packet buffer, the globals, the registers it leaves (v0, sp, vf1 - vf4), the lookups' order and
   arguments. IW_MESHPK_CHECK=N calls, one in IW_MESHPK_EVERY (1). The hooks (0x4aae70 / 0x4aae74), when set, run
   both ways) */
static int s_checks = -1, s_every = 1;
static uint32_t s_checked, s_bad, s_seen, s_hooked;
static const uint32_t s_gl[] = {A_REFTAG, A_REFTAG + 4, A_REFTAG + 8, A_REFTAG + 12, V_CURSOR, V_LASTPRG, A_HOOK1, V_NOSECOND};
#define NG (sizeof s_gl / sizeof s_gl[0])
static void check(CPU *restrict c, uint8_t *restrict m) {
    enum { RB = 4096 };
    static uint8_t r0[RB], rA[RB];
    static CPU c0, cA;
    uint32_t g0[NG], gA[NG];
    uint32_t cur = LW(m, V_CURSOR), off = cur;
    if (off >= IW_RAM_SIZE) off = IW_UCAB(off);
    if (off + RB > IW_RAM_SIZE) { if (!native(c, m)) F_001327f0(c, m); return; }
    if (LW(m, A_HOOK0) || LW(m, 0x4aae78u) || LW(m, 0x4aae7cu)) s_hooked++;
    memcpy(r0, m + off, RB);
    for (unsigned k = 0; k < NG; k++) g0[k] = LW(m, s_gl[k]);
    memcpy(&c0, c, sizeof c0);
    s_lk_mode = 1;
    s_lk_n = 0;
    F_001327f0(c, m);
    memcpy(rA, m + off, RB);
    for (unsigned k = 0; k < NG; k++) gA[k] = LW(m, s_gl[k]);
    memcpy(&cA, c, sizeof cA);
    memcpy(m + off, r0, RB);
    for (unsigned k = 0; k < NG; k++) SW(m, s_gl[k], g0[k]);
    memcpy(c, &c0, sizeof c0);
    s_lk_mode = 2;
    s_lk_i = s_lk_bad = 0;
    if (!native(c, m)) { s_lk_mode = 0; memcpy(c, &cA, sizeof cA); memcpy(m + off, rA, RB); return; }
    s_lk_mode = 0;
    unsigned diffs = 0;
    for (uint32_t a = 0; a < RB; a += 4) {
        uint32_t x, y;
        memcpy(&x, m + off + a, 4);
        memcpy(&y, rA + a, 4);
        if (x != y && diffs++ < 16 && s_bad < 8)
            rt_log("mesh packets check:   packet +%03x: native %08x recompiled %08x", a, x, y);
    }
    for (unsigned k = 0; k < NG; k++)
        if (gA[k] != LW(m, s_gl[k]) && diffs++ < 16 && s_bad < 8)
            rt_log("mesh packets check:   %08x: native %08x recompiled %08x", s_gl[k], LW(m, s_gl[k]), gA[k]);
    int rd = (cA.r[2].w[0] != c->r[2].w[0] || cA.r[2].w[1] != c->r[2].w[1]) | (cA.r[29].w[0] != c->r[29].w[0]) << 3;
    for (int k = 1; k <= 4; k++)
        if (memcmp(&cA.vf[k], &c->vf[k], 16)) rd |= 2;
    if (s_lk_bad || s_lk_i != s_lk_n) rd |= 32;
    s_checked++;
    if (diffs || rd) {
        if (s_bad++ < 8)
            rt_log("mesh packets check: call %u (mesh %08x flags %08x %08x): %u words differ, registers %d (v0 %08x %08x / %08x %08x; lookups %u / %u, %u differ)",
                   s_checked, c0.r[4].w[0], c0.r[5].w[0], c0.r[6].w[0], diffs, rd, c->r[2].w[0], c->r[2].w[1], cA.r[2].w[0], cA.r[2].w[1],
                   s_lk_i, s_lk_n, s_lk_bad);
    }
    if (s_checked % 500 == 0 || s_checks == 1)
        rt_log("mesh packets check: %u calls, %u differed (%u with a hook set)", s_checked, s_bad, s_hooked);
}
#endif

/* (config/hle.txt: every call of 0x1327f0) */
void hle_mesh_pk(CPU *restrict c, uint8_t *restrict m) {
    if (IW_UNLIKELY(s_on < 0)) {
        const char *e = getenv("IW_MESH_PK");
        s_on = !(e && atoi(e) == 0);
#ifndef PLATFORM_VITA
        s_checks = getenv("IW_MESHPK_CHECK") ? atoi(getenv("IW_MESHPK_CHECK")) : 0;
        s_every = getenv("IW_MESHPK_EVERY") ? atoi(getenv("IW_MESHPK_EVERY")) : 1;
        if (s_every < 1) s_every = 1;
#endif
        rt_log("mesh packets (FUN_001327f0) %s", s_on ? "native (IW_MESH_PK=0: the recompiled code)" : "the recompiled code (IW_MESH_PK=0)");
    }
    extern volatile uint32_t g_ab_mask3;
    g_meshpk_calls++;
    if (!s_on || (g_ab_mask3 & 16384u)) {
        F_001327f0(c, m);
        return;
    }
    IW_FN_ENTER(c, 0x1327f0u);
#ifndef PLATFORM_VITA
    if (s_checks > 0 && s_seen++ % (uint32_t)s_every == 0) {
        s_checks--;
        check(c, m);
        IW_FN_LEAVE(c);
        return;
    }
#endif
    if (IW_LIKELY(native(c, m)))
        g_meshpk_native++;
    else
        F_001327f0(c, m);
    IW_FN_LEAVE(c);
}
