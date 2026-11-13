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
} CPU;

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
/* main memory through its uncached mirrors (0x20000000, and 0x30000000 "accelerated": the game writes its DMA
   packets there, millions of times a second in a fight): the offset, < IW_RAM_SIZE when it is one */
#define UCAB(a) (((a) & 0xEFFFFFFFu) ^ 0x20000000u)
#define UCOK(u) IW_LIKELY((u) < IW_RAM_SIZE)

static inline uint32_t LB(uint8_t *m, uint32_t a) {
    if (RAMOK(a)) return (uint32_t)(int32_t)(int8_t)m[a];
    uint32_t u = UCAB(a);
    return UCOK(u) ? (uint32_t)(int32_t)(int8_t)m[u] : (uint32_t)(int32_t)(int8_t)io_r8(a);
}
static inline uint32_t LBU(uint8_t *m, uint32_t a) {
    if (RAMOK(a)) return m[a];
    uint32_t u = UCAB(a);
    return UCOK(u) ? m[u] : (io_r8(a) & 0xFF);
}
static inline uint32_t LH(uint8_t *m, uint32_t a) {
    if (RAMOK(a)) return (uint32_t)(int32_t)*(int16_t *)(m + a);
    uint32_t u = UCAB(a);
    return UCOK(u) ? (uint32_t)(int32_t)*(int16_t *)(m + u) : (uint32_t)(int32_t)(int16_t)io_r16(a);
}
static inline uint32_t LHU(uint8_t *m, uint32_t a) {
    if (RAMOK(a)) return *(uint16_t *)(m + a);
    uint32_t u = UCAB(a);
    return UCOK(u) ? *(uint16_t *)(m + u) : (io_r16(a) & 0xFFFF);
}
static inline uint32_t LW(uint8_t *m, uint32_t a) {
    if (RAMOK(a)) return *(uint32_t *)(m + a);
    uint32_t u = UCAB(a);
    return UCOK(u) ? *(uint32_t *)(m + u) : io_r32(a);
}
static inline uint64_t LD(uint8_t *m, uint32_t a) {
    uint64_t v;
    if (RAMOK(a)) { memcpy(&v, m + a, 8); return v; }
    uint32_t u = UCAB(a);
    if (UCOK(u)) { memcpy(&v, m + u, 8); return v; }
    return io_r64(a);
}
static inline void LQ(uint8_t *m, uint32_t a, Q *out) {
    a &= ~15u;
    if (RAMOK(a)) { memcpy(out, m + a, 16); return; }
    uint32_t u = UCAB(a);
    if (UCOK(u)) memcpy(out, m + u, 16); else io_r128(a, out);
}
static inline void SB(uint8_t *m, uint32_t a, uint32_t v) {
    if (RAMOK(a)) { m[a] = (uint8_t)v; return; }
    uint32_t u = UCAB(a);
    if (UCOK(u)) m[u] = (uint8_t)v; else io_w8(a, v);
}
static inline void SH(uint8_t *m, uint32_t a, uint32_t v) {
    if (RAMOK(a)) { *(uint16_t *)(m + a) = (uint16_t)v; return; }
    uint32_t u = UCAB(a);
    if (UCOK(u)) *(uint16_t *)(m + u) = (uint16_t)v; else io_w16(a, v);
}
static inline void SW(uint8_t *m, uint32_t a, uint32_t v) {
    if (RAMOK(a)) { *(uint32_t *)(m + a) = v; return; }
    uint32_t u = UCAB(a);
    if (UCOK(u)) *(uint32_t *)(m + u) = v; else io_w32(a, v);
}
static inline void SD(uint8_t *m, uint32_t a, uint64_t v) {
    if (RAMOK(a)) { memcpy(m + a, &v, 8); return; }
    uint32_t u = UCAB(a);
    if (UCOK(u)) memcpy(m + u, &v, 8); else io_w64(a, v);
}
static inline void SQ(uint8_t *m, uint32_t a, const Q *v) {
    a &= ~15u;
    if (RAMOK(a)) { memcpy(m + a, v, 16); return; }
    uint32_t u = UCAB(a);
    if (UCOK(u)) memcpy(m + u, v, 16); else io_w128(a, v);
}
/* the same for addresses known to be in main memory (stack, small data) */
#define LWr(m, a) (*(uint32_t *)((m) + (a)))
#define SWr(m, a, v) (*(uint32_t *)((m) + (a)) = (v))

