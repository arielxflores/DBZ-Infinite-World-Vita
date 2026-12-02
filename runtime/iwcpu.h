/*
 * The Emotion Engine's state as the recompiled code sees it, and the inline helpers that code uses.
 *
 * Every recompiled function is   void F_xxxxxxxx(CPU *restrict c, uint8_t *restrict m)
 *   c: the running guest thread's registers (one CPU per guest thread),
 *   m: the 32 MB of main memory (guest address 0 = m[0]).
 * Inside a function the general-purpose registers live in C locals (low and high 32 bits); they are written
 * back to c before every call and return, and read again after a call (see tools/iwrecomp/emit.py).
 * Bits 64-127 of the GPRs (only used by the 128-bit MMI instructions, lq / sq) always live in c.
 */
#ifndef IWCPU_H
#define IWCPU_H

#include <stdint.h>
#include <string.h>
#include <math.h>

#if defined(__arm__) || defined(__aarch64__)
#include <arm_neon.h>
#define IW_NEON 1
#endif

#define IW_LIKELY(x) __builtin_expect(!!(x), 1)
#define IW_UNLIKELY(x) __builtin_expect(!!(x), 0)
/* (the helpers below are a few instructions each on their fast paths: always inlined, whatever GCC thinks of the
   size of their slow paths) */
#define IW_INLINE static inline __attribute__((always_inline))

typedef union Q {
    uint64_t d[2];
    int64_t sd[2];
    uint32_t w[4];
    int32_t sw[4];
    uint16_t h[8];
    int16_t sh[8];
    uint8_t b[16];
    int8_t sb[16];
    float f[4];
} __attribute__((aligned(16))) Q;

typedef struct CPU {
    Q r[32];            /* GPRs, 128 bits each */
    Q lo, hi;           /* LO / HI: d[0] pipeline 0 (mult, div), d[1] pipeline 1 (mult1, div1) */
    float f[32];        /* FPU */
    float facc;         /* FPU accumulator (adda.s, madd.s ...) */
    uint32_t fcond;     /* FPU condition bit (c.eq.s ...) */
    uint32_t fcr31;
    uint32_t sa;        /* shift amount register (qfsrv) */
    uint32_t pad0;
    Q vf[32];           /* VU0 float registers (COP2 macro mode); vf0 = (0,0,0,1) */
    Q vacc;
    uint32_t vi[32];    /* VU0 integer registers 0-15 and control registers 16-31 (cfc2 / ctc2 numbering) */
    float vq, vp, vI, vR;
    /* runtime bookkeeping */
    uint32_t pc;        /* last known pc (for diagnostics; set at calls into the runtime) */
    uint32_t thread;    /* guest thread id */
    volatile uint32_t *irq; /* points at the shared "interrupt pending" word */
    uint32_t depth;
    void *rt;           /* runtime per-thread data */
    uint32_t fn;        /* the recompiled function running now (IW_FNPROF: the game thread's profile, kernel.c) */
#ifdef IW_FN_STACK
    uint32_t fnsp, fnstk[64];   /* (host tests: the calls' stack, for the sampler's inclusive profile) */
#endif
} CPU;

/* Where the game's time goes, on the Vita too: each function notes itself in c->fn on the way in and puts its
   caller's back on the way out (a load and two stores a call); a sampling thread reads it (kernel.c). */
#ifndef IW_NO_FNPROF   /* (a release build may leave it out: make VITA_EXTRA=-DIW_NO_FNPROF) */
#define IW_FNPROF 1
#endif
#ifdef IW_CALLTRACE
/* (PC, build 206: the call tree of chosen steps with each call's time, tasks.c ct_enter / ct_leave; IW_CALLTRACE=from:n) */
void ct_enter(CPU *c, uint32_t a);
void ct_leave(CPU *c);
#define IW_FN_ENTER(c, a) uint32_t fnsave_ = (c)->fn; *(volatile uint32_t *)&(c)->fn = (a); ct_enter((c), (a))
#define IW_FN_LEAVE(c) (ct_leave(c), *(volatile uint32_t *)&(c)->fn = fnsave_)
#elif defined(IW_FNPROF)
/* (volatile: else GCC drops a leaf function's two stores, the second putting back what was there) */
#ifdef IW_FN_STACK
#define IW_FN_ENTER(c, a) uint32_t fnsave_ = (c)->fn; *(volatile uint32_t *)&(c)->fn = (a); \
    do { uint32_t sp_ = (c)->fnsp; if (sp_ < 64) ((volatile uint32_t *)(c)->fnstk)[sp_] = (a); *(volatile uint32_t *)&(c)->fnsp = sp_ + 1; } while (0)