static inline float LWC1(uint8_t *m, uint32_t a) { uint32_t w = LW(m, a); float f; memcpy(&f, &w, 4); return f; }
static inline void SWC1(uint8_t *m, uint32_t a, float f) { uint32_t w; memcpy(&w, &f, 4); SW(m, a, w); }

/* unaligned word / doubleword pieces (lwl lwr swl swr ldl ldr sdl sdr), little-endian */
static inline uint32_t LWL(uint8_t *m, uint32_t a, uint32_t rt) {
    uint32_t sh = (a & 3) * 8, w = LW(m, a & ~3u);
    uint32_t mask = 0x00FFFFFFu >> sh;
    return (rt & mask) | (w << (24 - sh));
}
static inline uint32_t LWR(uint8_t *m, uint32_t a, uint32_t rt) {
    uint32_t sh = (a & 3) * 8, w = LW(m, a & ~3u);
    uint32_t mask = sh ? (0xFFFFFF00u << (24 - sh)) : 0;
    return (rt & mask) | (w >> sh);
}
static inline void SWL(uint8_t *m, uint32_t a, uint32_t rt) {
    uint32_t sh = (a & 3) * 8, w = LW(m, a & ~3u);
    uint32_t mask = sh == 24 ? 0 : (0xFFFFFFFFu << (sh + 8));
    SW(m, a & ~3u, (w & mask) | (rt >> (24 - sh)));
}
static inline void SWR(uint8_t *m, uint32_t a, uint32_t rt) {
    uint32_t sh = (a & 3) * 8, w = LW(m, a & ~3u);
    uint32_t mask = sh ? (0xFFFFFFFFu >> (32 - sh)) : 0;
    SW(m, a & ~3u, (w & mask) | (rt << sh));
}
static inline uint64_t LDL(uint8_t *m, uint32_t a, uint64_t rt) {
    uint32_t sh = (a & 7) * 8;
    uint64_t d = LD(m, a & ~7u);
    uint64_t mask = 0x00FFFFFFFFFFFFFFull >> sh;
    return (rt & mask) | (d << (56 - sh));
}
static inline uint64_t LDR(uint8_t *m, uint32_t a, uint64_t rt) {
    uint32_t sh = (a & 7) * 8;
    uint64_t d = LD(m, a & ~7u);
    uint64_t mask = sh ? (0xFFFFFFFFFFFFFF00ull << (56 - sh)) : 0;
    return (rt & mask) | (d >> sh);
}
static inline void SDL(uint8_t *m, uint32_t a, uint64_t rt) {
    uint32_t sh = (a & 7) * 8;
    uint64_t d = LD(m, a & ~7u);
    uint64_t mask = sh == 56 ? 0 : (0xFFFFFFFFFFFFFFFFull << (sh + 8));
    SD(m, a & ~7u, (d & mask) | (rt >> (56 - sh)));
}
static inline void SDR(uint8_t *m, uint32_t a, uint64_t rt) {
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
#define VLD(p) vld1q_f32((const float *)(p))
#define VST(p, v) vst1q_f32((float *)(p), (v))
#define VHALF_(b, n) ((n) < 2 ? vget_low_f32(b) : vget_high_f32(b))
#define VBC(b, n) vdupq_lane_f32(VHALF_(b, n), (n) & 1)
#define VSPL(x) vdupq_n_f32(x)
#define VADD(a, b) vaddq_f32((a), (b))
#define VSUB(a, b) vsubq_f32((a), (b))
#define VMUL(a, b) vmulq_f32((a), (b))
#define VMADD(acc, a, b) vmlaq_f32((acc), (a), (b))
#define VMSUB(acc, a, b) vmlsq_f32((acc), (a), (b))
#define VMULB(a, b, n) vmulq_lane_f32((a), VHALF_(b, n), (n) & 1)
#define VMADDB(acc, a, b, n) vmlaq_lane_f32((acc), (a), VHALF_(b, n), (n) & 1)
#define VMSUBB(acc, a, b, n) vmlsq_lane_f32((acc), (a), VHALF_(b, n), (n) & 1)
#define VMULS(a, x) vmulq_n_f32((a), (x))
#define VMADDS(acc, a, x) vmlaq_n_f32((acc), (a), (x))
#define VMSUBS(acc, a, x) vmlsq_n_f32((acc), (a), (x))
#define VMAX(a, b) vmaxq_f32((a), (b))
#define VMIN(a, b) vminq_f32((a), (b))
#define VABS(a) vabsq_f32(a)
#define VMR32(a) vextq_f32((a), (a), 1)
#define VSEL(m, a, b) vbslq_f32((m), (a), (b))
#define VMASK(x, y, z, w) ((VM){(x) ? ~0u : 0u, (y) ? ~0u : 0u, (z) ? ~0u : 0u, (w) ? ~0u : 0u})
#define VITOF0(a) vcvtq_f32_s32(vreinterpretq_s32_f32(a))
#define VITOF(a, n) vcvtq_n_f32_s32(vreinterpretq_s32_f32(a), n)
#define VFTOI0(a) vreinterpretq_f32_s32(vcvtq_s32_f32(a))
#define VFTOI(a, n) vreinterpretq_f32_s32(vcvtq_n_s32_f32((a), n))
#define VSH(a, x, y, z, w) __builtin_shuffle((a), (VM){x, y, z, w})
#else
typedef float VV __attribute__((vector_size(16)));
typedef uint32_t VM __attribute__((vector_size(16)));
static inline VV VLD(const void *p) { VV v; memcpy(&v, p, 16); return v; }
static inline void VST(void *p, VV v) { memcpy(p, &v, 16); }
#define VBC(b, n) __builtin_shuffle((b), (VM){n, n, n, n})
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
static inline VV VMAX(VV a, VV b) { VM m = (VM)(a > b); return (VV)(((VM)a & m) | ((VM)b & ~m)); }
static inline VV VMIN(VV a, VV b) { VM m = (VM)(a < b); return (VV)(((VM)a & m) | ((VM)b & ~m)); }
static inline VV VABS(VV a) { return (VV)((VM)a & 0x7FFFFFFFu); }
#define VMR32(a) __builtin_shuffle((a), (VM){1, 2, 3, 0})
#define VSEL(m, a, b) ((VV)(((VM)(a) & (m)) | ((VM)(b) & ~(m))))
#define VMASK(x, y, z, w) ((VM){(x) ? ~0u : 0u, (y) ? ~0u : 0u, (z) ? ~0u : 0u, (w) ? ~0u : 0u})
typedef int32_t VI_ __attribute__((vector_size(16)));
#define VITOF0(a) (__builtin_convertvector((VI_)(a), VV))
#define VITOF(a, n) (__builtin_convertvector((VI_)(a), VV) * (1.0f / (float)(1 << (n))))
static inline uint32_t CVTWS(float f);
static inline VV VFTOI_(VV a, float k) {
    VM r;
    for (int i = 0; i < 4; i++) r[i] = CVTWS(a[i] * k);
    return (VV)r;
}
#define VFTOI0(a) VFTOI_((a), 1.0f)
#define VFTOI(a, n) VFTOI_((a), (float)(1 << (n)))
#define VSH(a, x, y, z, w) __builtin_shuffle((a), (VM){x, y, z, w})
#endif

/* ------------------------------------------------------------------------------------------------ helpers */

#define SX(x) ((uint32_t)((int32_t)(x) >> 31))          /* the high word of a sign-extended 32-bit value */
#define U64(lo, hi) (((uint64_t)(hi) << 32) | (uint32_t)(lo))

static inline float I2F(uint32_t w) { float f; memcpy(&f, &w, 4); return f; }
static inline uint32_t F2I(float f) { uint32_t w; memcpy(&w, &f, 4); return w; }

/* cvt.w.s: truncation, saturating like the EE */
static inline uint32_t CVTWS(float f) {
    uint32_t w = F2I(f);
    if ((w & 0x7F800000u) >= 0x4F000000u) return (w & 0x80000000u) ? 0x80000000u : 0x7FFFFFFFu;
    return (uint32_t)(int32_t)f;
}
/* the EE has no infinities: a division by zero gives the largest float with the right sign */
static inline float FDIV(float a, float b) {
    if (IW_UNLIKELY(b == 0.0f)) {
        uint32_t s = (F2I(a) ^ F2I(b)) & 0x80000000u;
        return I2F(s | 0x7F7FFFFFu);
    }
    return a / b;
}
static inline float FSQRT(float a) { return sqrtf(fabsf(a)); }
static inline float FRSQRT(float a, float b) {
    float s = sqrtf(fabsf(b));
    return FDIV(a, s);
}
static inline float FMAX(float a, float b) { return a > b ? a : b; }
static inline float FMIN(float a, float b) { return a < b ? a : b; }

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

#endif