#define IW_FN_LEAVE(c) (*(volatile uint32_t *)&(c)->fn = fnsave_, *(volatile uint32_t *)&(c)->fnsp = (c)->fnsp - 1)
#else
#define IW_FN_ENTER(c, a) uint32_t fnsave_ = (c)->fn; *(volatile uint32_t *)&(c)->fn = (a)
#define IW_FN_LEAVE(c) (*(volatile uint32_t *)&(c)->fn = fnsave_)
#endif
#else
#define IW_FN_ENTER(c, a) ((void)0)
#define IW_FN_LEAVE(c) ((void)0)
#endif

typedef void (*GuestFn)(CPU *restrict c, uint8_t *restrict m);

/* ------------------------------------------------------------------------------------------------ memory */

#define IW_RAM_SIZE 0x02000000u

/* slow paths (runtime/mem.c): everything that is not plain main memory */
uint32_t io_r8(uint32_t a);
uint32_t io_r16(uint32_t a);
uint32_t io_r32(uint32_t a);
uint64_t io_r64(uint32_t a);
void io_r128(uint32_t a, Q *out);
void io_w8(uint32_t a, uint32_t v);
void io_w16(uint32_t a, uint32_t v);
void io_w32(uint32_t a, uint32_t v);
void io_w64(uint32_t a, uint64_t v);
void io_w128(uint32_t a, const Q *v);

/* the guest pc of the last call / syscall, for messages (host builds) */
#ifdef IW_TRACK_PC
#define IW_SETPC(c, a) ((c)->pc = (a))
#else
#define IW_SETPC(c, a) ((void)0)
#endif

#define RAMOK(a) IW_LIKELY((a) < IW_RAM_SIZE)
/* (anything else goes to the io_* functions, runtime/hw.c; those look at the uncached RAM mirrors first) */

/* a constant four-lane shuffle, GCC's or clang's builtin */
#ifdef __clang__
#define IW_SHUF4(v, a, b, c, d) __builtin_shufflevector((v), (v), a, b, c, d)
#else
typedef int32_t IW_SHUFM_ __attribute__((vector_size(16)));
#define IW_SHUF4(v, a, b, c, d) __builtin_shuffle((v), (IW_SHUFM_){a, b, c, d})
#endif
IW_INLINE uint32_t LB(uint8_t *m, uint32_t a) { return RAMOK(a) ? (uint32_t)(int32_t)(int8_t)m[a] : (uint32_t)(int32_t)(int8_t)io_r8(a); }
IW_INLINE uint32_t LBU(uint8_t *m, uint32_t a) { return RAMOK(a) ? m[a] : (io_r8(a) & 0xFF); }
IW_INLINE uint32_t LH(uint8_t *m, uint32_t a) { return RAMOK(a) ? (uint32_t)(int32_t)*(int16_t *)(m + a) : (uint32_t)(int32_t)(int16_t)io_r16(a); }
IW_INLINE uint32_t LHU(uint8_t *m, uint32_t a) { return RAMOK(a) ? *(uint16_t *)(m + a) : (io_r16(a) & 0xFFFF); }
/* main memory through its uncached mirrors (0x20000000 / 0x30000000): the game writes its DMA packets there,
   hundreds of thousands of times a second in a fight; mapped here rather than in a call to the io_ functions
   (a call is also, to GCC, something that may have changed every value it holds from memory) */
#define IW_UCAB(a) (((a) & 0xEFFFFFFFu) ^ 0x20000000u)
/* u = where a is in main memory, else the io_ function (a statement inside the helpers) */
#define IW_MAPW(u, a, slow) uint32_t u = (a); if (IW_UNLIKELY(u >= IW_RAM_SIZE)) { u = IW_UCAB(u); if (IW_UNLIKELY(u >= IW_RAM_SIZE)) { slow; return; } }
IW_INLINE uint32_t LW(uint8_t *m, uint32_t a) { return RAMOK(a) ? *(uint32_t *)(m + a) : io_r32(a); }
IW_INLINE uint64_t LD(uint8_t *m, uint32_t a) {
    if (RAMOK(a)) { uint64_t v; memcpy(&v, m + a, 8); return v; }
    return io_r64(a);
}
#if defined(IW_NEON)
/* (quadwords as one NEON load and store: main memory and Q are 16-byte aligned; as the VF registers type, so GCC
   forwards an lqc2 to the arithmetic that reads it) */
IW_INLINE void LQ(uint8_t *m, uint32_t a, Q *out) {
    a &= ~15u;
    if (RAMOK(a)) *(float32x4_t *)(void *)out = *(const float32x4_t *)(const void *)(m + a); else io_r128(a, out);
}
#else
IW_INLINE void LQ(uint8_t *m, uint32_t a, Q *out) {
    a &= ~15u;
    if (RAMOK(a)) memcpy(out, m + a, 16); else io_r128(a, out);
}
#endif
/* sb / sh: the uncached mirror mapped here too (the packet builders' 16-bit fields, 0x131ae0 / 0x133a30 / 0x142c90:
   ~1.7 M calls to io_w16 in a host fight's 10 minutes of instructions) */
#ifndef IW_NO_UNC_INLINE
IW_INLINE void SB(uint8_t *m, uint32_t a, uint32_t v) { IW_MAPW(u, a, io_w8(a, v)); m[u] = (uint8_t)v; }
IW_INLINE void SH(uint8_t *m, uint32_t a, uint32_t v) { IW_MAPW(u, a, io_w16(a, v)); *(uint16_t *)(m + u) = (uint16_t)v; }
#else
IW_INLINE void SB(uint8_t *m, uint32_t a, uint32_t v) { if (RAMOK(a)) m[a] = (uint8_t)v; else io_w8(a, v); }
IW_INLINE void SH(uint8_t *m, uint32_t a, uint32_t v) { if (RAMOK(a)) *(uint16_t *)(m + a) = (uint16_t)v; else io_w16(a, v); }
#endif
/* sw / sd: the packet builders (0x132c18, 0x1327f0, 0x141c90: the GS registers of each draw) write their packets word by
   word through the uncached mirror too, each store a call to io_w32 (host fight: ~5% of the game thread with the
   calls' cost to their callers) */
#ifndef IW_NO_UNC_INLINE
IW_INLINE void SW(uint8_t *m, uint32_t a, uint32_t v) { IW_MAPW(u, a, io_w32(a, v)); *(uint32_t *)(m + u) = v; }
IW_INLINE void SD(uint8_t *m, uint32_t a, uint64_t v) { IW_MAPW(u, a, io_w64(a, v)); memcpy(m + u, &v, 8); }
#else
IW_INLINE void SW(uint8_t *m, uint32_t a, uint32_t v) { if (RAMOK(a)) *(uint32_t *)(m + a) = v; else io_w32(a, v); }
IW_INLINE void SD(uint8_t *m, uint32_t a, uint64_t v) { if (RAMOK(a)) memcpy(m + a, &v, 8); else io_w64(a, v); }
#endif
/* sq: the game's DMA packets go out through the uncached mirror (0x30000000), hundreds of thousands of quadwords a
   second in a fight: mapped here, not in a call (to GCC a call may also have changed every VF register in c) */
#if defined(IW_NEON)
IW_INLINE void SQ(uint8_t *m, uint32_t a, const Q *v) {
    IW_MAPW(u, a & ~15u, io_w128(a & ~15u, v));
    *(float32x4_t *)(void *)(m + u) = *(const float32x4_t *)(const void *)v;
}
#else
IW_INLINE void SQ(uint8_t *m, uint32_t a, const Q *v) {
    IW_MAPW(u, a & ~15u, io_w128(a & ~15u, v));
    memcpy(m + u, v, 16);
}
#endif
/* the same for addresses known to be in main memory (stack, small data) */
#define LWr(m, a) (*(uint32_t *)((m) + (a)))
#define SWr(m, a, v) (*(uint32_t *)((m) + (a)) = (v))
/* (build 226) the recompiled code's sp-relative accesses (tools/iwrecomp/emit.py --sp-names): with IW_SP_RAW, no
   address check (every thread's stack lies in main memory: kernel.c refuses a thread whose stack does not); else the
   helpers above */
#ifdef IW_SP_RAW
IW_INLINE uint32_t LWs(uint8_t *m, uint32_t a) { uint32_t v; memcpy(&v, m + a, 4); return v; }
IW_INLINE void SWs(uint8_t *m, uint32_t a, uint32_t v) { memcpy(m + a, &v, 4); }
IW_INLINE uint64_t LDs(uint8_t *m, uint32_t a) { uint64_t v; memcpy(&v, m + a, 8); return v; }
IW_INLINE void SDs(uint8_t *m, uint32_t a, uint64_t v) { memcpy(m + a, &v, 8); }
IW_INLINE void LQs(uint8_t *m, uint32_t a, Q *out) { memcpy(out, m + (a & ~15u), 16); }
IW_INLINE void SQs(uint8_t *m, uint32_t a, const Q *v) { memcpy(m + (a & ~15u), v, 16); }
IW_INLINE float LWC1s(uint8_t *m, uint32_t a) { float f; memcpy(&f, m + a, 4); return f; }
IW_INLINE void SWC1s(uint8_t *m, uint32_t a, float f) { memcpy(m + a, &f, 4); }
#else
#define LWs LW
#define SWs SW
#define LDs LD
#define SDs SD
#define LQs LQ
#define SQs SQ
#define LWC1s LWC1
#define SWC1s SWC1
#endif

IW_INLINE float LWC1(uint8_t *m, uint32_t a) { uint32_t w = LW(m, a); float f; memcpy(&f, &w, 4); return f; }
IW_INLINE void SWC1(uint8_t *m, uint32_t a, float f) { uint32_t w; memcpy(&w, &f, 4); SW(m, a, w); }

/* unaligned word / doubleword pieces (lwl lwr swl swr ldl ldr sdl sdr), little-endian */
IW_INLINE uint32_t LWL(uint8_t *m, uint32_t a, uint32_t rt) {
    uint32_t sh = (a & 3) * 8, w = LW(m, a & ~3u);
    uint32_t mask = 0x00FFFFFFu >> sh;
    return (rt & mask) | (w << (24 - sh));
}
IW_INLINE uint32_t LWR(uint8_t *m, uint32_t a, uint32_t rt) {
    uint32_t sh = (a & 3) * 8, w = LW(m, a & ~3u);
    uint32_t mask = sh ? (0xFFFFFF00u << (24 - sh)) : 0;
    return (rt & mask) | (w >> sh);
}
IW_INLINE void SWL(uint8_t *m, uint32_t a, uint32_t rt) {
    uint32_t sh = (a & 3) * 8, w = LW(m, a & ~3u);
    uint32_t mask = sh == 24 ? 0 : (0xFFFFFFFFu << (sh + 8));
    SW(m, a & ~3u, (w & mask) | (rt >> (24 - sh)));
}
IW_INLINE void SWR(uint8_t *m, uint32_t a, uint32_t rt) {
    uint32_t sh = (a & 3) * 8, w = LW(m, a & ~3u);
    uint32_t mask = sh ? (0xFFFFFFFFu >> (32 - sh)) : 0;
    SW(m, a & ~3u, (w & mask) | (rt << sh));
}
IW_INLINE uint64_t LDL(uint8_t *m, uint32_t a, uint64_t rt) {
    uint32_t sh = (a & 7) * 8;
    uint64_t d = LD(m, a & ~7u);
    uint64_t mask = 0x00FFFFFFFFFFFFFFull >> sh;
    return (rt & mask) | (d << (56 - sh));
}
IW_INLINE uint64_t LDR(uint8_t *m, uint32_t a, uint64_t rt) {
    uint32_t sh = (a & 7) * 8;
    uint64_t d = LD(m, a & ~7u);
    uint64_t mask = sh ? (0xFFFFFFFFFFFFFF00ull << (56 - sh)) : 0;
    return (rt & mask) | (d >> sh);
}
IW_INLINE void SDL(uint8_t *m, uint32_t a, uint64_t rt) {
    uint32_t sh = (a & 7) * 8;
    uint64_t d = LD(m, a & ~7u);
    uint64_t mask = sh == 56 ? 0 : (0xFFFFFFFFFFFFFFFFull << (sh + 8));
    SD(m, a & ~7u, (d & mask) | (rt >> (56 - sh)));
}
IW_INLINE void SDR(uint8_t *m, uint32_t a, uint64_t rt) {
    uint32_t sh = (a & 7) * 8;
    uint64_t d = LD(m, a & ~7u);
    uint64_t mask = sh ? (0xFFFFFFFFFFFFFFFFull >> (64 - sh)) : 0;
    SD(m, a & ~7u, (d & mask) | (rt << sh));
}

/* ------------------------------------------------------------------------------------------------ VU0 macro mode, four lanes at once */
/* The recompiled COP2 arithmetic works on whole registers: NEON on the Vita (explicit intrinsics: the files are
   built without -funsafe-math-optimizations, so GCC would not use NEON for vector arithmetic by itself; NEON
   flushes denormals like the VU), GCC vectors elsewhere (the same IEEE operations lane by lane as scalar code). */
#if defined(IW_NEON)
typedef float32x4_t VV;
typedef uint32x4_t VM;
/* The arithmetic as inline assembly, not the arm_neon.h intrinsics: GCC's ARM NEON builtins are calls that may
   write memory as far as its optimizers know, so every VF register in c was loaded again after each operation
   and every result stored (a NEON load right after a store to the same place stalls the Cortex-A9). Plain loads
   and stores of c's registers around side-effect-free asm let GCC keep them in NEON registers and store only
   what is live at the end. The same instructions as the intrinsics: the same results. */
#define VLD(p) (*(const VV *)(const void *)(p))
#define VST(p, v) (*(VV *)(void *)(p) = (v))
#define VHC_0 "e"
#define VHC_1 "e"
#define VHC_2 "f"
#define VHC_3 "f"
#define VLC_0 "0"
#define VLC_1 "1"
#define VLC_2 "0"
#define VLC_3 "1"
#define VOP2_(ins, a, b) ({ VV r_; __asm__(ins " %q0, %q1, %q2" : "=w"(r_) : "w"(a), "w"(b)); r_; })
#define VOP3_(ins, acc, a, b) ({ VV r_ = (acc); __asm__(ins " %q0, %q1, %q2" : "+w"(r_) : "w"(a), "w"(b)); r_; })
#define VBC(b, n) ({ VV r_; __asm__("vdup.32 %q0, %" VHC_##n "1[" VLC_##n "]" : "=w"(r_) : "w"(b)); r_; })
#define VSPL(x) ((VV){(x), (x), (x), (x)})
#define VADD(a, b) VOP2_("vadd.f32", (a), (b))
#define VSUB(a, b) VOP2_("vsub.f32", (a), (b))
#define VMUL(a, b) VOP2_("vmul.f32", (a), (b))
#define VMADD(acc, a, b) VOP3_("vmla.f32", (acc), (a), (b))
#define VMSUB(acc, a, b) VOP3_("vmls.f32", (acc), (a), (b))
#define VMULB(a, b, n) ({ VV r_; __asm__("vmul.f32 %q0, %q1, %" VHC_##n "2[" VLC_##n "]" : "=w"(r_) : "w"(a), "t"(b)); r_; })
#define VMADDB(acc, a, b, n) ({ VV r_ = (acc); __asm__("vmla.f32 %q0, %q1, %" VHC_##n "2[" VLC_##n "]" : "+w"(r_) : "w"(a), "t"(b)); r_; })
#define VMSUBB(acc, a, b, n) ({ VV r_ = (acc); __asm__("vmls.f32 %q0, %q1, %" VHC_##n "2[" VLC_##n "]" : "+w"(r_) : "w"(a), "t"(b)); r_; })
#define VMULS(a, x) ({ VV r_; float x_ = (x); __asm__("vmul.f32 %q0, %q1, %y2" : "=w"(r_) : "w"(a), "t"(x_)); r_; })
#define VMADDS(acc, a, x) ({ VV r_ = (acc); float x_ = (x); __asm__("vmla.f32 %q0, %q1, %y2" : "+w"(r_) : "w"(a), "t"(x_)); r_; })
#define VMSUBS(acc, a, x) ({ VV r_ = (acc); float x_ = (x); __asm__("vmls.f32 %q0, %q1, %y2" : "+w"(r_) : "w"(a), "t"(x_)); r_; })
#define VMAX(a, b) VOP2_("vmax.f32", (a), (b))
#define VMIN(a, b) VOP2_("vmin.f32", (a), (b))
#define VABS(a) ({ VV r_; __asm__("vabs.f32 %q0, %q1" : "=w"(r_) : "w"(a)); r_; })
#define VMR32(a) IW_SHUF4((a), 1, 2, 3, 0)
#define VSEL(m, a, b) ({ VM m_ = (m); __asm__("vbsl %q0, %q1, %q2" : "+w"(m_) : "w"(a), "w"(b)); (VV)m_; })
#define VMASK(x, y, z, w) ((VM){(x) ? ~0u : 0u, (y) ? ~0u : 0u, (z) ? ~0u : 0u, (w) ? ~0u : 0u})
#define VITOF0(a) ({ VV r_; __asm__("vcvt.f32.s32 %q0, %q1" : "=w"(r_) : "w"(a)); r_; })
#define VITOF(a, n) ({ VV r_; __asm__("vcvt.f32.s32 %q0, %q1, #" #n : "=w"(r_) : "w"(a)); r_; })
#define VFTOI0(a) ({ VV r_; __asm__("vcvt.s32.f32 %q0, %q1" : "=w"(r_) : "w"(a)); r_; })
#define VFTOI(a, n) ({ VV r_; __asm__("vcvt.s32.f32 %q0, %q1, #" #n : "=w"(r_) : "w"(a)); r_; })
#define VSH(a, x, y, z, w) IW_SHUF4((a), x, y, z, w)
#define VLANE(v, n) vgetq_lane_f32((v), (n))
#else
typedef float VV __attribute__((vector_size(16)));
typedef uint32_t VM __attribute__((vector_size(16)));
IW_INLINE VV VLD(const void *p) { VV v; memcpy(&v, p, 16); return v; }
IW_INLINE void VST(void *p, VV v) { memcpy(p, &v, 16); }
#define VBC(b, n) IW_SHUF4((b), n, n, n, n)
#define VSPL(x) ((VV){(x), (x), (x), (x)})
#define VADD(a, b) ((a) + (b))
#define VSUB(a, b) ((a) - (b))
#define VMUL(a, b) ((a) * (b))
#define VMADD(acc, a, b) ((acc) + (a) * (b))
#define VMSUB(acc, a, b) ((acc) - (a) * (b))
#define VMULB(a, b, n) ((a) * VBC(b, n))
#define VMADDB(acc, a, b, n) ((acc) + (a) * VBC(b, n))
#define VMSUBB(acc, a, b, n) ((acc) - (a) * VBC(b, n))
#define VMULS(a, x) ((a) * VSPL(x))
#define VMADDS(acc, a, x) ((acc) + (a) * VSPL(x))
#define VMSUBS(acc, a, x) ((acc) - (a) * VSPL(x))
IW_INLINE VV VMAX(VV a, VV b) { VM m = (VM)(a > b); return (VV)(((VM)a & m) | ((VM)b & ~m)); }
IW_INLINE VV VMIN(VV a, VV b) { VM m = (VM)(a < b); return (VV)(((VM)a & m) | ((VM)b & ~m)); }
IW_INLINE VV VABS(VV a) { return (VV)((VM)a & 0x7FFFFFFFu); }
#define VMR32(a) IW_SHUF4((a), 1, 2, 3, 0)
#define VSEL(m, a, b) ((VV)(((VM)(a) & (m)) | ((VM)(b) & ~(m))))
#define VMASK(x, y, z, w) ((VM){(x) ? ~0u : 0u, (y) ? ~0u : 0u, (z) ? ~0u : 0u, (w) ? ~0u : 0u})
typedef int32_t VI_ __attribute__((vector_size(16)));
#define VITOF0(a) (__builtin_convertvector((VI_)(a), VV))
#define VITOF(a, n) (__builtin_convertvector((VI_)(a), VV) * (1.0f / (float)(1 << (n))))
IW_INLINE uint32_t CVTWS(float f);
IW_INLINE VV VFTOI_(VV a, float k) {
    VM r;
    for (int i = 0; i < 4; i++) r[i] = CVTWS(a[i] * k);
    return (VV)r;
}
#define VFTOI0(a) VFTOI_((a), 1.0f)
#define VFTOI(a, n) VFTOI_((a), (float)(1 << (n)))
#define VSH(a, x, y, z, w) IW_SHUF4((a), x, y, z, w)
#define VLANE(v, n) ((v)[n])
#endif

/* ------------------------------------------------------------------------------------------------ helpers */

#define SX(x) ((uint32_t)((int32_t)(x) >> 31))          /* the high word of a sign-extended 32-bit value */
#define U64(lo, hi) (((uint64_t)(hi) << 32) | (uint32_t)(lo))

IW_INLINE float I2F(uint32_t w) { float f; memcpy(&f, &w, 4); return f; }
IW_INLINE uint32_t F2I(float f) { uint32_t w; memcpy(&w, &f, 4); return w; }

/* cvt.w.s: truncation, saturating like the EE */
IW_INLINE uint32_t CVTWS(float f) {
    uint32_t w = F2I(f);
    if ((w & 0x7F800000u) >= 0x4F000000u) return (w & 0x80000000u) ? 0x80000000u : 0x7FFFFFFFu;
    return (uint32_t)(int32_t)f;
}
/* the EE has no infinities: a division by zero gives the largest float with the right sign */
IW_INLINE float FDIV(float a, float b) {
    if (IW_UNLIKELY(b == 0.0f)) {
        uint32_t s = (F2I(a) ^ F2I(b)) & 0x80000000u;
        return I2F(s | 0x7F7FFFFFu);
    }
    return a / b;
}
IW_INLINE float FSQRT(float a) { return sqrtf(fabsf(a)); }
IW_INLINE float FRSQRT(float a, float b) {
    float s = sqrtf(fabsf(b));
    return FDIV(a, s);
}
IW_INLINE float FMAX(float a, float b) { return a > b ? a : b; }
IW_INLINE float FMIN(float a, float b) { return a < b ? a : b; }

/* ------------------------------------------------------------------------------------------------ runtime entry points used by recompiled code */

void iw_syscall(CPU *c, uint8_t *m, uint32_t pc);
void iw_break(CPU *c, uint8_t *m, uint32_t pc, uint32_t code);
void iw_call(CPU *c, uint8_t *m, uint32_t target, uint32_t from);   /* indirect call (jalr) / indirect jump */
void iw_irq(CPU *c, uint8_t *m);                                    /* deliver pending interrupts */
void iw_cop0(CPU *c, uint8_t *m, uint32_t pc, uint32_t word);       /* cop0 instructions (ei, di, mfc0 ...) */
uint32_t iw_mfc0(CPU *c, uint32_t reg);
void iw_mtc0(CPU *c, uint32_t reg, uint32_t v);
void iw_vu0_callms(CPU *c, uint8_t *m, uint32_t addr);
void iw_unimpl(CPU *c, uint8_t *m, uint32_t pc, uint32_t word);

/* MMI helpers (runtime/mmi.c): Q in / Q out */
void mmi_op(CPU *c, int op, int sa, Q *d, const Q *s, const Q *t);
#include "mmi_impl.h"
#define mmi_op mmi_op_inline

#endif
