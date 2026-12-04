/*
 * VU1: the vertex unit. The game uploads nine vertex programs (its own machine code for this unit) and, per
 * object, a block of matrices and vertices; the program transforms, lights and clips them and "kicks" finished
 * GIF packets to the GS. This file is an interpreter for the unit, so the ORIGINAL programs run unchanged:
 *     VIF1 UNPACK / MPG / MSCAL  ->  VU1 memory and program  ->  interpreter  ->  XGKICK  ->  GIF (gs_core.c)
 * It is the reference for the 3D scene, as gs_core.c's rasteriser is for the GS: once the picture is right, each
 * program can be replaced by a GPU vertex shader that is checked against it.
 *
 * Implemented: the instructions the nine programs use (see docs/port/README.md for the survey) and a few
 * neighbours; anything else is counted and reported once. Timing: the Q register's latency and the four-step
 * delay of the clipping flags are modelled (the programs read them), MAC / status flags are not (never read).
 * Arithmetic is the host's float unit with infinities and NaNs clamped: this is drawing, not simulation.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <sys/stat.h>
uint64_t rt_now_us(void);
#include "gs_internal.h"
#include "pc_debug.h"
void rt_log(const char *fmt, ...);
int rt_log_once(const char *key, const char *fmt, ...);

#include "vu1_state.h"
#include "hv_block.h"
VuJob *vu_wk_slot(void);
uint8_t *vu_wk_inbuf(uint32_t bytes);
int vu_wk_copies(void);
void vu_wk_publish(void);
void vu_wk_drain(void);
void vu_wk_conflict(uint32_t lo, uint32_t len);
int vu_wk_active(void);

VuState gVu1;
extern int g_vu_poison;
#ifndef PLATFORM_VITA
static uint32_t sMicroFrame[0x800], sPoisonFrame = 1;   /* (IW_VU_POISON=3, GsVu1_FrameEnd) */
static uint64_t sStaleProg, sFreshProg;
#endif
#define vu gVu1

/* n bytes the same (the programs' words against micro memory: some 300 uploads a picture compared whole; newlib's
   memcmp goes a word at a time, this 64 bytes) */
#ifdef IW_PC_DEBUG
int g_batch_log = -1;   /* (IW_BATCH_LOG=n: the n-th list of a fight logged) */
static int batch_log_now(void) {
    extern int g_in_fight;
    static unsigned last = ~0u, seen;
    static int at = -1;
    if (gGsFrame != last) {
        last = gGsFrame;
        if (g_in_fight && at < 0 && ++seen == (unsigned)g_batch_log) at = (int)gGsFrame;
    }
    return at >= 0 && (int)gGsFrame >= at && (int)gGsFrame < at + 3;
}
#endif
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
static int bytes_equal(const void *a, const void *b, uint32_t n) {
    const uint8_t *p = (const uint8_t *)a, *q = (const uint8_t *)b;
    for (; n >= 64; n -= 64, p += 64, q += 64) {
        uint8x16_t d = veorq_u8(vld1q_u8(p), vld1q_u8(q));
        d = vorrq_u8(d, veorq_u8(vld1q_u8(p + 16), vld1q_u8(q + 16)));
        d = vorrq_u8(d, veorq_u8(vld1q_u8(p + 32), vld1q_u8(q + 32)));
        d = vorrq_u8(d, veorq_u8(vld1q_u8(p + 48), vld1q_u8(q + 48)));
        uint64x2_t w = vreinterpretq_u64_u8(d);
        if (vgetq_lane_u64(w, 0) | vgetq_lane_u64(w, 1))
            return 0;
    }
    return n == 0 || memcmp(p, q, n) == 0;
}
#else
static int bytes_equal(const void *a, const void *b, uint32_t n) { return memcmp(a, b, n) == 0; }
#endif

/* (build 224) 16 bytes the same, inline: the library's memcmp a call each, ~1200 a picture (the placed strips' s t q
   checks, the lean hint's quadword) */
static inline int eq16(const void *a, const void *b) {
    uint32_t x[4], y[4];
    memcpy(x, a, 16);
    memcpy(y, b, 16);
    return ((x[0] ^ y[0]) | (x[1] ^ y[1]) | (x[2] ^ y[2]) | (x[3] ^ y[3])) == 0;
}

/* quadwords copied inline (the unpacks into VU memory, the kicks out of it: some 10000 copies a picture of a few
   hundred bytes each, through the library's memcpy a call and its size checks each) */
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
static inline __attribute__((always_inline)) void qcopy(uint8_t *d, const uint8_t *s, uint32_t nq) {
    for (; nq >= 4; nq -= 4, d += 64, s += 64) {
        uint32x4_t a = vld1q_u32((const uint32_t *)s), b = vld1q_u32((const uint32_t *)(s + 16));
        uint32x4_t c = vld1q_u32((const uint32_t *)(s + 32)), e = vld1q_u32((const uint32_t *)(s + 48));
        vst1q_u32((uint32_t *)d, a);
        vst1q_u32((uint32_t *)(d + 16), b);
        vst1q_u32((uint32_t *)(d + 32), c);
        vst1q_u32((uint32_t *)(d + 48), e);
    }
    for (; nq; nq--, d += 16, s += 16)
        vst1q_u32((uint32_t *)d, vld1q_u32((const uint32_t *)s));
}
#else
static inline void qcopy(uint8_t *d, const uint8_t *s, uint32_t nq) { memcpy(d, s, nq * 16); }
#endif
/* the same for the unpacks, the source read ahead (IW_UNPACK_PLD bytes, 256; 0 off; IW_AB=upld off every other
   period): the VIF data comes from main memory (or the L2) and the copy waited for each line in turn, a fifth of the
   draw thread in a fight (r80b: unpack_body 22.6%, nearly all of it its loop's loads); the read-ahead runs on past
   the unpack's own data into what follows it in the VIF stream (the next command and its data) */
static uint32_t s_upld = 0xFFFFFFFFu;
static inline uint32_t upld(void) {
    extern volatile uint32_t g_ab_mask;
    if (__builtin_expect(s_upld == 0xFFFFFFFFu, 0)) {
        const char *e = getenv("IW_UNPACK_PLD");
        s_upld = e ? (uint32_t)atoi(e) & ~31u : 256u;
        rt_log("VU1: the unpacks read their data %u bytes ahead (IW_UNPACK_PLD)", s_upld);
    }
    return (g_ab_mask & 512u) ? 0 : s_upld;
}
static inline __attribute__((always_inline)) void qcopy_pf(uint8_t *d, const uint8_t *s, uint32_t nq, uint32_t pf) {
    if (!pf) {
        qcopy(d, s, nq);
        return;
    }
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    __builtin_prefetch(s + pf - 32);
    for (; nq >= 4; nq -= 4, d += 64, s += 64) {
        __builtin_prefetch(s + pf);
        __builtin_prefetch(s + pf + 32);
        uint32x4_t a = vld1q_u32((const uint32_t *)s), b = vld1q_u32((const uint32_t *)(s + 16));
        uint32x4_t c = vld1q_u32((const uint32_t *)(s + 32)), e = vld1q_u32((const uint32_t *)(s + 48));
        vst1q_u32((uint32_t *)d, a);
        vst1q_u32((uint32_t *)(d + 16), b);
        vst1q_u32((uint32_t *)(d + 32), c);
        vst1q_u32((uint32_t *)(d + 48), e);
    }
    if (nq)
        __builtin_prefetch(s + pf);
    for (; nq; nq--, d += 16, s += 16)
        vst1q_u32((uint32_t *)d, vld1q_u32((const uint32_t *)s));
#else
    qcopy(d, s, nq);
#endif
}
#ifndef PLATFORM_VITA
static void poison_scan_k(const uint8_t *p, uint32_t len);   /* (IW_VU_POISON, below) */
#endif
static uint32_t sUpMemoN;   /* (GsVu1_Program's memo of the uploads, below) */
static uint64_t sUpMemoCover;

static void sigs_unknown(void);   /* (micro memory's blocks: below) */
/* See Gs_StateKeep (gs_core.c): the vertex unit's memory and loaded programs, kept (0) or brought back (1). */
static void micro_sync(void);
void GsVu1_StateKeep(int restore) {
    static unsigned char *kept;
    vu_wk_drain();
    micro_sync();   /* (micro memory whole, kept or put back) */
    if (!restore) {
        if (kept == NULL) {
            kept = malloc(sizeof(vu));
        }
        memcpy(kept, &vu, sizeof(vu));
    } else if (kept != NULL) {
        memcpy(&vu, kept, sizeof(vu));
        sUpMemoN = 0;   /* (micro memory as it was: what was remembered of it may not hold) */
        sUpMemoCover = 0;
        sigs_unknown();   /* (nor its blocks' keys) */
    }
}

static unsigned sUnknown[2][128];
static unsigned sStatRuns, sStatInstr, sStatKicks;
static unsigned sProgSize;
static unsigned sHle; /* program calls served by shader versions this frame */
static struct { unsigned size, runs, instr, kicks; } sProg[16]; /* per loaded program, this frame */

#define clampf vu_clampf

/* ---------------------------------------------------------------------------------------------- VIF1 side */

void GsVu1_SetCycle(uint32_t cl, uint32_t wl) { vu.cl = cl; vu.wl = wl; }
void GsVu1_SetBase(uint32_t v) { vu.base = v & 0x3FF; }
void GsVu1_SetOffset(uint32_t v) { vu.ofst = v & 0x3FF; vu.dbf = 0; vu.tops = vu.base; }
void GsVu1_SetItop(uint32_t v) { vu.itops = v & 0x3FF; }
void GsVu1_SetMode(uint32_t v) { vu.mode = v & 3; }
void GsVu1_SetMask(uint32_t v) { vu.mask = v; }
void GsVu1_SetRow(const uint32_t *v) { memcpy(vu.row, v, 16); }
void GsVu1_SetCol(const uint32_t *v) { memcpy(vu.col, v, 16); }

/* ---- recompiled programs (vu1_state.h): which of them are in micro memory, found again after each upload ---- */
static int sKickMute;   /* IW_VU_CHECK: the compiled run of a call that the interpreter runs again draws nothing */
static void run(uint32_t start);
static int sRecOn = -1;        /* IW_VU_REC=0: always the interpreter */
static int sRecDirty = 1;
static int sRecValid[64], sRecNValid;
static uint32_t sUpStart, sUpEnd;   /* the program being uploaded: its extent in micro memory (bytes) */
static unsigned sRecCalls, sRecMiss;
/* per compiled program (index in gVu1Rec; the last slot: the interpreter): calls, time (one call in 16 timed, x16),
   GIF qwords kicked, for the perf report's vu1 line */
#define VSTAT_N 80
static volatile uint32_t sVsCalls[VSTAT_N], sVsKickQw[VSTAT_N];
static volatile uint64_t sVsUs[VSTAT_N];
static int sVsCur = VSTAT_N - 1;

/* native batch loops of the programs in micro memory: by continuation pc (one table entry each; 0: none) */
static int16_t sNatAt[0x800];
static int sNatOn = -1;   /* IW_VU_NATIVE=0: never */
static uint16_t sNatSet[256];   /* the entries of sNatAt set by the last match (only those cleared again: the game
                                   uploads a program some 300 times a picture, and clearing all 4 KB each time was
                                   1.2 MB of writes a picture) */
static int sNatNSet = -1;
static void nat_match(void) {
    if (sNatNSet < 0) {
        memset(sNatAt, 0xFF, sizeof sNatAt);
        sNatNSet = 0;
    }
    for (int k = 0; k < sNatNSet; k++)
        sNatAt[sNatSet[k]] = -1;
    /* (build 197: each compiled program's native entries listed once, not looked for among all of them at every
       match: ~11000 matches a minute of fight) */
    static int16_t *byrec;     /* the native entries of compiled program r: byrec[byrec_at[r] .. byrec_at[r + 1]) */
    static uint16_t byrec_at[257];
    if (!byrec) {
        int nr = gVu1RecCount < 256 ? gVu1RecCount : 256, tot = 0;
        byrec = malloc(sizeof(int16_t) * (size_t)(gVu1NativeCount + 1));
        for (int r = 0; r < nr; r++) {
            byrec_at[r] = (uint16_t)tot;
            for (int i = 0; i < gVu1NativeCount && byrec; i++)
                if (gVu1Native[i].hash == gVu1Rec[r].hash && gVu1Native[i].start == gVu1Rec[r].start && tot < gVu1NativeCount)
                    byrec[tot++] = (int16_t)i;
        }
        byrec_at[nr] = (uint16_t)tot;
    }
    int n = 0, over = 0;
    for (int v = 0; v < sRecNValid; v++) {
        int r = sRecValid[v];
        for (int k = byrec_at[r]; k < byrec_at[r + 1]; k++) {
            int i = byrec[k];
            uint16_t e = (uint16_t)(gVu1Native[i].entry & 0x7FF);
            sNatAt[e] = (int16_t)i;
            if (n < 256)
                sNatSet[n++] = e;
            else
                over = 1;
        }
    }
    sNatNSet = over ? -1 : n;   /* (too many to track: all cleared next time) */
}
/* the programs' words (gen-usa/vu1_words.c, tools/vu/vuwords.py; weak: without them, hashes) */
typedef struct VuRecWords { uint32_t start, count; uint64_t hash; const uint32_t *words; } VuRecWords;
extern const VuRecWords gVu1RecWords[] __attribute__((weak));
extern const int gVu1RecWordsCount __attribute__((weak));
static const uint32_t *sRecWords[256];       /* by gVu1Rec index */
static uint8_t sRecIs[256];                 /* in micro memory as of the last match */
static uint32_t sDirtyLo = 0, sDirtyHi = 0x4000;   /* micro memory uploaded since the last match (bytes) */
/* Micro memory's state by what wrote it (builds 122-123): a list of its stretches, each with the key of the upload
   whose words it holds (where they came from in main memory, how many, where they went, a few of them: the same key,
   the same words) and where that upload began, so a state of micro memory has a signature, and the match's result
   (which compiled programs are in it) is remembered by it: the game sends its programs A B A B at the same places,
   some 300 uploads a picture, and the match (comparing words against the programs' known ones) was a twelfth of the
   draw thread (r117a: GsVu1_Program 4.1%, rec_match 2.5%, bytes_equal 2.4%). A stretch from elsewhere than main
   memory has key 0: no signature then. (Build 122 kept a key per 64-byte block: some 100 64-bit mixes an upload, on
   the Vita's 32-bit cores dearer than the match it saved: r122a.) IW_VU_SIG=0: off; IW_VU_SIG_CHECK=1 (PC): the
   match worked out as well, and compared. */
#define SPAN_N 64
typedef struct { uint64_t k; uint32_t org, lo, hi; } Span;
static Span sSpan[SPAN_N];   /* (sorted, not overlapping, all of micro memory) */
static int sSpanN = -1, sSpanUnknown;   /* (sSpanN -1: not set up; sSpanUnknown: stretches with key 0, or too many) */
static int sSigOn = -1;
#define SIGM_N 128
static struct { uint64_t sig; uint64_t is[4]; uint8_t nv, v[64]; } sSigMemo[SIGM_N];   /* (nv, v: the programs found,
                                                         in order, when 64 or fewer: build 197; nv 255 otherwise) */
static unsigned sSigHits, sSigMiss, sSigNone, sUpcHits, sUpcMiss;
static inline uint64_t blk_mix(uint32_t b, uint64_t k) {
    uint64_t x = k ^ (0x9E3779B97F4A7C15ull * (b + 1));
    x ^= x >> 31;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 29;
    return x;
}
static void span_reset(uint64_t k) {
    sSpan[0].k = k;
    sSpan[0].org = 0;
    sSpan[0].lo = 0;
    sSpan[0].hi = 0x4000;
    sSpanN = 1;
    sSpanUnknown = !k;
}
static void blk_upload(uint32_t lo, uint32_t hi, uint64_t k) {
    if (sSpanN < 0) span_reset(1);   /* (key 1: zeros, as at the start) */
    if (hi > 0x4000) hi = 0x4000;
    if (lo >= hi) return;
    static Span t[SPAN_N + 2];
    int n = 0, unk = !k, over = 0;
    for (int i = 0; i < sSpanN; i++) {
        if (sSpan[i].hi <= lo) { t[n] = sSpan[i]; unk += !t[n].k; n++; continue; }
        if (sSpan[i].lo >= hi) continue;
        if (sSpan[i].lo < lo) { t[n] = sSpan[i]; t[n].hi = lo; unk += !t[n].k; n++; }
    }
    t[n].k = k; t[n].org = lo; t[n].lo = lo; t[n].hi = hi; n++;
    for (int i = 0; i < sSpanN; i++) {
        if (sSpan[i].hi <= hi) continue;
        if (n >= SPAN_N) { over = 1; break; }
        t[n] = sSpan[i];
        if (t[n].lo < hi) t[n].lo = hi;
        unk += !t[n].k;
        n++;
    }
    if (over) {   /* (too many stretches: micro memory as one unknown one till something resets it) */
        span_reset(0);
        return;
    }
    memcpy(sSpan, t, (size_t)n * sizeof sSpan[0]);
    sSpanN = n;
    sSpanUnknown = unk;
}
static uint64_t span_sig(void) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (int i = 0; i < sSpanN; i++)
        h = blk_mix(sSpan[i].lo ^ (sSpan[i].hi << 16), h ^ sSpan[i].k ^ ((uint64_t)sSpan[i].org << 40));
    return h;
}
/* does micro memory hold [lo, hi) as an upload with key k would leave it (the same words already there)? */
static int blk_holds(uint32_t lo, uint32_t hi, uint64_t k) {
    if (!k || sSpanN < 0 || hi > 0x4000) return 0;
    for (int i = 0; i < sSpanN; i++)
        if (sSpan[i].lo <= lo && sSpan[i].hi >= hi)
            return sSpan[i].k == k && sSpan[i].org == lo;
    return 0;
}
static void sigs_unknown(void) {   /* (micro memory changed under the keys: none known, all of it matched again) */
    span_reset(0);
    sRecDirty = 1;
    sDirtyLo = 0;
    sDirtyHi = 0x4000;
}
/* Micro memory's pieces not copied yet (build 162): a program piece the upload pool has (the game's A B A B, ~300 a
   picture, 1-1.5 KB each) is left in the pool and only noted here. The compiled programs and the native loops never
   read micro memory, only the interpreter and the match's compares do, and those copy the pieces in first
   (micro_sync). The pieces never overlap one another: an upload over part of one copies that one in first, over all
   of it forgets it; the pool's writes copy in the pieces they would go over. IW_VU_LAZY=0: copied at once. */
#define LZ_N 24
static struct { uint32_t lo, len, pos; } sLz[LZ_N];
static int sLzN, sLzOn = -1;
static uint8_t *sUpPool;   /* (the upload pool: GsVu1_Program) */
static unsigned sLzPut, sLzSync, sLzSyncPieces;
static void micro_sync(void) {
    if (!sLzN)
        return;
    sLzSync++;
    for (int k = 0; k < sLzN; k++)
        memcpy(&vu.micro[sLz[k].lo], sUpPool + sLz[k].pos, sLz[k].len);
    sLzSyncPieces += (unsigned)sLzN;
    sLzN = 0;
}
/* micro memory [lo, hi) about to be written: the pieces under it that it covers whole forgotten, the others copied in */
static void lz_cover(uint32_t lo, uint32_t hi) {
    int n = 0;
    for (int k = 0; k < sLzN; k++) {
        uint32_t a = sLz[k].lo, b = a + sLz[k].len;
        if (b <= lo || a >= hi) { sLz[n++] = sLz[k]; continue; }
        if (a >= lo && b <= hi) continue;
        memcpy(&vu.micro[a], sUpPool + sLz[k].pos, sLz[k].len);
        sLzSyncPieces++;
    }
    sLzN = n;
}
/* the pool's [p0, p1) about to be written: the pieces in it copied in */
static void lz_pool_write(uint32_t p0, uint32_t p1) {
    int n = 0;
    for (int k = 0; k < sLzN; k++) {
        if (sLz[k].pos + sLz[k].len <= p0 || sLz[k].pos >= p1) { sLz[n++] = sLz[k]; continue; }
        memcpy(&vu.micro[sLz[k].lo], sUpPool + sLz[k].pos, sLz[k].len);
        sLzSyncPieces++;
    }
    sLzN = n;
}
static uint64_t sCmpBytes[4];   /* (the perf report) bytes compared: uploads against micro memory, programs' words in
                                   the match (wholly inside the run, partly), hashed in the match */
static unsigned sMemoHits, sMemoMiss;   /* (the report's "matches from memory": the signature memo's, below) */
static uint64_t sUpSig;
static uint64_t sWarmCold, sWarmWarm, sWarmN, sWarmVerts;   /* (IW_VU_WARM) */
static uint16_t sRecS[256], sRecE[256];   /* (gVu1Rec[].start / .end, 0xFFFF past micro memory: the match's loop
                                              reads these 1 KB, not the 24-byte entries, cache misses each, r108a) */
static void rec_match(void) {
    static int init;
    if (!init) {
        for (int i = 0; i < gVu1RecCount && i < 256; i++) {
            sRecS[i] = (uint16_t)(gVu1Rec[i].start < 0xFFFF ? gVu1Rec[i].start : 0xFFFF);
            sRecE[i] = (uint16_t)(gVu1Rec[i].end < 0xFFFF ? gVu1Rec[i].end : 0xFFFF);
        }
        init = 1;
        if (&gVu1RecWordsCount != NULL && gVu1RecWords != NULL)
            for (int i = 0; i < gVu1RecCount && i < 256; i++)
                for (int j = 0; j < gVu1RecWordsCount; j++)
                    if (gVu1RecWords[j].start == gVu1Rec[i].start && gVu1RecWords[j].hash == gVu1Rec[i].hash &&
                        gVu1RecWords[j].count * 4 == gVu1Rec[i].end - gVu1Rec[i].start)
                        sRecWords[i] = gVu1RecWords[j].words;
    }
    /* micro memory in a state seen before (its stretches' signature, span_sig): the match's result remembered */
    extern volatile uint32_t g_ab_mask;
    if (sSigOn < 0)
        sSigOn = !(getenv("IW_VU_SIG") && atoi(getenv("IW_VU_SIG")) == 0);
    int sig_slot = -1;
    uint64_t msig = 0;
    int i = 0;
    if (sSigOn && !(g_ab_mask & (1u << 22)) && sSpanN > 0 && !sSpanUnknown) {   /* (IW_AB=vsig: off by turns) */
        msig = span_sig();
        int h = (int)((msig ^ (msig >> 32)) & (SIGM_N - 1));
        if (sSigMemo[h].sig == msig) {
#ifdef IW_PC_DEBUG
            static int chk = -1;
            if (chk < 0) chk = getenv("IW_VU_SIG_CHECK") != NULL;
            if (!chk)
#endif
            {
                sSigHits++;
                sMemoHits++;
                int nrec_ = gVu1RecCount < 256 ? gVu1RecCount : 256;
                if (sSigMemo[h].nv <= 64) {   /* (the list as it was made: the programs in order) */
                    memset(sRecIs, 0, (size_t)nrec_);
                    sRecNValid = sSigMemo[h].nv;
                    for (int k = 0; k < sRecNValid; k++) {
                        sRecValid[k] = sSigMemo[h].v[k];
                        sRecIs[sSigMemo[h].v[k]] = 1;
                    }
                    goto matched_list;
                }
                for (int k = 0; k < nrec_; k++)
                    sRecIs[k] = (uint8_t)((sSigMemo[h].is[k >> 6] >> (k & 63)) & 1);
                goto matched;
            }
        }
        sig_slot = h;
        sSigMiss++;
    } else
        sSigNone++;
    sMemoMiss++;
    /* only the programs overlapping what was uploaded can have changed; those with their words are compared word
       for word (most differ in the first few), the others hashed */
    int nrec = gVu1RecCount < 256 ? gVu1RecCount : 256;
    while (i < nrec) {
        uint32_t start = sRecS[i], pos = start;
        uint64_t h = 1469598103934665603ull;
        for (; i < nrec && sRecS[i] == start; i++) {
            uint32_t end = sRecE[i];
            if (end <= sDirtyLo || start >= sDirtyHi)
                continue;   /* (as it was) */
            if (end > sizeof(vu.micro)) {
                sRecIs[i] = 0;
                continue;
            }
            micro_sync();   /* (the pieces not copied in yet: read now) */
            if (sRecWords[i]) {
                sRecIs[i] = bytes_equal(&vu.micro[start], sRecWords[i], end - start);
                if (sRecIs[i])   /* (the equal ones read all of it; most differ in the first few words) */
                    sCmpBytes[start >= sDirtyLo && end <= sDirtyHi ? 1 : 2] += end - start;
                continue;
            }
            sCmpBytes[3] += end - pos;
            for (; pos < end; pos += 4) {
                uint32_t w;
                memcpy(&w, &vu.micro[pos], 4);
                h = (h ^ w) * 1099511628211ull;
            }
            sRecIs[i] = h == gVu1Rec[i].hash;
        }
    }
    if (sig_slot >= 0) {   /* (this state's result, for the next time micro memory is in it) */
#ifdef IW_PC_DEBUG
        if (sSigMemo[sig_slot].sig == msig) {   /* (IW_VU_SIG_CHECK: what the memo would have said, compared) */
            static unsigned nchk, nbad;
            int bad = 0;
            for (int k = 0; k < gVu1RecCount && k < 256; k++)
                bad |= sRecIs[k] != (uint8_t)((sSigMemo[sig_slot].is[k >> 6] >> (k & 63)) & 1);
            nchk++;
            if (bad) { nbad++; rt_log("VU1 signature check: the memo was wrong (%u of %u)", nbad, nchk); }
            else if (nchk % 20000 == 0) rt_log("VU1 signature check: %u right, %u wrong", nchk - nbad, nbad);
        }
#endif
        sSigMemo[sig_slot].sig = msig;
        memset(sSigMemo[sig_slot].is, 0, sizeof sSigMemo[sig_slot].is);
        int nv = 0;
        for (int k = 0; k < gVu1RecCount && k < 256; k++)
            if (sRecIs[k]) {
                sSigMemo[sig_slot].is[k >> 6] |= 1ull << (k & 63);
                if (nv < 64)
                    sSigMemo[sig_slot].v[nv] = (uint8_t)k;
                nv++;
            }
        sSigMemo[sig_slot].nv = (uint8_t)(nv <= 64 ? nv : 255);
    }
matched:
    sRecNValid = 0;
    for (i = 0; i < gVu1RecCount && i < 256; i++)
        if (sRecIs[i] && sRecNValid < 64)
            sRecValid[sRecNValid++] = i;
matched_list:
    sRecDirty = 0;
    sDirtyLo = 0x4000;
    sDirtyHi = 0;
    sUpSig = 0;
    nat_match();
}

/* runs the call in a recompiled program if the one in micro memory is one; 0: not (the interpreter runs it) */
uint64_t rt_now_us(void);
#ifdef IW_PC_DEBUG
static void vu_up_ring_log(void);
#endif
static int rec_call(uint32_t pc) {
    if (sRecOn < 0) {
        sRecOn = !(getenv("IW_VU_REC") && atoi(getenv("IW_VU_REC")) == 0);
        rt_log("VU1: %d programs compiled ahead of time%s", gVu1RecCount, sRecOn ? "" : " (not used: IW_VU_REC=0)");
    }
    if (!sRecOn) {
        return 0;
    }
    if (sRecDirty) {
        { uint8_t w_ = g_draw_where; g_draw_where = DRW_MATCH; rec_match(); g_draw_where = w_; }
    }
    for (int k = sRecNValid - 1; k >= 0; k--) {
        const VuRecProg *p = &gVu1Rec[sRecValid[k]];
        if (pc * 8 >= p->start && pc * 8 < p->end) {
#ifdef IW_PC_DEBUG
            {
                /* IW_VU_REC_DUMP=file: a sample of the calls (pc and the whole state before) for tools/vu/vuharness.c,
                   which runs them through the compiled code built for the Vita's CPU (under qemu) */
                static FILE *df;
                static int dn = -1;
                static unsigned dc, skip;
                if (dn < 0) {
                    const char *d = getenv("IW_VU_REC_DUMP");
                    skip = getenv("IW_VU_REC_DUMP_FRAME") ? (unsigned)atoi(getenv("IW_VU_REC_DUMP_FRAME")) : 0;
                    df = d ? fopen(d, "wb") : NULL;
                    dn = 0;
                    if (df) {
                        uint32_t sz = sizeof vu;
                        fwrite(&sz, 4, 1, df);
                    }
                }
                extern uint32_t g_frame_count;
                if (df && g_frame_count >= skip && dc++ % (getenv("IW_VU_REC_DUMP_EVERY") ? atoi(getenv("IW_VU_REC_DUMP_EVERY")) : 53) == 0) {
                    micro_sync();   /* (micro memory whole for the harness, which finds the programs by it) */
                    fwrite(&pc, 4, 1, df);
                    fwrite(&vu, sizeof vu, 1, df);
                    if (++dn == 2000) {
                        fclose(df);
                        df = NULL;
                        rt_log("VU1: 2000 calls written for the harness");
                    }
                }
            }
            static int check = -1;
            if (check < 0) {
                check = getenv("IW_VU_CHECK") != NULL;
            }
            if (check) {
                /* IW_VU_CHECK: every call runs compiled (drawing nothing), then again in the interpreter from the
                   same state; the two results must be the same */
                static VuState before, after;
                memcpy(&before, &vu, sizeof vu);
                sKickMute = 1;
                uint32_t r = p->fn(pc);
                if (r & VU_REC_INTERP) {
                    run(r & 0x7FF);
                } else {
                    vu.pc = r & 0x7FF;
                }
                sKickMute = 0;
                memcpy(&after, &vu, sizeof vu);
                memcpy(&vu, &before, sizeof vu);
                run(pc);
                const char *what = NULL;
                int at = -1;
                for (int i = 1; i < 32 && !what; i++)
                    if (memcmp(&after.vf[i], &vu.vf[i], 16)) { what = "vf"; at = i; }
                for (int i = 1; i < 16 && !what; i++)
                    if (after.vi[i] != vu.vi[i]) { what = "vi"; at = i; }
                if (!what && memcmp(&after.acc, &vu.acc, 16)) what = "acc";
                for (int i = 0; i < 0x4000 && !what; i += 16)
                    if (memcmp(&after.mem[i], &vu.mem[i], 16)) { what = "mem"; at = i / 16; }
                if (!what && after.pc != vu.pc) what = "pc";
                if (!what && (after.q != vu.q || after.qPending != vu.qPending || after.qReady != vu.qReady)) what = "q";
                if (!what && after.clip != vu.clip) what = "clip";
                /* (the MAC flags differ by design: the compiled code only makes those a flag instruction reads) */
                if (!what && after.cycle != vu.cycle) what = "cycle";
                static unsigned checks, bad;
                checks++;
                if (what) {
                    bad++;
                    char key[64];
                    snprintf(key, sizeof key, "vuchk_%s_%u_%s", p->name, pc, what);
                    if (strcmp(what, "vf") == 0 || strcmp(what, "acc") == 0 || strcmp(what, "mem") == 0) {
                        const Reg *a = !strcmp(what, "vf") ? &after.vf[at] : !strcmp(what, "acc") ? &after.acc : (const Reg *)&after.mem[at * 16];
                        const Reg *b = !strcmp(what, "vf") ? &vu.vf[at] : !strcmp(what, "acc") ? &vu.acc : (const Reg *)&vu.mem[at * 16];
                        rt_log_once(key, "VU1 check: program %s from %u: %s %d differs: compiled %08x %08x %08x %08x, interpreter %08x %08x %08x %08x",
                                    p->name, pc, what, at, a->u[0], a->u[1], a->u[2], a->u[3], b->u[0], b->u[1], b->u[2], b->u[3]);
                    } else {
                        rt_log_once(key, "VU1 check: program %s from %u: %s %d differs", p->name, pc, what, at);
                    }
                }
                if (checks % 20000 == 0) {
                    rt_log("VU1 check: %u calls compared, %u differed", checks, bad);
                }
                return 1;
            }
#endif
            sVsCur = sRecValid[k] < VSTAT_N - 1 ? sRecValid[k] : VSTAT_N - 2;
#ifdef IW_PC_DEBUG
            {   /* IW_VU_ENTRIES: per program and entry, calls, the vertex count's and vi13's distribution (host) */
                static int on = -1;
                if (on < 0) on = getenv("IW_VU_ENTRIES") != NULL;
                if (on) {
                    static struct { int prog; uint32_t pc; unsigned n, mod3[3], vi13[8]; uint64_t us; uint32_t kq; } ent[256];
                    static int ne; static unsigned tot;
                    int e;
                    for (e = 0; e < ne && !(ent[e].prog == sRecValid[k] && ent[e].pc == pc); e++) {}
                    if (e == ne && ne < 256) { ent[ne].prog = sRecValid[k]; ent[ne].pc = pc; ne++; }
                    if (e < 256) {
                        uint32_t cnt = 0; memcpy(&cnt, &vu.mem[(vu.tops & 0x3FF) * 16 + 4], 4);
                        (void)cnt;
                        uint32_t top = (pc == 0) ? 0 : vu.top;
                        uint16_t c16; memcpy(&c16, &vu.mem[(top & 0x3FF) * 16 + 4], 2);
                        ent[e].n++; ent[e].mod3[c16 % 3]++; ent[e].vi13[vu.vi[13] & 7]++;
                    }
                    if (++tot % 200000 == 0)
                        for (int j = 0; j < ne; j++)
                            if (ent[j].n > 2000)
                                rt_log("entries: %.13s pc %u: %u calls (%.1f us, %.0f qw kicked each), count%%3 %u/%u/%u, vi13 %u %u %u %u", gVu1Rec[ent[j].prog].name, ent[j].pc, ent[j].n,
                                       (double)ent[j].us / ent[j].n, (double)ent[j].kq / ent[j].n,
                                       ent[j].mod3[0], ent[j].mod3[1], ent[j].mod3[2], ent[j].vi13[0], ent[j].vi13[1], ent[j].vi13[2], ent[j].vi13[3]);
                    if (e < 256) {
                        uint32_t kq0 = sVsKickQw[sVsCur];
                        uint64_t t0 = rt_now_us();
                        uint32_t r = p->fn(pc);
                        ent[e].us += rt_now_us() - t0;
                        ent[e].kq += sVsKickQw[sVsCur] - kq0;
                        sRecCalls++;
                        if (r & VU_REC_INTERP)
                            return (int)(0x10000 | (r & 0x7FF));
                        vu.pc = r & 0x7FF;
                        return 1;
                    }
                }
            }
#endif
            uint32_t r = p->fn(pc);
            sRecCalls++;
            if (r & VU_REC_INTERP) {
                char key[64];
                snprintf(key, sizeof key, "vurec_%s_%u", p->name, r & 0x7FF);
                rt_log_once(key, "VU1: program %s: instruction %u is not an entry of the compiled code (interpreted)", p->name, r & 0x7FF);
                return (int)(0x10000 | (r & 0x7FF));
            }
            vu.pc = r & 0x7FF;
            return 1;
        }
    }
    sRecMiss++;
    {
        /* a program that was not compiled: once per image, its extent and hash (IW_VU_DUMP=dir writes the image for
           tools/vu/vurecomp.py) */
        uint64_t h = 1469598103934665603ull;
        micro_sync();
        for (uint32_t pos = sUpStart; pos < sUpEnd; pos += 4) {
            uint32_t w;
            memcpy(&w, &vu.micro[pos], 4);
            h = (h ^ w) * 1099511628211ull;
        }
        char key[64];
        snprintf(key, sizeof key, "vumiss_%016llx", (unsigned long long)h);
        rt_log_once(key, "VU1: program not compiled: instructions %u..%u, hash %016llx (called at %u)", sUpStart / 8, sUpEnd / 8,
                    (unsigned long long)h, pc);
#ifdef IW_PC_DEBUG
        {   /* (build 260, PC: the first few misses: the uploads before, micro memory whole and its hash over 0..end) */
            static int nm;
            if (nm < 4) {
                nm++;
                extern volatile uint32_t g_task_steps;
                uint64_t hw = 1469598103934665603ull;
                for (uint32_t pos = 0; pos < sUpEnd; pos += 4) {
                    uint32_t w;
                    memcpy(&w, &vu.micro[pos], 4);
                    hw = (hw ^ w) * 1099511628211ull;
                }
                rt_log("VU1 miss %d at step %u: pc %u, micro memory 0..%u hash %016llx, %d compiled programs matched:", nm, g_task_steps, pc,
                       sUpEnd / 8, (unsigned long long)hw, sRecNValid);
                for (int k = 0; k < sRecNValid; k++) rt_log("  matched %s", gVu1Rec[sRecValid[k]].name);
                vu_up_ring_log();
                const char *dd = getenv("IW_VU_DUMP");
                if (dd) {
                    char path[512];
                    snprintf(path, sizeof path, "%s/micro_miss%d_%u.bin", dd, nm, g_task_steps);
                    FILE *f = fopen(path, "wb");
                    if (f) { fwrite(vu.micro, 1, sizeof vu.micro, f); fclose(f); rt_log("VU1: micro memory written to %s", path); }
                }
            }
        }
#endif
        /* (build 258: on the Vita too, by default into ux0:data/iw/vu1dump, so that a scene the tests never reached (the
           players' planet seen from space) leaves its programs for the next build to compile) */
        static int dumped[16], nd;
        const char *dir = getenv("IW_VU_DUMP");
#ifdef PLATFORM_VITA
        if (!dir) {
            dir = "ux0:data/iw/vu1dump";
            mkdir(dir, 0777);
        }
#endif
        if (dir && nd < 16) {
            int seen = 0;
            for (int k = 0; k < nd; k++) seen |= dumped[k] == (int)(h & 0x7FFFFFFF);
            if (!seen) {
                char path[512];
                dumped[nd++] = (int)(h & 0x7FFFFFFF);
                snprintf(path, sizeof path, "%s/vu1_%04x_%016llx.bin", dir, sUpStart / 8, (unsigned long long)h);
                FILE *f = fopen(path, "wb");
                if (f) { fwrite(&vu.micro[sUpStart], 1, sUpEnd - sUpStart, f); fclose(f); rt_log("VU1: its image written to %s", path); }
            }
        }
    }
    return 0;
}

static unsigned sUploads, sUploadsSame, sUploadsMemo, sUploadsCopy, sUploadsHeld;
#ifdef IW_PC_DEBUG
#define UPRING_N 32
typedef struct { uint32_t step, addr, count, off, w0, w1; char how; } UpRing;
static UpRing sUpRing[UPRING_N];
static unsigned sUpRingN;
static void vu_up_ring_log(void) {   /* (oldest first: m memo, h held, s the same words, n new) */
    for (unsigned k = sUpRingN > UPRING_N ? sUpRingN - UPRING_N : 0; k < sUpRingN; k++) {
        const UpRing *u = &sUpRing[k & (UPRING_N - 1)];
        rt_log("VU1 upload %u: step %u, instructions %u..%u (%u words) from %08x, %c, words %08x %08x", k, u->step, u->addr,
               u->addr + u->count / 2, u->count, u->off, u->how, u->w0, u->w1);
    }
}
#endif
/* the uploads whose words come from the game's own image (its programs where the ELF put them, which nothing writes:
   below the heap, 0x5d9700) and are in micro memory as they were sent: the same place, the same length, sent again
   needs neither the compare nor the copy (a fight sends some 300 a picture, 1.5 KB each, from memory the caches do
   not have: the compare waited for each line). Any upload over one of them forgets it. IW_UPMEMO=0: not. */
#define UPM_N 64
static struct { uint64_t bits; uint32_t off, lo, hi; } sUpMemo[UPM_N];   /* (source offset in main memory; micro memory
                                                                         bytes; their 256-byte stretches, upmemo_bits) */
static uint32_t sUpMemoN, sUpMemoNext;
static int sUpMemoOn = -1;
static uint64_t sUpMemoCover;   /* (micro memory's 256-byte stretches some entry covers: an upload elsewhere, as nearly
                                   all are in a fight, looks at none of the 64 entries) */
/* (the stretches a .. b as two tables' masks ANDed: the A9 makes a 64-bit shift by a variable a branchy sequence) */
static uint64_t sUpLoMask[64], sUpHiMask[64];   /* (bits a and up; bits b and down) */
static inline uint64_t upmemo_bits(uint32_t lo, uint32_t hi) {
    if (hi <= lo) return 0;
    uint32_t a = lo >> 8, b = (hi - 1) >> 8;
    if (b > 63) b = 63;
    if (a > 63) return 0;
    if (!sUpLoMask[0]) {
        for (int i = 0; i < 64; i++) {
            sUpLoMask[i] = ~0ull << i;
            sUpHiMask[i] = ~0ull >> (63 - i);
        }
    }
    return sUpLoMask[a] & sUpHiMask[b];
}
static void upmemo_forget(uint32_t lo, uint32_t hi) {
    if (!(sUpMemoCover & upmemo_bits(lo, hi)))
        return;
    /* (the entries left kept together: a fight's few from the game's image, not the menus' 64 slots, looked at) */
    uint64_t cover = 0;
    uint32_t n = 0;
    for (uint32_t k = 0; k < sUpMemoN; k++) {
        if ((sUpMemo[k].lo < hi && lo < sUpMemo[k].hi) || sUpMemo[k].hi <= sUpMemo[k].lo)
            continue;
        sUpMemo[n++] = sUpMemo[k];
        cover |= sUpMemo[k].bits;
    }
    sUpMemoN = n;
    sUpMemoNext = 0;
    sUpMemoCover = cover;
}
int gs_ram_offset(const void *p, uint32_t n, uint32_t *off);
void GsVu1_Program(uint32_t addr, const uint32_t *words, uint32_t count) {
    uint32_t i;
    vu_wk_drain();   /* (as the VIF's MPG waits for the program to end) */
    /* (the same words as micro memory has already, as the game sends its programs again and again: nothing to
       look up again) */
    sUploads++;
    extern uint8_t *g_ram;
    /* (the words' place in main memory, also when read from the decimation's mirror of it: the same data) */
    uint32_t off = 0, lo = addr * 8, hi = addr * 8 + count * 4;
    int in_ram = gs_ram_offset(words, count * 4, &off);
    if (!in_ram) sUploadsCopy++;
    if (sUpMemoOn < 0) {
        sUpMemoOn = !(getenv("IW_UPMEMO") && atoi(getenv("IW_UPMEMO")) == 0);
        rt_log("VU1: program uploads from the game's image remembered %s", sUpMemoOn ? "(IW_UPMEMO=0: not)" : "off (IW_UPMEMO=0)");
    }
    int fixed = sUpMemoOn && in_ram && off + count * 4 <= 0x5d9700u && hi <= sizeof(vu.micro);
    int known = 0;
    if (fixed && (sUpMemoCover & upmemo_bits(lo, hi)))
        for (uint32_t k = 0; k < sUpMemoN; k++)
            if (sUpMemo[k].off == off && sUpMemo[k].lo == lo && sUpMemo[k].hi == hi) { known = 1; break; }
#ifdef IW_PC_DEBUG
    if (known) {   /* IW_UPMEMO_CHECK=1 (PC): what the memo said, compared */
        static int chk = -1;
        static unsigned bad, n_;
        if (chk < 0) chk = getenv("IW_UPMEMO_CHECK") != NULL;
        if (chk) {
            n_++;
            micro_sync();
            if (!bytes_equal(&vu.micro[lo], words, count * 4)) {
                bad++;
                known = 0;
                rt_log_once("upmemo_bad", "VU1 upload memo: wrong at %u (%u words from %08x)", lo, count, off);
            }
            if (n_ % 20000 == 0)
                rt_log("VU1 upload memo check: %u hits, %u wrong", n_, bad);
        }
    }
#endif
    /* (the piece last uploaded at this place: when this one comes from elsewhere in main memory, or is another length, the
       game's A B A B at one address, it is not compared, only copied: comparing read it twice, most of it for nothing,
       r108a) */
    static uint32_t sUpLast[0x800];
    uint32_t upkey = in_ram ? (off ^ (count << 22) ^ 1u) : 0u, *upl = &sUpLast[(lo >> 3) & 0x7FF];
    int differs = upkey && *upl != upkey;
    *upl = upkey;
    uint64_t bkey = 0;   /* (micro memory's blocks: what wrote them; see blk_upload) */
    if (in_ram && count) {
        bkey = ((uint64_t)off << 24) ^ ((uint64_t)addr << 12) ^ count;
        if (count >= 4)
            bkey ^= ((uint64_t)words[1] << 32 | words[count / 2]) ^ ((uint64_t)words[count - 1] << 17) ^ ((uint64_t)words[count / 3] << 41) ^
                    ((uint64_t)words[0] << 7);
        else
            for (uint32_t k = 0; k < count; k++)
                bkey = (bkey ^ words[k]) * 0x100000001B3ull;
        bkey |= 2;
    }
    extern volatile uint32_t g_ab_mask;
    if (sSigOn < 0)
        sSigOn = !(getenv("IW_VU_SIG") && atoi(getenv("IW_VU_SIG")) == 0);
    int holds = !known && sSigOn > 0 && !(g_ab_mask & (1u << 22)) && blk_holds(lo, hi, bkey);   /* (the same upload's words there already) */
    if (known) {
        sUploadsSame++;
        sUploadsMemo++;
    } else if (holds) {
        sUploadsSame++;
        sUploadsHeld++;
#ifdef IW_PC_DEBUG
        static int chk = -1;
        if (chk < 0) chk = getenv("IW_VU_SIG_CHECK") != NULL;
        if (chk && hi <= sizeof(vu.micro)) {   /* (PC: the words there against the upload's) */
            static unsigned nb;
            micro_sync();
            if (memcmp(&vu.micro[lo], words, count * 4)) { nb++; rt_log("VU1 held upload check: wrong (%u so far, %u words at %u from %08x)", nb, count, lo, off); }
            else if (sUploadsHeld % 50000 == 0) rt_log("VU1 held upload check: %u right, %u wrong", sUploadsHeld - nb, nb);
        }
#endif
    } else if (!differs && (sCmpBytes[0] += count * 4, micro_sync(), (addr * 8) + count * 4 <= sizeof(vu.micro) && bytes_equal(&vu.micro[addr * 8], words, count * 4))) {
        sUploadsSame++;
    } else {
        sRecDirty = 1;
        if (addr * 8 < sDirtyLo) sDirtyLo = addr * 8;
        if (addr * 8 + count * 4 > sDirtyHi) sDirtyHi = addr * 8 + count * 4;
    }
    if (addr * 8 == sUpEnd) {
        sUpEnd += count * 4;
    } else {
        sUpStart = addr * 8;
        sUpEnd = addr * 8 + count * 4;
    }
    if (sUpEnd > sizeof(vu.micro)) {
        sUpEnd = sizeof(vu.micro);
    }
#ifdef IW_PC_DEBUG
    {   /* (build 260, PC: the last uploads, logged with a program that was not compiled: vu_up_ring_log) */
        extern volatile uint32_t g_task_steps;
        UpRing *u = &sUpRing[sUpRingN++ & (UPRING_N - 1)];
        u->step = g_task_steps; u->addr = addr; u->count = count; u->off = in_ram ? off : 0xffffffffu;
        u->how = known ? 'm' : holds ? 'h' : sRecDirty ? 'n' : 's';
        u->w0 = count ? words[0] : 0; u->w1 = count > 1 ? words[1] : 0;
    }
#endif
    /* which program is loaded: identified by its size in instructions (an upload at 0 starts a new one) */
    sProgSize = addr == 0 ? count / 2 : sProgSize + count / 2;
#ifdef IW_PC_DEBUG
    if (g_vu_poison == 3)
        for (uint32_t q = lo / 8; q < hi / 8 && q < 0x800; q++)
            sMicroFrame[q] = sPoisonFrame;
#endif
    if (!holds)
        blk_upload(lo, hi, bkey);
    if (known || holds)
        return;   /* (micro memory has these words from there already) */
    if (sUpMemoOn)
        upmemo_forget(lo, hi);
    if ((addr * 8) + count * 4 <= sizeof(vu.micro)) {
        /* (with the words read ahead: they come from the game's packets, out of the caches, ~0.5 MB a picture in a
           fight; the library's copy waited for each line) */
        uint32_t nq = count / 4;
        const uint8_t *src = (const uint8_t *)words;
        uint32_t pf = upld() ? upld() : 256;
        /* (build 122: the pieces the game sends again and again copied from a pool of their own the caches keep, not
           from its packets: ~300 a picture, from some twenty places; IW_VU_UPCACHE=0: not) */
        static int upc_on = -1;
        static uint8_t *pool;
        static uint32_t pool_next;
        enum { UPC_N = 128, UPC_POOL = 128u << 10 };
        static struct { uint64_t key; uint32_t pos, len; } upc[UPC_N];
        if (upc_on < 0) {
            upc_on = !(getenv("IW_VU_UPCACHE") && atoi(getenv("IW_VU_UPCACHE")) == 0);
            if (upc_on) pool = malloc(UPC_POOL + 64), pool = pool ? (uint8_t *)(((uintptr_t)pool + 63) & ~(uintptr_t)63) : NULL;
            if (!pool) upc_on = 0;
            sUpPool = pool;
            sLzOn = upc_on && !(getenv("IW_VU_LAZY") && atoi(getenv("IW_VU_LAZY")) == 0);
        }
        int from_pool = 0;
        uint32_t len = count * 4;
        extern volatile uint32_t g_ab_mask;
        /* (pieces of an odd number of instruction pairs too, their last 8 bytes after the quadwords: a character's
           programs come in three pieces, the last of 77-92 instructions, and those were read from the game's packets
           each time) */
        if (upc_on && !(g_ab_mask & (1u << 23)) && in_ram && count >= 4 && len <= 0x4000 && !(len & 7)) {   /* (IW_AB=upc) */
            uint64_t ck = (((uint64_t)off << 20) ^ count ^ ((uint64_t)words[1] << 32 | words[count / 2]) ^ ((uint64_t)words[count - 1] << 17) ^
                           ((uint64_t)words[count / 3] << 41) ^ ((uint64_t)words[0] << 7)) | 1;
            uint32_t h = (uint32_t)(blk_mix(0, ck) >> 57);   /* (7 bits; two ways: h and h ^ 1) */
            if (!(upc[h].key == ck && upc[h].len == len) && upc[h ^ 1].key == ck && upc[h ^ 1].len == len)
                h ^= 1;
            if (upc[h].key == ck && upc[h].len == len) {
                src = pool + upc[h].pos;
                pf = 0;
                from_pool = 1;
                sUpcHits++;
#ifdef IW_PC_DEBUG
                static int chk = -1;
                if (chk < 0) chk = getenv("IW_VU_UPCACHE_CHECK") != NULL;
                if (chk) {   /* (PC: the pool's words against the game's) */
                    static unsigned nb;
                    if (memcmp(src, words, len)) { nb++; rt_log("VU1 upload cache check: wrong (%u so far, at %08x, %u words)", nb, off, count); }
                    else if (sUpcHits % 50000 == 0) rt_log("VU1 upload cache check: %u hits, %u wrong", sUpcHits, nb);
                }
#endif
            } else {
                sUpcMiss++;
#ifdef IW_PC_DEBUG
                static int dbg = -1;
                if (dbg < 0) dbg = getenv("IW_VU_UPCACHE_DEBUG") ? atoi(getenv("IW_VU_UPCACHE_DEBUG")) : 0;
                if (dbg > 0 && (sUpcMiss % 97) == 0 && dbg--)
                    rt_log("VU1 upload cache miss: off %08x count %u lo %u key %016llx (slot %u had %016llx len %u)", off, count, lo,
                           (unsigned long long)ck, h, (unsigned long long)upc[h].key, upc[h].len);
#endif
                if (upc[h].key && !upc[h ^ 1].key) h ^= 1;   /* (an empty way first) */
                else if (upc[h].key && upc[h ^ 1].key && (sUpcMiss & 1)) h ^= 1;
                if (pool_next + len > UPC_POOL) pool_next = 0;
                uint32_t p0 = pool_next, p1 = pool_next + len;
                for (int k = 0; k < UPC_N; k++)   /* (the entries this write goes over) */
                    if (upc[k].key && upc[k].pos < p1 && p0 < upc[k].pos + upc[k].len)
                        upc[k].key = 0;
                if (sLzN)
                    lz_pool_write(p0, p1);   /* (micro memory's pieces still there: copied in first) */
                qcopy_pf(pool + p0, src, nq, pf);
                if (len & 15)
                    memcpy(pool + p0 + nq * 16, src + nq * 16, 8);
                upc[h].key = ck;
                upc[h].pos = p0;
                upc[h].len = len;
                pool_next = (p1 + 63) & ~63u;
                src = pool + p0;
                pf = 0;
                from_pool = 1;
            }
        }
        if (sLzN)
            lz_cover(lo, hi);   /* (the pieces under this one) */
        extern volatile uint32_t g_ab_mask2;
        if (from_pool && sLzOn > 0 && sLzN < LZ_N && !(g_ab_mask2 & 16384u)) {   /* (IW_AB=vlazy: copied at once by turns) */
            sLz[sLzN].lo = lo;
            sLz[sLzN].len = len;
            sLz[sLzN].pos = (uint32_t)(src - pool);
            sLzN++;
            sLzPut++;
        } else {
#ifdef IW_PC_DEBUG
            {   /* (PC, IW_LZ_WHY=1: why a piece was copied at once) */
                static int why = -1; static unsigned nw[4], tot;
                if (why < 0) why = getenv("IW_LZ_WHY") != NULL;
                if (why) {
                    nw[!from_pool ? 0 : sLzOn <= 0 ? 1 : sLzN >= LZ_N ? 2 : 3]++;
                    if (++tot % 20000 == 0) rt_log("lazy pieces: copied at once %u not from the pool, %u off, %u list full, %u A/B", nw[0], nw[1], nw[2], nw[3]);
                }
            }
#endif
            if (pf)
                qcopy_pf(&vu.micro[addr * 8], src, nq, pf);
            else
                qcopy(&vu.micro[addr * 8], src, nq);
            if (count & 3)   /* (from the pool when the piece came from there) */
                memcpy(&vu.micro[addr * 8 + nq * 16], src + nq * 16, (count & 3) * 4);
        }
    } else {
        micro_sync();
        for (i = 0; i < count; i++)
            memcpy(&vu.micro[((addr * 8) + i * 4) & 0x3FFC], &words[i], 4);
    }
    if (fixed) {
        uint32_t k = sUpMemoN < UPM_N ? sUpMemoN++ : (sUpMemoNext++ % UPM_N);
        sUpMemo[k].off = off;
        sUpMemo[k].lo = lo;
        sUpMemo[k].hi = hi;
        sUpMemo[k].bits = upmemo_bits(lo, hi);
        sUpMemoCover |= sUpMemo[k].bits;   /* (an entry replaced keeps its old bits till the next forget: only more looking) */
    }
}

/* Words of data an UNPACK command with these parameters is followed by. */
uint32_t GsVu1_UnpackWords(uint32_t cmd, uint32_t num) {
    uint32_t vn = (cmd >> 2) & 3, vl = cmd & 3, n = num ? num : 256;
    uint32_t bits = vn == 3 && vl == 3 ? 16 : (32u >> vl) * (vn + 1);

    if (vu.wl > vu.cl && vu.wl != 0) {
        n = vu.cl * (n / vu.wl) + (n % vu.wl > vu.cl ? vu.cl : n % vu.wl);
    }
    return (n * bits + 31) / 32;
}

/* vectors first .. first+n-1 of an UNPACK V4-32 whose data comes in pieces (gs_core.c's vif: the pieces unpacked as they
   come instead of collected first, a fifth of the draw thread's copying); 0: not this kind (collected as before) */
int GsVu1_UnpackPart(uint32_t cmd, uint32_t imm, uint32_t first, const uint32_t *data, uint32_t n) {
    uint32_t vn = (cmd >> 2) & 3, vl = cmd & 3, masked = (cmd >> 4) & 1;
    uint32_t cl = vu.cl ? vu.cl : 1, wl = vu.wl ? vu.wl : 1;
    if (masked || vu.mode != 0 || vn != 3 || vl != 0 || wl > cl || vu_wk_active())
        return 0;
    if (n == 0)
        return 1;   /* (the question only: can it) */
    uint32_t base = (imm & 0x3FF) + ((imm >> 15) & 1 ? vu.tops : 0);
    const uint8_t *src = (const uint8_t *)data;
    uint32_t pf = upld();
    if (cl == wl) {
        uint32_t a = base + first;
        while (n) {
            uint32_t at = a & 0x3FF, run = 0x400 - at;
            if (run > n)
                run = n;
            qcopy_pf(&vu.mem[at * 16], src, run, pf);
            src += run * 16;
            a += run;
            n -= run;
        }
    } else {
        uint32_t cyc = first % wl, a = base + first / wl * cl + cyc;
        for (; n; n--, src += 16) {
            if (pf && !((uintptr_t)src & 31))
                __builtin_prefetch(src + pf);
            qcopy(&vu.mem[(a & 0x3FF) * 16], src, 1);
            a++;
            if (++cyc == wl) {
                a += cl - wl;
                cyc = 0;
            }
        }
    }
    return 1;
}

/* (the time in unpacks, one in 16 timed: the perf report's vu1 line) */
static uint64_t sUnpackUs;
static void unpack_body(uint32_t cmd, uint32_t num, uint32_t imm, const uint32_t *data);
int gs_ram_offset(const void *p, uint32_t n, uint32_t *off);
uint64_t rt_now_us(void);
void GsVu1_Unpack(uint32_t cmd, uint32_t num, uint32_t imm, const uint32_t *data) {
    static unsigned n;
    if (vu_wk_active()) {   /* (the quadwords it writes, generously: not where a batch on the worker reads or writes) */
        uint32_t addr = (imm & 0x3FF) + ((imm >> 15) & 1 ? vu.tops : 0), nv = num ? num : 256;
        uint32_t cl = vu.cl ? vu.cl : 1, wl = vu.wl ? vu.wl : 1;
        uint32_t len = cl > wl ? (nv + wl - 1) / wl * cl : nv;
        vu_wk_conflict(addr, len + 1);
    }
#ifdef IW_PC_DEBUG
    {   /* IW_UNPACK_STATS: the unpacks by format, mask, mode, CL / WL (host) */
        static int on = -1;
        static struct { uint32_t key; unsigned calls, vecs; } t[64];
        static int nt;
        static unsigned tot;
        if (on < 0) on = getenv("IW_UNPACK_STATS") ? atoi(getenv("IW_UNPACK_STATS")) : 0;
        if (on == 2) {   /* (2: by where they go, the immediate's address and FLG, and their count) */
            uint32_t key = (imm & 0x83FFu) | (num & 0xFFu) << 16 | (cmd & 0x1Fu) << 24;
            int i;
            for (i = 0; i < nt && t[i].key != key; i++) {}
            if (i == nt && nt < 64) { t[nt].key = key; nt++; }
            if (i < 64) { t[i].calls++; t[i].vecs += num ? num : 256; }
            if (++tot % 10000 == 0)
                for (int j = 0; j < nt; j++)
                    if (t[j].calls > 100)
                        rt_log("unpacks to: cmd %02x addr %03x%s num %u: %u calls, %u vectors", t[j].key >> 24, t[j].key & 0x3FF, (t[j].key >> 15) & 1 ? " +TOPS" : "",
                               (t[j].key >> 16) & 0xFF, t[j].calls, t[j].vecs);
        } else if (on) {
            uint32_t key = (cmd & 0x1F) | (vu.mode & 3) << 5 | (vu.cl & 0xFF) << 8 | (vu.wl & 0xFF) << 16;
            int i;
            for (i = 0; i < nt && t[i].key != key; i++) {}
            if (i == nt && nt < 64) { t[nt].key = key; nt++; }
            if (i < 64) { t[i].calls++; t[i].vecs += num ? num : 256; }
            if (++tot % 100000 == 0)
                for (int j = 0; j < nt; j++)
                    if (t[j].calls > 1000)
                        rt_log("unpacks: V%u-%u%s mode %u cl %u wl %u: %u calls, %u vectors", ((t[j].key >> 2) & 3) + 1, 32 >> (t[j].key & 3),
                               (t[j].key >> 4) & 1 ? " masked" : "", (t[j].key >> 5) & 3, (t[j].key >> 8) & 0xFF, (t[j].key >> 16) & 0xFF, t[j].calls, t[j].vecs);
        }
    }
#endif
#ifdef IW_PC_DEBUG
    {   /* IW_HFP_STATS: was this data written by the characters' skinning lately (hle_skin.c)? */
        extern uint16_t *g_skin_mark;
        extern volatile uint32_t g_skin_groups;
        extern uint8_t *g_ram;
        extern int g_hfp_skinned;
        uintptr_t a = (uintptr_t)data - (uintptr_t)g_ram;
        if (g_skin_mark && a < (32u << 20)) {
            uint16_t mk = g_skin_mark[a >> 8], now = (uint16_t)(g_skin_groups >> 6 | 1);
            if (mk && (uint16_t)(now - mk) < 64)
                g_hfp_skinned = 1;
        }
    }
#endif
#ifdef IW_PC_DEBUG
    {   /* IW_BATCH_LOG=frame (PC): that list's unpacks and native calls, with where the data came from */
        if (g_batch_log > 0 && batch_log_now()) {
            uint32_t a = 0xFFFFFFFFu;
            if (!gs_ram_offset(data, 16, &a)) a = 0xFFFFFFFFu;
            fprintf(stderr, "BL unpack %02x n %u imm %04x src %08x tops %u\n", cmd, num ? num : 256, imm, a, vu.tops);
        }
    }
#endif
    if ((n++ & 63) == 0) {
        uint64_t t0 = rt_now_us();
        unpack_body(cmd, num, imm, data);
        sUnpackUs += (rt_now_us() - t0) * 64;
        return;
    }
    if (cmd == 0x6C && vu.mode == 0 && vu.cl == vu.wl) {
        /* (V4-32 to consecutive quadwords, nearly every unpack: unpack_body's own case, without its format checks) */
        uint32_t addr = (imm & 0x3FF) + ((imm >> 15) & 1 ? vu.tops : 0), cnt = num ? num : 256, pf = upld();
#ifdef IW_PC_DEBUG
        {   /* (PC: the V4-32 unpacks' quadwords by kind: to a fixed place by size, and to TOPS) */
            extern uint64_t g_v4q[8];
            g_v4q[(imm >> 15) & 1 ? 0 : cnt <= 11 ? 1 : cnt <= 28 ? 2 : 3] += cnt;
            g_v4q[4 + ((imm >> 15) & 1 ? 0 : cnt <= 11 ? 1 : cnt <= 28 ? 2 : 3)]++;
        }
#endif
        const uint8_t *src = (const uint8_t *)data;
        for (uint32_t k = 0; k < cnt;) {
            uint32_t at = (addr + k) & 0x3FF, run = 0x400 - at;
            if (run > cnt - k)
                run = cnt - k;
            qcopy_pf(&vu.mem[at * 16], src + k * 16, run, pf);
            k += run;
        }
        return;
    }
    unpack_body(cmd, num, imm, data);
}
/* (build 226) gs_core.c vif_idiom's mesh unpacks (its STCYCL 4 4 just set, then UNPACK V4-32 to a fixed place: the
   constants, the header): GsVu1_Unpack's V4-32 case without its checks, sampling and statistics. 225's profile no
   longer inlined GsVu1_Unpack into the VIF loop (+21 K instructions a picture in the ARM model); this one is small
   enough to be inlined whatever the profile says. */
void GsVu1_UnpackV4(uint32_t num, uint32_t imm, const uint32_t *data) {
    if (__builtin_expect(vu.mode != 0 || vu_wk_active(), 0)) {
        GsVu1_Unpack(0x6C, num, imm, data);
        return;
    }
    uint32_t addr = (imm & 0x3FF) + ((imm >> 15) & 1 ? vu.tops : 0), cnt = num ? num : 256, pf = upld();
    const uint8_t *src = (const uint8_t *)data;
    for (uint32_t k = 0; k < cnt;) {
        uint32_t at = (addr + k) & 0x3FF, run = 0x400 - at;
        if (run > cnt - k)
            run = cnt - k;
        qcopy_pf(&vu.mem[at * 16], src + k * 16, run, pf);
        k += run;
    }
}
static void unpack_body(uint32_t cmd, uint32_t num, uint32_t imm, const uint32_t *data) {
    uint32_t vn = (cmd >> 2) & 3, vl = cmd & 3, masked = (cmd >> 4) & 1, usn = (imm >> 14) & 1;
    uint32_t addr = (imm & 0x3FF) + ((imm >> 15) & 1 ? vu.tops : 0), n = num ? num : 256;
    uint32_t cl = vu.cl ? vu.cl : 1, wl = vu.wl ? vu.wl : 1, cyc = 0, bitpos = 0, k, c;
    const uint8_t *src = (const uint8_t *)data;

    /* The usual case by far (every vertex of every model): no mask, no row arithmetic, consecutive vectors. The
       same result as the general loop below, one tight loop per format. */
    if (!masked && vu.mode == 0 && cl > wl && vn != 0 && vl != 3) {
        /* the same with a skipping write (CL > WL: WL vectors written, CL - WL left as they are, again and again) */
        uint32_t comps = vn + 1, a = addr, cy = 0, pf = upld();
        if (pf)
            __builtin_prefetch(src + pf - 32);
        for (k = 0; k < n; k++) {
            uint8_t *dst = &vu.mem[(a & 0x3FF) * 16];
            if (pf && !(k & 1))
                __builtin_prefetch(src + pf);
            if (vn == 3 && vl == 0) {
                memcpy(dst, src, 16);
                src += 16;
            } else {
                uint32_t out[4] = {0, 0, 0, 0};
                if (vl == 0) {
                    memcpy(out, src, comps * 4);
                    src += comps * 4;
                } else if (vl == 1) {
                    for (c = 0; c < comps; c++) {
                        uint16_t w;
                        memcpy(&w, src + c * 2, 2);
                        out[c] = usn ? (uint32_t)w : (uint32_t)(int32_t)(int16_t)w;
                    }
                    src += comps * 2;
                } else {
                    for (c = 0; c < comps; c++)
                        out[c] = usn ? (uint32_t)src[c] : (uint32_t)(int32_t)(int8_t)src[c];
                    src += comps;
                }
                memcpy(dst, out, 16);
            }
            a++;
            if (++cy == wl) {
                a += cl - wl;
                cy = 0;
            }
        }
        return;
    }
    if (!masked && vu.mode == 0 && cl == wl && !(vn == 3 && vl == 3) && vn != 0 && vl != 3) {
        uint32_t comps = vn + 1;
        if (vn == 3 && vl == 0) { /* four words per vector, which is all the game's models and effects send: a copy */
            uint32_t pf = upld();
            for (k = 0; k < n; k++) {
                uint32_t at = (addr + k) & 0x3FF, run = 0x400 - at;
                if (run > n - k) {
                    run = n - k;
                }
                qcopy_pf(&vu.mem[at * 16], src + k * 16, run, pf);
                k += run - 1;
            }
            return;
        }
        for (k = 0; k < n; k++) {
            uint32_t out[4] = {0, 0, 0, 0};
            if (vl == 0) {
                for (c = 0; c < comps; c++) {
                    memcpy(&out[c], src + c * 4, 4);
                }
                src += comps * 4;
            } else if (vl == 1) {
                for (c = 0; c < comps; c++) {
                    uint16_t w;
                    memcpy(&w, src + c * 2, 2);
                    out[c] = usn ? (uint32_t)w : (uint32_t)(int32_t)(int16_t)w;
                }
                src += comps * 2;
            } else {
                for (c = 0; c < comps; c++) {
                    out[c] = usn ? (uint32_t)src[c] : (uint32_t)(int32_t)(int8_t)src[c];
                }
                src += comps;
            }
            memcpy(&vu.mem[((addr + k) & 0x3FF) * 16], out, 16);
        }
        return;
    }
    for (k = 0; k < n; k++) {
        uint32_t v[4] = {0, 0, 0, 0}, out[4];
        int have = !(wl > cl && cyc >= cl); /* filling write: vectors beyond CL come from the registers only */

        if (have) {
            if (vn == 3 && vl == 3) {
                uint32_t w = src[bitpos / 8] | src[bitpos / 8 + 1] << 8;
                v[0] = (w & 31) << 3; v[1] = ((w >> 5) & 31) << 3; v[2] = ((w >> 10) & 31) << 3; v[3] = ((w >> 15) & 1) << 7;
                bitpos += 16;
            } else {
                uint32_t size = 32u >> vl;
                for (c = 0; c <= vn; c++) {
                    uint32_t w = 0;
                    memcpy(&w, &src[bitpos / 8], size / 8);
                    if (!usn && size == 16) { w = (uint32_t)(int32_t)(int16_t)w; }
                    if (!usn && size == 8) { w = (uint32_t)(int32_t)(int8_t)w; }
                    v[c] = w;
                    bitpos += size;
                }
                if (vn == 0) {
                    v[1] = v[2] = v[3] = v[0];
                }
            }
        }
        for (c = 0; c < 4; c++) {
            uint32_t m = masked ? (vu.mask >> (2 * ((cyc > 3 ? 3 : cyc) * 4 + c))) & 3 : 0;
            if (m == 0) {
                out[c] = v[c];
                if (vu.mode == 1) {
                    out[c] = v[c] + vu.row[c];
                } else if (vu.mode == 2) {
                    vu.row[c] += v[c];
                    out[c] = vu.row[c];
                }
            } else if (m == 1) {
                out[c] = vu.row[c];
            } else if (m == 2) {
                out[c] = vu.col[cyc > 3 ? 3 : cyc];
            } else {
                memcpy(&out[c], &vu.mem[((addr & 0x3FF) * 16) + c * 4], 4);
            }
        }
        memcpy(&vu.mem[(addr & 0x3FF) * 16], out, 16);
        addr++;
        if (++cyc == (wl > cl ? wl : wl)) {
            if (cl > wl) {
                addr += cl - wl;
            }
            cyc = 0;
        }
    }
}

/* ---------------------------------------------------------------------------------------------- interpreter */

static uint8_t *sCap;          /* IW_VU_NATIVE_CHECK: kicks collected here instead of sent */
static uint32_t sCapLen, sCapMax;
static void vu1_send(const uint8_t *src, uint32_t len);
static void kick_body(uint32_t addr);
void GsVu1_Kick(uint32_t addr) {
    uint8_t w = g_draw_where;
    g_draw_where = DRW_KICK;
    kick_body(addr);
    g_draw_where = w;
}
uint64_t rt_now_us(void);
static void kick_body(uint32_t addr) {
#define kick GsVu1_Kick
    static uint8_t buf[0x4000];   /* (the unsplit path's only: on the stack it moved every kick's callees 16 KB away) */
    if (sKickMute) {
        return;
    }
    if (sCap) {
        uint32_t a0 = (addr & 0x3FF) * 16, a = a0, len = 0;
        for (;;) {
            uint64_t lo;
            memcpy(&lo, &vu.mem[a & 0x3FFF], 8);
            uint32_t nloop = lo & 0x7FFF, flg = (lo >> 58) & 3, nreg = (lo >> 60) & 15;
            if (nreg == 0) nreg = 16;
            uint32_t qw = 1 + (flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop);
            if (len + qw * 16 > 0x4000) break;
            len += qw * 16; a += qw * 16;
            if ((lo >> 15) & 1) break;
        }
        if (sCapLen + len + 4 <= sCapMax) {
            memcpy(sCap + sCapLen, &len, 4);
            for (uint32_t i = 0; i < len; i++) sCap[sCapLen + 4 + i] = vu.mem[(a0 + i) & 0x3FFF];
            sCapLen += 4 + len;
        }
        return;
    }
    uint32_t a0 = (addr & 0x3FF) * 16, a = a0, len = 0;
    extern volatile uint64_t g_perf_kick_us;
    static unsigned ks;
    int timed = (ks++ & 63) == 0;   /* (one in 64 timed: reading the clock is not free on the Vita, 0.7 us) */
    uint64_t k0 = timed ? rt_now_us() : 0;

    sStatKicks++;
    /* the packet may wrap around the end of VU memory: its length first (tags up to EOP), then a copy for the GS
       (into the GS thread's ring when there is one) */
    for (;;) {
        uint64_t lo;
        uint32_t nloop, flg, nreg, qw;
        memcpy(&lo, &vu.mem[a & 0x3FFF], 8);
        nloop = lo & 0x7FFF;
        flg = (lo >> 58) & 3;
        nreg = (lo >> 60) & 15;
        if (nreg == 0) { nreg = 16; }
        qw = 1 + (flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop);
        if (len + qw * 16 > sizeof(buf)) {
            break;
        }
        len += qw * 16;
        a += qw * 16;
        if ((lo >> 15) & 1) {
            break;
        }
    }
    sVsKickQw[sVsCur] += len / 16;
    if (len) {
        uint8_t *d = g_gs_split ? gs_stage_reserve(len) : buf;
        uint32_t first = (a0 & 0x3FFF) + len <= 0x4000 ? len : 0x4000 - (a0 & 0x3FFF);
        qcopy(d, &vu.mem[a0 & 0x3FFF], first / 16);
        if (first < len) {
            qcopy(d + first, &vu.mem[0], (len - first) / 16);
        }
#ifdef IW_PC_DEBUG
        {
            extern int g_vu_poison;
            extern uint64_t g_poison_kick_hits, g_poison_kick_nans, g_poison_kick_words;
            if (g_vu_poison > 0) {
                /* (the packets' data words: tags and A+D addresses are not floats) */
                uint32_t o = 0;
                while (o + 16 <= len) {
                    uint64_t lo, hi;
                    memcpy(&lo, d + o, 8);
                    memcpy(&hi, d + o + 8, 8);
                    uint32_t nloop = lo & 0x7FFF, flg = (lo >> 58) & 3, nreg = (lo >> 60) & 15;
                    if (!nreg) nreg = 16;
                    uint32_t qw = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
                    uint32_t bytes = qw * 16 > len - o - 16 ? len - o - 16 : qw * 16;
                    if (flg == 0) {
                        for (uint32_t b = 0; b < bytes; b += 16) {
                            uint32_t ri = (b / 16) % nreg, reg = (uint32_t)(hi >> (4 * ri)) & 15;
                            poison_scan_k(d + o + 16 + b, reg == 14 ? 8 : 16);
                        }
                    }
                    g_poison_kick_words += bytes / 4;
                    o += 16 + bytes;
                }
            }
        }
#endif
        if (g_gs_split) {
            gs_stage_commit();
        } else {
            Gs_Gif(buf, len / 16);
        }
    }
    if (timed)
        g_perf_kick_us += (rt_now_us() - k0) * 64;
}

/* a packet collected by the checker, to the GS */
static void vu1_send(const uint8_t *src, uint32_t len) {
    if (!len)
        return;
    if (g_gs_split) {
        memcpy(gs_stage_reserve(len), src, len);
        gs_stage_commit();
    } else {
        static uint8_t buf[0x4000];
        memcpy(buf, src, len);
        Gs_Gif(buf, len / 16);
    }
}

#define DEST(n) ((dest >> (3 - (n))) & 1) /* field order in the instruction: x y z w */

/* Runs the program at instruction `start` until its end (E bit). */
static void run(uint32_t start) {
    int ending = 0, branch = 0;
    uint32_t target = 0, guard;

    unsigned slot, before = sStatInstr, kbefore = sStatKicks;

    micro_sync();   /* (the interpreter reads micro memory) */
    vu.pc = start & 0x7FF;
    sStatRuns++;
    for (slot = 0; slot < 15 && sProg[slot].size != 0 && sProg[slot].size != sProgSize; slot++) {
    }
    sProg[slot].size = sProgSize;
    sProg[slot].runs++;
    for (guard = 0; guard < 4000000; guard++) {
        uint32_t lo, hi, dest, ft, fs, fd, op, bc, c;
        Reg res, *wr = NULL;
        uint32_t wmask = 0;
        int wacc = 0, lower = 1;
        uint32_t next = (vu.pc + 1) & 0x7FF;

        memcpy(&lo, &vu.micro[vu.pc * 8], 4);
        memcpy(&hi, &vu.micro[vu.pc * 8 + 4], 4);
        vu.cycle++;
        sStatInstr++;
        if (vu.qReady != 0 && vu.cycle >= vu.qReady) {
            vu.q = vu.qPending;
            vu.qReady = 0;
        }
        while (vu.clipCount != 0 && vu.clipQueue[vu.clipHead].cycle <= vu.cycle) {
            vu.clip = vu.clipQueue[vu.clipHead].value;
            vu.clipHead = (vu.clipHead + 1) & 7;
            vu.clipCount--;
        }
        while (vu.macCount != 0 && vu.macQueue[vu.macHead].cycle <= vu.cycle) {
            vu.mac = vu.macQueue[vu.macHead].value;
            vu.macHead = (vu.macHead + 1) & 7;
            vu.macCount--;
        }
        dest = (hi >> 21) & 15;
        ft = (hi >> 16) & 31;
        fs = (hi >> 11) & 31;
        fd = (hi >> 6) & 31;
        op = hi & 0x3F;
        bc = hi & 3;
        if (hi & 0x80000000u) { /* I bit: the lower word is a float for the I register */
            memcpy(&vu.i, &lo, 4);
            lower = 0;
        }
        /* ---- upper instruction: result into `res`, committed after the lower one has read its operands ---- */
#define A(c) vu.vf[fs].f[c]
#define B(c) vu.vf[ft].f[c]
#define BC vu.vf[ft].f[bc]
#define EACH for (c = 0; c < 4; c++) if (DEST(c))
#define TO_FD wr = &vu.vf[fd]; wmask = dest
#define TO_ACC wacc = 1; wmask = dest
        if (hi == 0x000002FFu) {
            goto upper_done; /* NOP: three quarters of the programs' upper instructions */
        }
        res = op >= 0x3C ? vu.acc : vu.vf[fd];
        if (op < 0x3C) {
            switch (op) {
            case 0x00: case 0x01: case 0x02: case 0x03: EACH res.f[c] = clampf(A(c) + BC); TO_FD; break;
            case 0x04: case 0x05: case 0x06: case 0x07: EACH res.f[c] = clampf(A(c) - BC); TO_FD; break;
            case 0x08: case 0x09: case 0x0A: case 0x0B: EACH res.f[c] = clampf(vu.acc.f[c] + A(c) * BC); TO_FD; break;
            case 0x0C: case 0x0D: case 0x0E: case 0x0F: EACH res.f[c] = clampf(vu.acc.f[c] - A(c) * BC); TO_FD; break;
            case 0x10: case 0x11: case 0x12: case 0x13: EACH res.f[c] = A(c) > BC ? A(c) : BC; TO_FD; break;
            case 0x14: case 0x15: case 0x16: case 0x17: EACH res.f[c] = A(c) < BC ? A(c) : BC; TO_FD; break;
            case 0x18: case 0x19: case 0x1A: case 0x1B: EACH res.f[c] = clampf(A(c) * BC); TO_FD; break;
            case 0x1C: EACH res.f[c] = clampf(A(c) * vu.q); TO_FD; break;
            case 0x1D: EACH res.f[c] = A(c) > vu.i ? A(c) : vu.i; TO_FD; break;
            case 0x1E: EACH res.f[c] = clampf(A(c) * vu.i); TO_FD; break;
            case 0x1F: EACH res.f[c] = A(c) < vu.i ? A(c) : vu.i; TO_FD; break;
            case 0x20: EACH res.f[c] = clampf(A(c) + vu.q); TO_FD; break;
            case 0x21: EACH res.f[c] = clampf(vu.acc.f[c] + A(c) * vu.q); TO_FD; break;
            case 0x22: EACH res.f[c] = clampf(A(c) + vu.i); TO_FD; break;
            case 0x23: EACH res.f[c] = clampf(vu.acc.f[c] + A(c) * vu.i); TO_FD; break;
            case 0x24: EACH res.f[c] = clampf(A(c) - vu.q); TO_FD; break;
            case 0x25: EACH res.f[c] = clampf(vu.acc.f[c] - A(c) * vu.q); TO_FD; break;
            case 0x26: EACH res.f[c] = clampf(A(c) - vu.i); TO_FD; break;
            case 0x27: EACH res.f[c] = clampf(vu.acc.f[c] - A(c) * vu.i); TO_FD; break;
            case 0x28: EACH res.f[c] = clampf(A(c) + B(c)); TO_FD; break;
            case 0x29: EACH res.f[c] = clampf(vu.acc.f[c] + A(c) * B(c)); TO_FD; break;
            case 0x2A: EACH res.f[c] = clampf(A(c) * B(c)); TO_FD; break;
            case 0x2B: EACH res.f[c] = A(c) > B(c) ? A(c) : B(c); TO_FD; break;
            case 0x2C: EACH res.f[c] = clampf(A(c) - B(c)); TO_FD; break;
            case 0x2D: EACH res.f[c] = clampf(vu.acc.f[c] - A(c) * B(c)); TO_FD; break;
            case 0x2E: /* OPMSUB: cross product, second half */
                res.f[0] = clampf(vu.acc.f[0] - A(1) * B(2)); res.f[1] = clampf(vu.acc.f[1] - A(2) * B(0));
                res.f[2] = clampf(vu.acc.f[2] - A(0) * B(1)); wr = &vu.vf[fd]; wmask = 0xE; break;
            case 0x2F: EACH res.f[c] = A(c) < B(c) ? A(c) : B(c); TO_FD; break;
            default: sUnknown[0][op]++; break;
            }
        } else {
            uint32_t sp = (fd << 2) | bc;
            switch (sp) {
            case 0x00: case 0x01: case 0x02: case 0x03: EACH res.f[c] = clampf(A(c) + BC); TO_ACC; break;
            case 0x04: case 0x05: case 0x06: case 0x07: EACH res.f[c] = clampf(A(c) - BC); TO_ACC; break;
            case 0x08: case 0x09: case 0x0A: case 0x0B: EACH res.f[c] = clampf(vu.acc.f[c] + A(c) * BC); TO_ACC; break;
            case 0x0C: case 0x0D: case 0x0E: case 0x0F: EACH res.f[c] = clampf(vu.acc.f[c] - A(c) * BC); TO_ACC; break;
            case 0x10: res = vu.vf[ft]; EACH res.f[c] = (float)vu.vf[fs].i[c]; wr = &vu.vf[ft]; wmask = dest; break;
            case 0x11: res = vu.vf[ft]; EACH res.f[c] = (float)vu.vf[fs].i[c] * (1.0f / 16.0f); wr = &vu.vf[ft]; wmask = dest; break;
            case 0x12: res = vu.vf[ft]; EACH res.f[c] = (float)vu.vf[fs].i[c] * (1.0f / 4096.0f); wr = &vu.vf[ft]; wmask = dest; break;
            case 0x13: res = vu.vf[ft]; EACH res.f[c] = (float)vu.vf[fs].i[c] * (1.0f / 32768.0f); wr = &vu.vf[ft]; wmask = dest; break;
            case 0x14: case 0x15: case 0x16: case 0x17: {
                static const float k[4] = {1.0f, 16.0f, 4096.0f, 32768.0f};
                res = vu.vf[ft];
                EACH {
                    double v = (double)A(c) * k[sp - 0x14];
                    res.i[c] = v >= 2147483647.0 ? 0x7FFFFFFF : v <= -2147483648.0 ? (int32_t)0x80000000u : (int32_t)v;
                }
                wr = &vu.vf[ft]; wmask = dest; break;
            }
            case 0x18: case 0x19: case 0x1A: case 0x1B: EACH res.f[c] = clampf(A(c) * BC); TO_ACC; break;
            case 0x1C: EACH res.f[c] = clampf(A(c) * vu.q); TO_ACC; break;
            case 0x1D: res = vu.vf[ft]; EACH res.u[c] = vu.vf[fs].u[c] & 0x7FFFFFFFu; wr = &vu.vf[ft]; wmask = dest; break;
            case 0x1E: EACH res.f[c] = clampf(A(c) * vu.i); TO_ACC; break;
            case 0x1F: { /* CLIP: fs.xyz against +/-|ft.w| */
                float w = fabsf(B(3));
                uint32_t f = (A(0) > w) | (A(0) < -w) << 1 | (A(1) > w) << 2 | (A(1) < -w) << 3 | (A(2) > w) << 4 | (A(2) < -w) << 5;
                int slot = (vu.clipHead + vu.clipCount) & 7;
                vu.clipLatest = ((vu.clipLatest << 6) | f) & 0xFFFFFF;
                vu.clipQueue[slot].cycle = vu.cycle + 4;
                vu.clipQueue[slot].value = vu.clipLatest;
                if (vu.clipCount < 8) { vu.clipCount++; }
                break;
            }
            case 0x20: EACH res.f[c] = clampf(A(c) + vu.q); TO_ACC; break;
            case 0x21: EACH res.f[c] = clampf(vu.acc.f[c] + A(c) * vu.q); TO_ACC; break;
            case 0x22: EACH res.f[c] = clampf(A(c) + vu.i); TO_ACC; break;
            case 0x23: EACH res.f[c] = clampf(vu.acc.f[c] + A(c) * vu.i); TO_ACC; break;
            case 0x24: EACH res.f[c] = clampf(A(c) - vu.q); TO_ACC; break;
            case 0x25: EACH res.f[c] = clampf(vu.acc.f[c] - A(c) * vu.q); TO_ACC; break;
            case 0x26: EACH res.f[c] = clampf(A(c) - vu.i); TO_ACC; break;
            case 0x27: EACH res.f[c] = clampf(vu.acc.f[c] - A(c) * vu.i); TO_ACC; break;
            case 0x28: EACH res.f[c] = clampf(A(c) + B(c)); TO_ACC; break;
            case 0x29: EACH res.f[c] = clampf(vu.acc.f[c] + A(c) * B(c)); TO_ACC; break;
            case 0x2A: EACH res.f[c] = clampf(A(c) * B(c)); TO_ACC; break;
            case 0x2C: EACH res.f[c] = clampf(A(c) - B(c)); TO_ACC; break;
            case 0x2D: EACH res.f[c] = clampf(vu.acc.f[c] - A(c) * B(c)); TO_ACC; break;
            case 0x2E: /* OPMULA: cross product, first half */
                res.f[0] = clampf(A(1) * B(2)); res.f[1] = clampf(A(2) * B(0)); res.f[2] = clampf(A(0) * B(1)); wacc = 1; wmask = 0xE; break;
            case 0x2F: break; /* NOP */
            default: sUnknown[0][64 + (sp & 63)]++; break;
            }
        }
        /* MAC flags (zero and sign of each written field) from the FMAC operations: not MAX / MINI, the
           conversions, ABS or CLIP. They become visible four instructions later, like the clipping flags. */
        if (wmask != 0 && !(op < 0x3C ? ((op >= 0x10 && op <= 0x17) || op == 0x1D || op == 0x1F || op == 0x2B || op == 0x2F)
                                       : ((((fd << 2) | bc) >= 0x10 && ((fd << 2) | bc) <= 0x17) || ((fd << 2) | bc) == 0x1D))) {
            uint32_t f = 0, st;
            int slot;
            for (c = 0; c < 4; c++) {
                if ((wmask >> (3 - c)) & 1) {
                    if ((res.u[c] & 0x7F800000u) == 0) { f |= 1u << (3 - c); }
                    if (res.u[c] & 0x80000000u) { f |= 0x10u << (3 - c); }
                }
            }
            st = (f & 0xF ? 1u : 0u) | (f & 0xF0 ? 2u : 0u);
            vu.statusSticky |= st << 6;
            slot = (vu.macHead + vu.macCount) & 7;
            vu.macQueue[slot].cycle = vu.cycle + 4;
            vu.macQueue[slot].value = f | st << 16;
            if (vu.macCount < 8) { vu.macCount++; } else { vu.macHead = (vu.macHead + 1) & 7; }
        }
upper_done:
        /* ---- lower instruction ---- */
        if (lower && lo != 0x8000033Cu) { /* 0x8000033C: the lower NOP (move vf0, vf0) */
            uint32_t lop = lo >> 25, it = (lo >> 16) & 31, is = (lo >> 11) & 31, id = (lo >> 6) & 31, ld = (lo >> 21) & 15;
            int32_t imm11 = (int32_t)(lo << 21) >> 21;
            uint32_t imm15 = ((lo >> 10) & 0x7800) | (lo & 0x7FF);
#define LDEST(n) ((ld >> (3 - (n))) & 1)
#define MEM(a) (&vu.mem[((uint32_t)(a) & 0x3FF) * 16])
#define SETVI(r, v) do { if ((r) & 15) { vu.vi[(r) & 15] = (uint16_t)(v); } } while (0)
            switch (lop) {
            case 0x00: { Reg m; memcpy(&m, MEM((int32_t)vu.vi[is & 15] + imm11), 16); for (c = 0; c < 4; c++) if (LDEST(c) && it) vu.vf[it].u[c] = m.u[c]; break; }
            case 0x01: { uint8_t *m = MEM((int32_t)vu.vi[it & 15] + imm11); for (c = 0; c < 4; c++) if (LDEST(c)) memcpy(m + c * 4, &vu.vf[is].u[c], 4); break; }
            case 0x04: { uint8_t *m = MEM((int32_t)vu.vi[is & 15] + imm11); for (c = 0; c < 4; c++) if (LDEST(c)) { uint32_t w; memcpy(&w, m + c * 4, 4); SETVI(it, w); } break; }
            case 0x05: { uint8_t *m = MEM((int32_t)vu.vi[is & 15] + imm11); for (c = 0; c < 4; c++) if (LDEST(c)) { uint32_t w = vu.vi[it & 15]; memcpy(m + c * 4, &w, 4); } break; }
            case 0x08: SETVI(it, vu.vi[is & 15] + imm15); break;
            case 0x09: SETVI(it, vu.vi[is & 15] - imm15); break;
            case 0x10: SETVI(1, (vu.clip & 0xFFFFFF) == (lo & 0xFFFFFF)); break;
            case 0x11: vu.clip = vu.clipLatest = lo & 0xFFFFFF; vu.clipCount = 0; break;
            case 0x12: SETVI(1, (vu.clip & lo & 0xFFFFFF) != 0); break;
            case 0x13: SETVI(1, ((vu.clip | lo) & 0xFFFFFF) == 0xFFFFFF); break;
            case 0x1C: SETVI(it, vu.clip & 0xFFF); break;
            case 0x14: SETVI(1, (((vu.mac >> 16) & 0x3F) | vu.statusSticky) == (lo & 0xFFF)); break;   /* FSEQ */
            case 0x15: vu.statusSticky = lo & 0xFC0; break;                                             /* FSSET */
            case 0x16: SETVI(it, (((vu.mac >> 16) & 0x3F) | vu.statusSticky) & (((lo >> 10) & 0x800) | (lo & 0x7FF))); break; /* FSAND */
            case 0x17: SETVI(it, (((vu.mac >> 16) & 0x3F) | vu.statusSticky) | (((lo >> 10) & 0x800) | (lo & 0x7FF))); break;  /* FSOR */
            case 0x18: SETVI(it, (vu.mac & 0xFFFF) == vu.vi[is & 15]); break;                          /* FMEQ */
            case 0x1A: SETVI(it, vu.mac & 0xFFFF & vu.vi[is & 15]); break;                             /* FMAND */
            case 0x1B: SETVI(it, (vu.mac & 0xFFFF) | vu.vi[is & 15]); break;                           /* FMOR */
            case 0x20: branch = 2; target = (vu.pc + 1 + (uint32_t)imm11) & 0x7FF; break;
            case 0x21: SETVI(it, (vu.pc + 2) & 0x7FF); branch = 2; target = (vu.pc + 1 + (uint32_t)imm11) & 0x7FF; break;
            case 0x24: branch = 2; target = vu.vi[is & 15] & 0x7FF; break; /* JR: the register holds an instruction number */
            case 0x25: { uint32_t t = vu.vi[is & 15] & 0x7FF; SETVI(it, (vu.pc + 2) & 0x7FF); branch = 2; target = t; break; }
            case 0x28: if (vu.vi[it & 15] == vu.vi[is & 15]) { branch = 2; target = (vu.pc + 1 + (uint32_t)imm11) & 0x7FF; } break;
            case 0x29: if (vu.vi[it & 15] != vu.vi[is & 15]) { branch = 2; target = (vu.pc + 1 + (uint32_t)imm11) & 0x7FF; } break;
            case 0x2C: if ((int16_t)vu.vi[is & 15] < 0) { branch = 2; target = (vu.pc + 1 + (uint32_t)imm11) & 0x7FF; } break;
            case 0x2D: if ((int16_t)vu.vi[is & 15] > 0) { branch = 2; target = (vu.pc + 1 + (uint32_t)imm11) & 0x7FF; } break;
            case 0x2E: if ((int16_t)vu.vi[is & 15] <= 0) { branch = 2; target = (vu.pc + 1 + (uint32_t)imm11) & 0x7FF; } break;
            case 0x2F: if ((int16_t)vu.vi[is & 15] >= 0) { branch = 2; target = (vu.pc + 1 + (uint32_t)imm11) & 0x7FF; } break;
            case 0x40: {
                uint32_t f = lo & 0x3F;
                if (f < 0x3C) {
                    switch (f) {
                    case 0x30: SETVI(id, vu.vi[is & 15] + vu.vi[it & 15]); break;
                    case 0x31: SETVI(id, vu.vi[is & 15] - vu.vi[it & 15]); break;
                    case 0x32: SETVI(it, vu.vi[is & 15] + (uint32_t)((int32_t)(lo << 21) >> 27)); break;
                    case 0x34: SETVI(id, vu.vi[is & 15] & vu.vi[it & 15]); break;
                    case 0x35: SETVI(id, vu.vi[is & 15] | vu.vi[it & 15]); break;
                    default: sUnknown[1][f]++; break;
                    }
                } else {
                    uint32_t sp = (id << 2) | (lo & 3), fsf = (lo >> 21) & 3, ftf = (lo >> 23) & 3;
                    switch (sp) {
                    case 0x30: if (it) { for (c = 0; c < 4; c++) if (LDEST(c)) vu.vf[it].u[c] = vu.vf[is].u[c]; } break; /* MOVE */
                    case 0x31: if (it) { Reg s = vu.vf[is]; if (LDEST(0)) vu.vf[it].u[0] = s.u[1]; if (LDEST(1)) vu.vf[it].u[1] = s.u[2];
                                         if (LDEST(2)) vu.vf[it].u[2] = s.u[3]; if (LDEST(3)) vu.vf[it].u[3] = s.u[0]; } break; /* MR32 */
                    case 0x34: { Reg m; memcpy(&m, MEM(vu.vi[is & 15]), 16); if (it) { for (c = 0; c < 4; c++) if (LDEST(c)) vu.vf[it].u[c] = m.u[c]; }
                                 SETVI(is, vu.vi[is & 15] + 1); break; } /* LQI */
                    case 0x35: { uint8_t *m = MEM(vu.vi[it & 15]); for (c = 0; c < 4; c++) if (LDEST(c)) memcpy(m + c * 4, &vu.vf[is].u[c], 4);
                                 SETVI(it, vu.vi[it & 15] + 1); break; } /* SQI */
                    case 0x36: { Reg m; SETVI(is, vu.vi[is & 15] - 1); memcpy(&m, MEM(vu.vi[is & 15]), 16);
                                 if (it) { for (c = 0; c < 4; c++) if (LDEST(c)) vu.vf[it].u[c] = m.u[c]; } break; } /* LQD */
                    case 0x37: { uint8_t *m; SETVI(it, vu.vi[it & 15] - 1); m = MEM(vu.vi[it & 15]);
                                 for (c = 0; c < 4; c++) if (LDEST(c)) memcpy(m + c * 4, &vu.vf[is].u[c], 4); break; } /* SQD */
                    case 0x38: { float d = vu.vf[it].f[ftf], n = vu.vf[is].f[fsf]; /* DIV */
                                 vu.qPending = d != 0.0f ? clampf(n / d) : ((n < 0.0f) != (d < 0.0f) || (n < 0.0f && d == 0.0f) ? -3.4028235e38f : 3.4028235e38f);
                                 vu.qReady = vu.cycle + 7; break; }
                    case 0x39: vu.qPending = sqrtf(fabsf(vu.vf[it].f[ftf])); vu.qReady = vu.cycle + 7; break;
                    case 0x3A: { float d = sqrtf(fabsf(vu.vf[it].f[ftf])); vu.qPending = d != 0.0f ? clampf(vu.vf[is].f[fsf] / d) : 3.4028235e38f;
                                 vu.qReady = vu.cycle + 13; break; }
                    case 0x3B: if (vu.qReady != 0) { vu.q = vu.qPending; vu.qReady = 0; } break; /* WAITQ */
                    case 0x3C: SETVI(it, vu.vf[is].u[fsf]); break;                                /* MTIR */
                    case 0x3D: if (it) { for (c = 0; c < 4; c++) if (LDEST(c)) vu.vf[it].i[c] = (int16_t)vu.vi[is & 15]; } break; /* MFIR */
                    case 0x3E: { uint8_t *m = MEM(vu.vi[is & 15]); for (c = 0; c < 4; c++) if (LDEST(c)) { uint32_t w; memcpy(&w, m + c * 4, 4); SETVI(it, w); } break; } /* ILWR */
                    case 0x3F: { uint8_t *m = MEM(vu.vi[is & 15]); for (c = 0; c < 4; c++) if (LDEST(c)) { uint32_t w = vu.vi[it & 15]; memcpy(m + c * 4, &w, 4); } break; } /* ISWR */
                    case 0x64: if (it) { for (c = 0; c < 4; c++) if (LDEST(c)) vu.vf[it].f[c] = vu.p; } break; /* MFP */
                    case 0x68: SETVI(it, vu.top); break;   /* XTOP */
                    case 0x69: SETVI(it, vu.itop); break;  /* XITOP */
                    case 0x6C: kick(vu.vi[is & 15]); break; /* XGKICK */
                    case 0x7B: break;                       /* WAITP */
                    default: sUnknown[1][64 + (sp & 63)]++; break;
                    }
                }
                break;
            }
            default: sUnknown[1][lop & 63]++; break;
            }
        }
        /* ---- commit the upper instruction's result ---- */
        if (wr != NULL && wr != &vu.vf[0]) {
            for (c = 0; c < 4; c++) if ((wmask >> (3 - c)) & 1) wr->u[c] = res.u[c];
        } else if (wacc) {
            for (c = 0; c < 4; c++) if ((wmask >> (3 - c)) & 1) vu.acc.u[c] = res.u[c];
        }
        vu.vf[0].f[0] = vu.vf[0].f[1] = vu.vf[0].f[2] = 0.0f;
        vu.vf[0].f[3] = 1.0f;
        /* ---- next instruction: branches take effect after one more instruction; so does the end ---- */
        if (ending) {
            vu.pc = next;
            sProg[slot].instr += sStatInstr - before;
            sProg[slot].kicks += sStatKicks - kbefore;
            return;
        }
        if (hi & 0x40000000u) {
            ending = 1;
        }
        if (branch == 1) {
            vu.pc = target;
            branch = 0;
        } else {
            if (branch == 2) {
                branch = 1;
            }
            vu.pc = next;
        }
    }
    {
        static int reported;
        if (!reported++) {
            uint32_t k, lo2, hi2;
            { FILE *fp = fopen("shots/vu1_micro.bin", "wb"); if (fp) { fwrite(vu.micro, 1, sizeof(vu.micro), fp); fclose(fp); }
              fp = fopen("shots/vu1_mem.bin", "wb"); if (fp) { fwrite(vu.mem, 1, sizeof(vu.mem), fp); fclose(fp); } }
            rt_log("VU1: program at %u did not end; pc %u, vi %04x %04x %04x %04x %04x %04x %04x %04x %04x %04x %04x %04x %04x %04x %04x %04x",
                   start, vu.pc, vu.vi[0], vu.vi[1], vu.vi[2], vu.vi[3], vu.vi[4], vu.vi[5], vu.vi[6], vu.vi[7], vu.vi[8],
                   vu.vi[9], vu.vi[10], vu.vi[11], vu.vi[12], vu.vi[13], vu.vi[14], vu.vi[15]);
            rt_log("  top %u tops %u base %u ofst %u itop %u; code around pc:", vu.top, vu.tops, vu.base, vu.ofst, vu.itop);
            for (k = (vu.pc > 24 ? vu.pc - 24 : 0); k < vu.pc + 12; k++) {
                memcpy(&lo2, &vu.micro[(k & 0x7FF) * 8], 4);
                memcpy(&hi2, &vu.micro[(k & 0x7FF) * 8 + 4], 4);
                rt_log("  %4u: %08x %08x", k, hi2, lo2);
            }
        }
    }
}

/* ---------------------------------------------------------------------------------------------- shader versions */

/* Program 0 (the fighters' models; 127 instructions uploaded) without the interpreter: the batch at TOP is two
   GIF headers and one strip; both layers go to the GPU back end with the constants, which does the vertex work in
   shaders/vu0.vert. Layout of the batch (verified on dumps): +0 GIF tag "one A+D register", +1 TEX0_1 of the
   texture layer, +2 TEX0_2 of the toon layer, +3 / +4 the primitive tags of the two layers (NLOOP = vertices,
   PRIM in the tag), +5 the vertices, three quadwords each. */
static int hle_program0(void) {
    uint8_t pkt[32];
    uint64_t tag[2];
    uint32_t top = vu.top & 0x3FF, count;
    int layer;

    memcpy(tag, &vu.mem[(top + 3) * 16], 16);
    count = (uint32_t)(tag[0] & 0x7FFF);
    if (count < 3 || top + 5 + count * 3 > 1024) {
        return 0;
    }
    for (layer = 0; layer < 2; layer++) {
        memcpy(pkt, &vu.mem[top * 16], 16);
        memcpy(pkt + 16, &vu.mem[(top + 1 + (uint32_t)layer) * 16], 16);
        Gs_Gif(pkt, 2); /* the layer's TEX0 */
        memcpy(tag, &vu.mem[(top + 3 + (uint32_t)layer) * 16], 16);
        Gs_RegWrite(0, (tag[0] >> 47) & 0x7FF); /* PRIM from the tag */
        GsGpu_DrawVu0(layer, (int)((tag[0] >> 56) & 1), (const float *)&vu.mem[(top + 5) * 16], count, (const float *)vu.mem);
    }
    sStatKicks++;
    return 1;
}

/* Program 1 (124 instructions): a second pass over some fighters' parts. The batch is program 0's. Layer 0 is
   program 0's layer 0 (model texture, colour from constant 22); layer 1 takes its texture from constant 26 and
   its coordinates from the normal in a camera-aligned frame (vu0.vert layer 5). A batch whose first normal has
   0 in the low 16 bits of its 4th word is not drawn. */
static int hle_program1(void) {
    uint8_t pkt[32];
    uint64_t tag[2];
    uint32_t top = vu.top & 0x3FF, count, mark;
    int layer;

    memcpy(tag, &vu.mem[(top + 3) * 16], 16);
    count = (uint32_t)(tag[0] & 0x7FFF);
    if (count < 3 || top + 5 + count * 3 > 1024) {
        return 0;
    }
    memcpy(&mark, &vu.mem[(top + 6) * 16 + 12], 4);
    if ((mark & 0xFFFF) == 0) {
        return 1;
    }
    for (layer = 0; layer < 2; layer++) {
        memcpy(pkt, &vu.mem[top * 16], 16);
        memcpy(pkt + 16, layer == 0 ? &vu.mem[(top + 1) * 16] : &vu.mem[26 * 16], 16);
        Gs_Gif(pkt, 2); /* the layer's TEX0 */
        memcpy(tag, &vu.mem[(top + 3 + (uint32_t)layer) * 16], 16);
        Gs_RegWrite(0, (tag[0] >> 47) & 0x7FF); /* PRIM from the tag */
        GsGpu_DrawVu0(layer == 0 ? 0 : 5, (int)((tag[0] >> 56) & 1), (const float *)&vu.mem[(top + 5) * 16], count, (const float *)vu.mem);
    }
    sStatKicks++;
    return 1;
}

/* Program 4 (the stage; 399 instructions uploaded). After MSCALF 0 the first MSCNT only takes a one-quadword
   object header; every later MSCNT is a batch: +0 GIF tag "one A+D register" with EOP, +1 its data (the texture),
   +2 the primitive tag (NLOOP = vertices, PRIM in the tag, registers ST, RGBAQ, XYZ2), +3 the vertices, three
   quadwords each (position, colour as floats, texture coordinates). One batch is one strip. */
static int sP4Batches; /* MSCNTs since the last MSCALF */

static int hle_program4(void) {
    uint64_t tag[2];
    uint32_t top = vu.top & 0x3FF, count;

    memcpy(tag, &vu.mem[(top + 2) * 16], 16);
    count = (uint32_t)(tag[0] & 0x7FFF);
    if (count < 3 || top + 3 + count * 3 > 1024) {
        return 0;
    }
    Gs_Gif(&vu.mem[top * 16], 2);
    Gs_RegWrite(0, (tag[0] >> 47) & 0x7FF);
    GsGpu_DrawVu4((int)((tag[0] >> 56) & 1), (const float *)&vu.mem[(top + 3) * 16], count, (const float *)vu.mem);
    sStatKicks++;
    return 1;
}

/* Programs 2a / 2b (99 / 101 instructions; a fighter model in one flat colour: the flat shadow and the silhouette
   drawn into the shadow page; decomp src/vu1/prog2a.vsm, prog2b.vsm). The chains are the fighters' own, so the
   batch is program 0's: +0 A+D tag, +1 its data, +4 the primitive tag (count in the low 15 bits), vertices from
   +5, three quadwords each (position with the bone weight in w, normal (not used), s t 1). Constants: 0..3 bone
   A, 4..7 bone B, 8 / 9 pivots, 10 the colour, 11..14 the screen matrix. That is program 0's first layer with
   the constants in other places, so the same shader draws it. (2a also drops triangles with a vertex outside
   the view volume; the GPU clips them instead.) */
static int hle_program2(void) {
    float consts[96];
    uint64_t tag[2];
    uint32_t top = vu.top & 0x3FF, count;

    memcpy(tag, &vu.mem[(top + 4) * 16], 16);
    count = (uint32_t)(tag[0] & 0x7FFF);
    if (count < 3 || top + 5 + count * 3 > 1024) {
        return 0;
    }
    memset(consts, 0, sizeof(consts));
    memcpy(&consts[0], &vu.mem[0], 10 * 16);          /* bones and pivots: as in program 0 */
    memcpy(&consts[56], &vu.mem[11 * 16], 4 * 16);    /* screen matrix: program 0 has it at 14..17 */
    memcpy(&consts[88], &vu.mem[10 * 16], 16);        /* colour: program 0's layer 0 colour at 22 */
    Gs_Gif(&vu.mem[top * 16], 2);
    Gs_RegWrite(0, (tag[0] >> 47) & 0x7FF); /* PRIM from the tag */
    /* the context is the one of the PRIM in force, not the tag's: the shadow passes run with PRMODECONT.AC = 0,
       where the attributes (texturing, blending, context) come from PRMODE and the tag only gives the type */
    GsGpu_DrawVu0(2, (int)((gGs.prim >> 9) & 1), (const float *)&vu.mem[(top + 5) * 16], count, consts);
    sStatKicks++;
    return 1;
}

/* Program 6 (451 instructions; the ground shadow: decomp src/vu1/prog6.vsm). After MSCALF 0 the first MSCNT only
   takes one quadword (the tag for the clipper's fans); every later MSCNT is a batch: +0 / +1 a TEX0 tag and data
   that the program never sends, +2 the primitive tag (PRE set, NLOOP = vertices), +3 the vertices, four
   quadwords each. */
/* Programs 8 (animated stage objects; 94 instructions) and 7 (debris; 104). Both take the stage's batch: +0 GIF
   tag "one A+D register", +1 the texture, +2 the primitive tag, +3 the vertices (position, colour as floats,
   texture coordinates). 8 is the fighters' two-matrix skinning with the colour of each vertex; 7 is rigid, takes
   its alpha from the mesh and does not draw a triangle whose last vertex carries a flag (low 16 bits of the
   position's 4th word). Both go through the fighter shader (vu0.vert, layers 3 and 4). */
static int hle_program78(int layer) {
    float consts[96];
    uint64_t tag[2];
    uint32_t top = vu.top & 0x3FF, count;

    memcpy(tag, &vu.mem[(top + 2) * 16], 16);
    count = (uint32_t)(tag[0] & 0x7FFF);
    if (count < 3 || top + 3 + count * 3 > 1024) {
        return 0;
    }
    memset(consts, 0, sizeof(consts));
    if (layer == 3) {
        memcpy(&consts[0], &vu.mem[0], 10 * 16);        /* matrices A, B and their pivots */
        memcpy(&consts[56], &vu.mem[10 * 16], 4 * 16);  /* screen matrix */
    } else {
        memcpy(&consts[0], &vu.mem[0], 4 * 16);         /* the mesh's matrix, for both halves of the blend */
        memcpy(&consts[16], &vu.mem[0], 4 * 16);
        memcpy(&consts[56], &vu.mem[4 * 16], 4 * 16);   /* screen matrix */
        memcpy(&consts[91], &vu.mem[12 * 16 + 12], 4);  /* the mesh's alpha */
    }
    Gs_Gif(&vu.mem[top * 16], 2);
    Gs_RegWrite(0, (tag[0] >> 47) & 0x7FF);
    GsGpu_DrawVu0(layer, (int)((tag[0] >> 56) & 1), (const float *)&vu.mem[(top + 3) * 16], count, consts);
    sStatKicks++;
    return 1;
}

static int sP6Batches;

static int hle_program6(void) {
    uint64_t tag[2];
    uint32_t top = vu.top & 0x3FF, count;

    memcpy(tag, &vu.mem[(top + 2) * 16], 16);
    count = (uint32_t)(tag[0] & 0x7FFF);
    if (count < 3 || top + 3 + count * 4 > 1024) {
        return 0;
    }
    Gs_RegWrite(0, (tag[0] >> 47) & 0x7FF);
    GsGpu_DrawVu6((int)((gGs.prim >> 9) & 1), (const float *)&vu.mem[(top + 3) * 16], count, (const float *)vu.mem);
    sStatKicks++;
    return 1;
}

/* ---- the homogeneous fast path (tools/vu/vuhfp.py): IW_VU_HFP=0 off ---- */
typedef float v4sf __attribute__((vector_size(16)));
int g_vu_hfp = -1;
static unsigned sHfpCalls;
int Gs_GpuOn(void);
/* can the GS thread take the batch's packet as homogeneous vertices: its tag (before anything is written) is the one
   tag of a gouraud triangle packet (list, strip, fan) of the registers the batch makes in that order */
int hv_tag_ok(v4sf tag, uint32_t n, uint32_t layout) {
    uint64_t lo, hi;
    memcpy(&lo, &tag, 8);
    memcpy(&hi, (const uint8_t *)&tag + 8, 8);
    if ((lo & 0x7FFF) != n || !((lo >> 46) & 1) || ((lo >> 58) & 3) != 0)
        return 0;
    uint32_t prim = (uint32_t)(lo >> 47) & 0x7FF, type = prim & 7;
    if (type < 3 || type > 5 || !((prim >> 3) & 1))
        return 0;
    uint32_t nreg = (uint32_t)(lo >> 60) & 15;
    if (nreg != (layout & 15))
        return 0;
    for (uint32_t i = 0; i < nreg; i++) {
        uint32_t r = (uint32_t)(hi >> (4 * i)) & 15, want = (layout >> (4 + 4 * i)) & 15;
        if (r != want && !(want == 4 && r == 5))
            return 0;
    }
    return 1;
}
static int sHfpMode = -1;   /* IW_VU_HFP: 0 off, 1 on, 2 on and off by perf report period (comparing them) */
static int hfp_on(void) {
    if (g_vu_hfp < 0) {
        const char *e = getenv("IW_VU_HFP");
#ifdef PLATFORM_VITA
        sHfpMode = e ? atoi(e) : 1;   /* (on: 11-15 pictures/s in a demo fight against 8-9 off, build 43) */
#else
        sHfpMode = e ? atoi(e) : 1;
#endif
        if (!g_gs_split || !Gs_GpuOn())
            sHfpMode = 0;
        g_vu_hfp = sHfpMode != 0;
        rt_log("VU1: homogeneous fast path %s", sHfpMode == 2 ? "on and off by turns (IW_VU_HFP=2)" : g_vu_hfp ? "on (the GPU divides and clips)" : "off");
    }
    return g_vu_hfp;
}
/* the VU worker (gs.c) */
static unsigned sHfpPosted;
int g_hfp_skinned;   /* (IW_HFP_STATS, PC: an unpack since the last batch had data from the characters' skinning) */

/* the batch through its fast path: its vertices into the GS thread's stream as a block, then what its packet has
   after them (the program's closing tags); 1 done, 0 not (nothing changed) */
int gpu_arena_direct(void);
void *gpu_arena_take(uint32_t n, uint32_t *base, uint32_t *end);
void gpu_hv_from_soa(void *dst, const uint8_t *data, uint32_t n, uint32_t soff);
#ifndef PLATFORM_VITA
/* IW_VU_POISON=1 (PC, a test for the VU worker's private copies): each fast-path batch run as vk_ then vl_, and the
   VU memory vl_ wrote over (its vertices' own stores into VU memory) filled with 0x7FBADBAD afterwards; kicks and
   the fast path's vertex blocks counted for that word and for NaNs. Nothing reading those stores later: nothing
   found beyond what the same run finds without the poison (IW_VU_POISON=2: the scan alone) */
int g_vu_poison = -1;
uint64_t g_poison_in_batches;
uint64_t g_poison_q, g_poison_batches, g_poison_kick_hits, g_poison_kick_nans, g_poison_hv_hits, g_poison_hv_nans, g_poison_kick_words;
static void poison_scan(const uint8_t *p, uint32_t len, uint64_t *hits, uint64_t *nans) {
    for (uint32_t i = 0; i + 4 <= len; i += 4) {
        uint32_t w;
        memcpy(&w, p + i, 4);
        if (w == 0x7FBADBADu || w == 0x7FFADBADu)
            (*hits)++;
        else if ((w & 0x7F800000u) == 0x7F800000u && (w & 0x7FFFFFu))
            (*nans)++;
    }
}
static void poison_scan_k(const uint8_t *p, uint32_t len) { poison_scan(p, len, &g_poison_kick_hits, &g_poison_kick_nans); }
/* (a fast-path block's real vertices only: the four at a time layout's lanes past n hold whatever lay beyond) */
static void poison_scan_hv(const uint8_t *data, uint32_t n, uint32_t flags, uint64_t *hits, uint64_t *nans) {
    for (uint32_t v = 0; v < n; v++) {
        uint32_t w[9];
        hv_vertex(data, flags, v, w);
        poison_scan((const uint8_t *)w, 36, hits, nans);
    }
}
static uint32_t poison_run(const VuNativeProg *np, uint8_t *out) {
    static VuState st;
    static uint8_t m1[0x4000];
    memcpy(&st, &vu, sizeof vu);
    VuJob jj;
    uint32_t rk = np->kfn(&jj);
    if (rk == 0 || rk == 0xFFFFFFFFu) {
        memcpy(&vu, &st, sizeof vu);
        return np->hfn(out);
    }
    memcpy(m1, vu.mem, sizeof m1);
    {   /* (the batch's own quadwords that hold the poison as it starts, for the log below) */
        char where[256];
        int wl = 0, cnt = 0;
        for (uint32_t q = 0; q < jj.lend + 12 && jj.top + q < 1024; q++) {
            int lanes = 0;
            for (int l = 0; l < 4; l++) {
                uint32_t wv;
                memcpy(&wv, &vu.mem[(jj.top + q) * 16 + 4 * l], 4);
                if (wv == 0x7FBADBADu) lanes |= 1 << l;
            }
            if (lanes) {
                cnt++;
                if (wl < 200) wl += snprintf(where + wl, sizeof where - wl, " %u:%x", q, lanes);
            }
        }
        where[wl] = 0;
        {   /* (IW_VU_DSRC_CHECK=2: a batch that begins with the poison in its own vertices' quadwords: its unpack did not
               bring them all, it reads what a batch before left) */
            extern uint64_t g_poison_in_batches;
            uint32_t is_ = (jj.lend - 1) / (jj.n + 1), in_ = (jj.lend - 1) % (jj.n + 1) ? jj.lend : 1 + is_ * jj.n;
            for (uint32_t q = 0; q < in_ && jj.top + q < 1024; q++) {
                uint32_t wv;
                memcpy(&wv, &vu.mem[(jj.top + q) * 16], 4);
                if (wv == 0x7FBADBADu) { g_poison_in_batches++; break; }
            }
        }
        jj.loop(&jj, out);
        uint64_t h0 = 0, n0 = 0;
        poison_scan_hv(out, jj.n, hv_flags(rk), &h0, &n0);
        if (h0) {
            char key[96];
            snprintf(key, sizeof key, "poison_%016llx_%u", (unsigned long long)np->hash, np->entry);
            rt_log_once(key, "VU1 poison: %016llx entry %u: %llu poisoned words in its vertices (n %u, top %u, lend %u); its quadwords poisoned as it began (from top: lanes): %d:%s",
                        (unsigned long long)np->hash, np->entry, (unsigned long long)h0, jj.n, jj.top, jj.lend, cnt, where);
        }
    }
    if (g_vu_poison == 1)
        for (uint32_t q = 0; q < 1024; q++)
            if (memcmp(&vu.mem[q * 16], &m1[q * 16], 16)) {
                static const uint32_t pat[4] = {0x7FBADBADu, 0x7FBADBADu, 0x7FBADBADu, 0x7FBADBADu};
                memcpy(&vu.mem[q * 16], pat, 16);
                g_poison_q++;
            }
    g_poison_batches++;
    return rk;
}
#endif
/* ---- one vertex after another from the fast path (IW_HV_AOS=0: off; IW_AB=hvaos). The four at a time loops wrote
   their vertices field by field (hv_put4s / hv_puts), and the GS thread made records of them (hv_from_soa, the
   ADC bits a byte at a time): ~30% of the GS thread in a host fight's instruction counts (callgrind), now the
   pipeline's slowest. The writers put the records themselves (hv_put4's transposes: a few instructions per four
   vertices on the draw thread). Not with the VU worker (its jobs run the same writers on another thread). ---- */
int g_hv_aos;
static int s_hv_aos = -1;
static inline int hv_aos_want(void) {
    if (s_hv_aos < 0) {
        s_hv_aos = !(getenv("IW_HV_AOS") && atoi(getenv("IW_HV_AOS")) == 0);
        rt_log("VU1: the fast path's vertices %s", s_hv_aos ? "one after another (IW_HV_AOS=0: four at a time, made records by the GS thread)" :
               "four at a time (IW_HV_AOS=0)");
    }
    extern int g_vu_wk_mode;
    extern volatile int g_vu_wk_active;
    extern volatile uint32_t g_ab_mask2;
    return s_hv_aos && !(g_vu_wk_mode && g_vu_wk_active) && !(g_ab_mask2 & 16u)
#ifdef IW_PC_DEBUG
           && g_vu_poison <= 0
#endif
        ;
}
/* (after the fast path wrote with g_hv_aos set: the block's flags as one vertex after another, the records moved to
   the buffer's start if the loop's groups began at a slot offset) */
static inline uint32_t hv_aos_fix(uint8_t *buf, uint32_t n, uint32_t flags) {
    if (!(flags & HV_SOA))
        return flags;
    uint32_t soff = (flags >> 3) & 3u;
    if (soff)
        memmove(buf, buf + 36u * soff, 36u * n);
    return flags & ~(HV_SOA | (3u << 3));
}
/* the GIF packet at VU address addr (tags up to EOP) copied to dst when it is at most KICK_INLINE_MAX bytes and does not
   wrap round VU memory, counted as a kick: its length, else 0 (GsVu1_Kick then) */
#define KICK_INLINE_MAX 256u
static unsigned sKickInline;
static uint32_t kick_inline(uint32_t addr, uint8_t *dst) {
#ifdef IW_PC_DEBUG
    if (g_vu_poison > 0 || sCap || sKickMute)
        return 0;
#endif
    uint32_t a0 = (addr & 0x3FF) * 16, a = a0, len = 0;
    for (;;) {
        uint64_t lo;
        memcpy(&lo, &vu.mem[a & 0x3FFF], 8);
        uint32_t nloop = lo & 0x7FFF, flg = (lo >> 58) & 3, nreg = (lo >> 60) & 15;
        if (nreg == 0) nreg = 16;
        uint32_t qw = 1 + (flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop);
        if (len + qw * 16 > KICK_INLINE_MAX || a0 + len + qw * 16 > 0x4000)
            return 0;
        len += qw * 16;
        a += qw * 16;
        if ((lo >> 15) & 1)
            break;
    }
    qcopy(dst, &vu.mem[a0], len / 16);
    sStatKicks++;
    sVsKickQw[sVsCur] += len / 16;
    sKickInline++;
    return len;
}
/* ---- Strips run together (IW_HV_CO=1 default, IW_AB=hvco: not every other period). A character's mesh comes as
   strips of 6-15 vertices, each its own unpack and MSCNT (~60% of a fight's ~2700 batches a picture, 9 vertices on
   average), and each made a block in the GS stream: its header, its vertices, the program's tail packet (a PACKED
   tag of NOP registers with EOP, PRIM through PRE), and the GS thread's work for a block (the tags, the state, the
   arena, the indices) and the draw thread's reserve and commit for each. Now a batch of the same program whose block
   would follow the last one with nothing between (its tag the same but for NLOOP, the same flags, one vertex after
   another, a triangle strip with PRE and a NOP tail) goes on in the open block: its vertices after the last strip's
   (at an even index, a copy of the last vertex in between if need be, so that the culling's every-other-triangle
   turn is as it was), its first two vertices with the ADC bit (no triangle ends at them: the strip starts again, as
   the tag's PRIM made the GS start it), the intermediate tails left out (they set PRIM only, before the next block's
   tag sets it again). The open block is finished before anything else enters the GS stream (gs.c: gs_stage_reserve
   and gq_flush call hv_co_close), at most CO_MAXV vertices. The triangles are the same ones in the same order. ---- */
#define CO_MAXV 160u
#define CO_ROOM (48u + (CO_MAXV + 8u) * 36u + KICK_INLINE_MAX)
static struct {
    uint8_t *d;                 /* the open block (its 48-byte header written at the close) */
    const VuNativeProg *np;
    uint32_t n, flags, tail_len;
    uint8_t tag[16];            /* the first batch's GIF tag */
    uint8_t tail[KICK_INLINE_MAX];   /* the last batch's tail packet */
} s_co;
volatile int g_hv_co_open;      /* (gs.c looks at it before anything enters the GS stream) */
static unsigned sCoBatches, sCoBlocks;
static int s_co_on = -1;
static int hv_co_want(void) {
    if (s_co_on < 0) {
        s_co_on = !(getenv("IW_HV_CO") && atoi(getenv("IW_HV_CO")) == 0) && !getenv("IW_VU_WARM") && !getenv("IW_HV_AOS_CHECK")
#ifdef IW_PC_DEBUG
                  && !(getenv("IW_VU_POISON") && atoi(getenv("IW_VU_POISON")) > 0)
#endif
            ;
    }
    extern volatile uint32_t g_ab_mask2;
    return s_co_on && !(g_ab_mask2 & (1u << 25)) && hv_aos_want() && !(g_ab_mask2 & 131072u);
}
void nv_close(void);
void hv_co_close(void) {
    if (!g_hv_co_open)
        return;
    if (g_hv_co_open == 2) {   /* (a native block: nv_call below) */
        nv_close();
        return;
    }
    g_hv_co_open = 0;
    uint8_t *d = s_co.d;
    static const uint64_t magic[2] = {IW_HV_MAGIC_LO, IW_HV_MAGIC_HI};
    memcpy(d, magic, 16);
    memcpy(d + 16, s_co.tag, 16);
    uint32_t data = hv_bytes(s_co.n, s_co.flags);
    uint32_t hdr[4] = {s_co.n, data / 16, s_co.flags, 1};
    memcpy(d + 32, hdr, 16);
    memcpy(d + 48 + data, s_co.tail, s_co.tail_len);
    sCoBlocks++;
    gs_stage_commit_bytes(48 + data + s_co.tail_len);
}
/* whether the batch just run (its tag at VU address ka, n vertices) can be part of a block of strips: a PACKED tag
   with PRE, a triangle strip, no EOP, and after its vertices a tail packet of NOP registers with EOP: its address in
   VU memory (bytes) in *tat, its length in *tlen (copied by the caller, once it is kept) */
static int co_block_ok(uint32_t ka, uint32_t n, uint32_t *tat, uint32_t *tlen) {
    uint64_t lo;
    memcpy(&lo, &vu.mem[ka * 16], 8);
    uint32_t nreg = (uint32_t)(lo >> 60) & 15;
    if (!nreg) nreg = 16;
    if (((lo >> 15) & 1) || !((lo >> 46) & 1) || ((lo >> 58) & 3) != 0 || ((lo >> 47) & 7) != 4)
        return 0;
    uint32_t ta = (ka + 1 + n * nreg) & 0x3FF;
    uint64_t tlo, thi;
    memcpy(&tlo, &vu.mem[ta * 16], 8);
    memcpy(&thi, &vu.mem[ta * 16 + 8], 8);
    uint32_t tn = (uint32_t)(tlo >> 60) & 15;
    if (!tn) tn = 16;
    uint64_t m = tn >= 16 ? ~0ull : ((1ull << (4 * tn)) - 1);
    if (!((tlo >> 15) & 1) || ((tlo >> 58) & 3) != 0 || (thi & m) != m)
        return 0;
    uint32_t len = 16u * (1u + (uint32_t)(tlo & 0x7FFF) * tn);
    if (len > KICK_INLINE_MAX || ta * 16u + len > 0x4000u)
        return 0;
    *tat = ta * 16u;
    *tlen = len;
    return 1;
}
static uint8_t s_co_tmp[(CO_MAXV + 8u) * 36u];
/* (src: the batch's quadwords where the UNPACK before its MSCNT has them, cnt of them, not in VU memory:
   GsVu1_UnpackCont below; NULL: in VU memory) */
/* (build 197) the fast path's checks and vertices in one (np->ffn, tools/vu/vuhfp.py vf_) for the batches read where
   their unpack has them; IW_VU_FUSED=0: the two as before (vd_, then its job's loop); IW_AB=vfused: by turns */
static int s_vf_on = -1;
static inline int vf_on(void) {
    if (__builtin_expect(s_vf_on < 0, 0)) {
        const char *e = getenv("IW_VU_FUSED");
        s_vf_on = !(e && atoi(e) == 0);
        rt_log("VU1: a batch read where its unpack has it %s", s_vf_on ? "checked and drawn in one function (IW_VU_FUSED=0: two)" :
               "checked, then drawn (IW_VU_FUSED=0)");
    }
    extern volatile uint32_t g_ab_mask2;
    return s_vf_on && !(g_ab_mask2 & (1u << 30));
}
/* ---- Native draws (build 207, the 60 fps work: NEXT.md "Native draws, the design"). The fight's programs whose
   arithmetic is a matrix times the position and a few constants (hv_block.h's NV_ kinds): done by the GPU's vertex
   programs from the batch's raw vertices (quadwords 1-3 of each) and the constants, instead of here a vertex at a
   time. ---- */
#define NK_NONE NV_NONE
#define NK_CEL NV_CEL
typedef NvHead NatU;
/* (each program's entries: 8 the mesh's first batch, which copies its constants from 48-52 to 70-74 and 155 as well;
   then 150 / 160 / 153 / 150 / 180 its strips, 76 / 83 / 78 / 76 / 93 its other primitives, by VI13) */
/* (build 227) the stage programs with their fog by the depth (15b82280) and their s t moved (2d19851e) as native kinds;
   (228) the projected texture's (97a70143). IW_NV_STAGEF=0: not (the fast path's vertices, as before); IW_AB=stagef:
   not by turns (the third mask's bit 18) */
static int s_nv_stagef = -1;
static inline int nv_stagef_on(void) {
    if (__builtin_expect(s_nv_stagef < 0, 0)) {
        s_nv_stagef = !(getenv("IW_NV_STAGEF") && atoi(getenv("IW_NV_STAGEF")) == 0);
        rt_log("VU1: the stage programs with their fog by the depth (15b82280) and their s t moved (2d19851e) %s", s_nv_stagef ? "drawn by the GPU's own vertex programs (IW_NV_STAGEF=0: the fast path's vertices)" :
               "through the fast path's vertices (IW_NV_STAGEF=0)");
    }
    extern volatile uint32_t g_ab_mask3;
    return s_nv_stagef && !(g_ab_mask3 & (1u << 18));
}
static inline int native_kind(const VuNativeProg *np) {
    switch (np->hash) {
    case 0x6fcc31fd650f610full: return NV_FLAT;
    case 0x19b3e9d376c7abb6ull: return NV_CEL;
    case 0x5108cf4a54c9c88bull: return NV_STAGE;
    case 0x9d7b9307e4522116ull: return NV_SCALED;
    case 0xd8bfbb855cbaed9cull: return NV_OUTLINE;
    case 0x15b82280d8a55b01ull: return nv_stagef_on() ? NV_STAGEF : NV_NONE;   /* (build 227) */
    case 0x2d19851eefae3358ull: return nv_stagef_on() ? NV_STAGEU : NV_NONE;
    case 0x97a70143ccf0e1a2ull: return nv_stagef_on() ? NV_PROJ : NV_NONE;   /* (build 228) */
    default: return NV_NONE;
    }
}
/* the constants its kind reads (the rest 0, so that batches of one mesh compare equal), as the batch has left them
   (word by word: the C library's memcpy and memset for these small pieces were most of the native path's cost on
   the draw thread, the ARM model's count) */
static inline void nv_qcopy(uint32_t *d, const void *s, int nq) {
    const uint32_t *w = (const uint32_t *)s;
    for (int i = 0; i < 4 * nq; i++)
        d[i] = w[i];
}
static void native_consts(int kind, NatU *u) {
    uint32_t *uw = (uint32_t *)u;
    nv_qcopy(uw, &vu.vf[1], 4);                 /* m */
    if (kind == NV_CEL || kind == NV_PROJ)
        nv_qcopy(uw + 16, &vu.vf[5], 4);        /* l */
    else {
        for (int i = 16; i < 32; i++) uw[i] = 0;
        if (kind == NV_STAGEF)
            nv_qcopy(uw + 16, &vu.mem[70 * 16], 1);   /* (l[0]: M70, the fog's constants) */
    }
    nv_qcopy(uw + 32, &vu.mem[73 * 16], 1);     /* c */
    const uint32_t *m72 = (const uint32_t *)&vu.mem[72 * 16], *m155 = (const uint32_t *)&vu.mem[155 * 16];
    const uint32_t *m65 = (const uint32_t *)&vu.mem[65 * 16];
    uw[36] = kind == NV_CEL ? m155[3] : kind == NV_OUTLINE ? m72[3] : kind == NV_STAGEU ? m65[0] : 0u;   /* k[0] */
    uw[37] = kind == NV_CEL ? m72[3] : kind == NV_STAGEU ? m65[1] : 0u;                                  /* k[1] */
    uint32_t f = *(const uint32_t *)&vu.mem[70 * 16] & 0xFFFFu;
    if (kind == NV_OUTLINE)   /* (its fog word: 70.x + 1 and 70.x by turns, no ADC; nv_ok: only when the two give one fog byte) */
        f &= 0x7FFFu;
    if (kind == NV_STAGEF)
        f = 0;   /* (the fog the vertex's own; no ADC: nv_ok) */
    else if (kind == NV_PROJ)
        f = 16u;   /* (FTOI4 of w times 1 / w: the fog byte 1) */
    u->fog = f;
    u->kind = (uint32_t)kind;
    u->ns = u->n = u->ni = u->pad = 0;
}
/* the GPU's constants of two batches the same (NV_UCMP bytes, 40 words) */
static inline int nv_same_consts(const NatU *a, const NatU *b) {
    const uint32_t *x = (const uint32_t *)a, *y = (const uint32_t *)b;
    uint32_t d = 0;
    for (int i = 0; i < (int)(NV_UCMP / 4); i++)
        d |= x[i] ^ y[i];
    return d == 0;
}
/* two GIF tags the same but for NLOOP */
static inline int nv_same_tag(const uint8_t *a, const uint8_t *b) {
    uint64_t al, ah, bl, bh;
    memcpy(&al, a, 8); memcpy(&ah, a + 8, 8);
    memcpy(&bl, b, 8); memcpy(&bh, b + 8, 8);
    return ((al ^ bl) >> 15) == 0 && ah == bh;
}
/* whether the GPU's programs make the batch as the fast path does (its constants as the batch left them) */
static inline int nv_ok(const NatU *u) {
    if (u->kind == NV_OUTLINE)
        return (u->fog & 0xFu) != 0xFu;
    if (u->kind == NV_STAGEF)   /* (the fog's clamp within 0..255 and finite: no ADC bit, the byte the GPU's floor makes) */
        return u->l[0][1] >= 0.0f && u->l[0][0] <= 255.0f && u->l[0][1] <= 255.0f && u->l[0][2] == u->l[0][2] && u->l[0][3] == u->l[0][3] &&
               u->l[0][2] > -1e30f && u->l[0][2] < 1e30f && u->l[0][3] > -1e30f && u->l[0][3] < 1e30f;
    return 1;
}
#define native_vertex nv_vertex
#ifdef IW_PC_DEBUG
/* IW_NATIVE_CHECK=1 (PC): each fast-path batch of a native kind made again from its raw vertices and constants and
   compared with what the fast path wrote */
static void native_check(int kind, const NatU *u, const uint8_t *raw, uint32_t n, const uint8_t *out, uint32_t flags) {
    static uint64_t nb, nv, bad[4], nlog;
    for (uint32_t v = 0; v < n; v++) {
        float q[12];
        memcpy(q, raw + 16u * (1 + 3 * v), 48);
        uint32_t a[9], b[9];
        native_vertex(u, q, a);
        hv_vertex(out, flags, v, b);
        int which = -1;
        for (int i = 0; i < 7 && which < 0; i++) {
            float x, y;
            memcpy(&x, &a[i], 4); memcpy(&y, &b[i], 4);
            float d = x - y, m = (x < 0 ? -x : x) + (y < 0 ? -y : y);
            if (d < 0) d = -d;
            if (d > 1e-4f * m + 1e-6f) which = i < 4 ? 0 : 1;
        }
        if (which < 0 && a[7] != b[7]) which = 2;
        if (which < 0 && (a[8] & 0x1FF) != (b[8] & 0x1FF)) which = 3;
        if (which >= 0) {
            bad[which]++;
            if (nlog++ < 30) {
                float fa[7], fb[7];
                memcpy(fa, a, 28); memcpy(fb, b, 28);
                rt_log("native check: kind %u vertex %u of %u (%s): native %g %g %g %g / %g %g %g %08x %03x; fast path %g %g %g %g / %g %g %g %08x %03x",
                       u->kind, v, n, which == 0 ? "position" : which == 1 ? "s t q" : which == 2 ? "colour" : "fog", fa[0], fa[1], fa[2], fa[3],
                       fa[4], fa[5], fa[6], a[7], a[8] & 0x1FF, fb[0], fb[1], fb[2], fb[3], fb[4], fb[5], fb[6], b[7], b[8] & 0x1FF);
            }
        }
    }
    nv += n;
    static uint64_t bk[NV_KINDS];
    bk[kind % NV_KINDS]++;
    if ((++nb & 0x3FFF) == 0)
        rt_log("native check: %llu batches (by kind %llu %llu %llu %llu %llu %llu %llu %llu), %llu vertices; different: position %llu, s t q %llu, colour %llu, fog %llu", (unsigned long long)nb,
               (unsigned long long)bk[1], (unsigned long long)bk[2], (unsigned long long)bk[3], (unsigned long long)bk[4], (unsigned long long)bk[5], (unsigned long long)bk[6], (unsigned long long)bk[7], (unsigned long long)bk[8],
               (unsigned long long)nv, (unsigned long long)bad[0], (unsigned long long)bad[1], (unsigned long long)bad[2], (unsigned long long)bad[3]);
}
static int native_check_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("IW_NATIVE_CHECK") && atoi(getenv("IW_NATIVE_CHECK"));
    return on;
}
#endif
/* IW_NATIVE=1: the native kinds' batches as native blocks (hv_block.h) instead of the fast path's vertices: the
   checks, the registers and the stores after the vertices as the fast path makes them (the program's vd_ / vk_), the
   vertices left to the GPU; the batches of one mesh (one program, the same constants, tags but for the vertex count,
   nothing between them in the GS stream) in one block, at most NV_MAXV vertices. IW_AB=native: not by turns.
   A character's mesh is drawn by four of these programs a picture (its cel shading, colour, outline and shadow), each
   pass the same strips from the same place: a strip whose vertices went to the GS thread earlier in the picture is
   sent as a reference to them (nv_strip_ref; IW_NATIVE_DEDUP=0: not). */
#define NV_MAXV 480u
#define NV_MAXS 160u
#define NV_ROOM (48u + NV_HEAD + NV_MAXV * 48u + NV_MAXS * 4u + 16u + KICK_INLINE_MAX)
static struct {
    uint8_t *d;                 /* the open block (its header, constants and strip table written at the close) */
    const VuNativeProg *np;     /* (the program's first batch in it: its later ones may be another entry, the same program) */
    uint32_t n, ni, ns, flags, tail_len;
    uint32_t direct;            /* NV_DIRECT: the strips' vertices into the raw ring (st: count | q 1 << 15, stx: where) */
    uint32_t took;              /* (build 210) the raw ring's vertices this block took */
    uint8_t tag[16];            /* the first batch's GIF tag */
    NvHead u;
    uint32_t st[NV_MAXS];       /* the strips (hv_block.h: count | reference << 16) */
    uint32_t stx[NV_MAXS];
    uint8_t tail[KICK_INLINE_MAX];   /* the last batch's tail packet (none: its tag had EOP) */
} s_nv;
/* the strips sent this picture by where their vertices were (the game's memory or its mirror only: the queues' are
   used again), their ids (both threads number the strips sent in full the same way, from 0 at each picture) */
#define NV_IDTAB 4096u
static void nv_lean_reset(void);
static struct { const uint8_t *p; uint32_t n, gen, id, rec; } s_nvid[NV_IDTAB];   /* (id: bit 31 the raw ring's index below it;
                                                                                      rec, build 211: its place in s_lr, ~0 none) */
/* (build 211, NativeLean's record of its runs, lr_after) what nv_strip_dir did with the strip it was given: its s_nvid entry's place (g_nv_slot) when
   it is there now (g_nv_remem), and that entry's place in the runs of lean strips recorded this picture (g_nv_rec) */
static uint32_t g_nv_rec = ~0u, g_nv_slot, g_nv_remem;
static uint32_t s_nv_gen = 1, s_nv_nextid;
static int s_nv_dedup = -1;
static unsigned sNvRefs, sNvRefVerts, sNvDirect, sNvDirVerts, sNvRawVerts;
extern int gpu_raw_ready(void);
extern int gpu_raw_room(uint32_t n);
extern uint8_t *gpu_raw_take(uint32_t n, uint32_t *idx);
extern uint32_t gpu_raw_head(void);
extern void gpu_raw_frame(void);
/* ---- (build 210) The still strips (IW_NV_STILL, gs_gles.c's still region): a native strip whose vertices lie in
   a reference of the game's memory (gs.c sets g_nvs_*: the piece of the draw queue's entry being walked) whose
   sample came out the same the last two pictures, outside the pages the skinning writes (the stage's streams), is
   copied into the still region once and drawn from there after, found by where it lies, its count and its piece's
   sample: new bytes there (another stage read in, an object moved by its vertices) sample differently, and the strip
   is copied again (the old copy left till the region is emptied). The sample is still_fp's (gs.c's mirror): a 32-byte
   block every 256 bytes and the last 32; a change no sampled block sees would keep the old vertices, as the mirror's
   still references do. Emptied when full: no strip goes there, and none is drawn from there, till the GPU is done
   with every list before (nv_still_frame), then again from the start. ---- */
const uint8_t *g_nvs_base;    /* (gs.c, the draw thread: the piece being walked: its base, place and length; length 0: */
uint32_t g_nvs_off, g_nvs_len;   /* not a reference of the game's memory) */
int g_nvs_state;              /* (0 not asked yet, 1 still, 2 not) */
int g_nv_lastplaced;          /* (build 222: the last direct strip's vertices were in the arena or the still region already:
                                 not read, but for its first and last s t q: gs_core.c's run of strips reads only the next
                                 strip's head ahead, not a kilobyte of vertices) */
int g_nv_lastref;             /* (build 211: the last direct strip went as a reference to one sent before in the picture:
                                 gs_core.c's run of strips then does not read the next one's vertices ahead) */
static uint32_t s_nvs_fp;     /* (the piece's sample, once asked) */
#ifndef IW_RAM_SIZE
#define IW_RAM_SIZE 0x02000000u   /* (iwcpu.h's: main memory, 32 MB) */
#endif
#ifdef IW_PC_DEBUG
uint64_t g_v4q[8];
uint64_t g_lean_rej[8], g_nn_ref[2], g_lh_rej[8];   /* (PC: NativeLean's refusals by why; NativeNext's strips, sent as references or not) */
#endif
#define NVS_TAB 8192u
static struct { uint32_t off, n, fp, gen, idx, srec; } s_nvst[NVS_TAB];   /* (idx: bit 31 q 1 at all its vertices; srec,
                                                                             build 228: its place in s_sr, ~0 none) */
uint32_t g_nv_still_slot = ~0u;   /* (build 228, nv_strip_dir: the still region's entry of the strip just put, ~0 none) */
static uint32_t s_nvst_gen = 1;
static int s_nvst_on = -1, s_nvst_closing, s_nvst_full;
static uint32_t s_nvst_mark;
volatile uint32_t g_nvst_hits, g_nvst_hit_verts, g_nvst_puts, g_nvst_put_verts, g_nvst_empties;   /* (the report) */
extern uint32_t gpu_still_size(void);
extern uint8_t *gpu_still_take(uint32_t n, uint32_t *idx);
extern uint32_t gpu_still_used(void);
extern int gpu_raw_done(uint32_t mark);
extern void gpu_still_empty(void);
#define DST_N 2048u
static struct { uint32_t off, len, fp, n, gen, fp32, sc; } s_dst[DST_N];   /* (the pieces' samples, picture to picture; gen, build
    235: the picture it was last sampled in; fp32 / sc, build 236: its sparse sample, the sparse checks' count) */
#define SPARSE_AFTER 30u   /* (build 236: a piece or a picture the same this many samples in a row: then sampled sparsely,
                              a 32-byte block every 2 KB, and in full one time in sixteen) */
volatile uint32_t g_nvs_sparse;
uint32_t nv_pic_gen(void);
volatile uint32_t g_nvs_memo, g_nvs_sampled;   /* (the report: still pieces' samples taken again in a picture, not) */
static int s_fp_pf = -1;   /* (build 230: IW_FP_PF=0, the samples not asked for ahead) */
static uint32_t nvs_fp(const uint8_t *p, uint32_t n) {   /* (gs.c still_fp's) */
    uint32_t a = 2166136261u ^ n;
    /* (build 230: the samples asked for ahead, the first eight at once, then eight on: each sample was a miss the next
       one waited behind, the hash using it at once; r228j's 12 s profile mapped by line (228c's code rebuilt with -g,
       byte for byte the same, tools/prof/iwprof_lines.py): 4.2% of the draw thread's samples on the line calling this) */
    if (__builtin_expect(s_fp_pf < 0, 0))
        s_fp_pf = !(getenv("IW_FP_PF") && atoi(getenv("IW_FP_PF")) == 0);
    extern volatile uint32_t g_ab_mask3;
    const int pf = s_fp_pf && !(g_ab_mask3 & (1u << 23));   /* (IW_AB=fppf: not, by turns) */
    if (pf)
        for (uint32_t k = 0; k < 8u * 256u && k + 32 <= n; k += 256)
            __builtin_prefetch(p + k);
    for (uint32_t k = 0; k + 32 <= n; k += 256) {
        if (pf && k + 8u * 256u + 32u <= n)
            __builtin_prefetch(p + k + 8u * 256u);
        uint32_t w[8];
        memcpy(w, p + k, 32);
        a = (a ^ w[0] ^ (w[2] << 1) ^ w[4] ^ (w[6] << 3)) * 16777619u;
        a = (a ^ w[1] ^ (w[3] << 2) ^ w[5] ^ (w[7] << 5)) * 16777619u;
    }
    uint32_t w[8];
    memcpy(w, p + n - 32, 32);
    for (int j = 0; j < 8; j++) a = (a ^ w[j]) * 16777619u;
    return a;
}
/* (build 236) the sparse sample: a 32-byte block every 2 KB and the last 32 bytes. A piece the same for SPARSE_AFTER
   samples in a row (the stage's streams, a fight long) is sampled so three times in four of its pictures, in full
   the fourth... one in sixteen: what the game writes into a still piece (a stage read in in its place, new vertices)
   changes far more than one block in 64, and a change so sparse is seen at the next full sample, half a second on
   at most. r230e: nvs_fp 2.3% of the draw thread's samples, its loads' misses. IW_AB=sparse: in full, by turns */
static uint32_t nvs_fp_sparse(const uint8_t *p, uint32_t n) {
    uint32_t a = 0x811C9DC5u ^ (n * 31u);
    for (uint32_t k = 0; k + 32 <= n; k += 2048) {
        uint32_t w[8];
        memcpy(w, p + k, 32);
        a = (a ^ w[0] ^ (w[2] << 1) ^ w[4] ^ (w[6] << 3)) * 16777619u;
        a = (a ^ w[1] ^ (w[3] << 2) ^ w[5] ^ (w[7] << 5)) * 16777619u;
    }
    uint32_t w[8];
    memcpy(w, p + n - 32, 32);
    for (int j = 0; j < 8; j++) a = (a ^ w[j]) * 16777619u;
    return a;
}
static __attribute__((noinline)) int nvs_check(void) {   /* (the piece being walked: still?) */
    extern uint8_t g_skin_pages[];
    uint32_t off = g_nvs_off, len = g_nvs_len;
    if (len < 512u || off >= IW_RAM_SIZE || len > IW_RAM_SIZE - off)
        return 2;
    for (uint32_t pg = off >> 12; pg <= (off + len - 1) >> 12; pg++)
        if (g_skin_pages[pg]) return 2;
    uint32_t k = ((off >> 5) * 2654435761u ^ len) & (DST_N - 1);
    /* (build 235) a still piece walked again in the same picture (the fighters' passes, the stage's): its sample is
       the one taken at its first walk this picture (r230e: nvs_fp 2.3% of the draw thread's samples, its loads
       misses). Only for a piece already still: a buffer the game writes again between two kicks of one picture is
       sampled each time. IW_AB=picmemo: not, by turns */
    extern volatile uint32_t g_ab_mask3;
    if (s_dst[k].off == off && s_dst[k].len == len && s_dst[k].gen == s_nv_gen && s_dst[k].n >= 2 && !(g_ab_mask3 & (1u << 24))) {
        s_nvs_fp = s_dst[k].fp;
        g_nvs_memo++;
        return 1;
    }
    if (s_dst[k].off == off && s_dst[k].len == len && s_dst[k].n >= SPARSE_AFTER && (++s_dst[k].sc & 15u) &&
        !(g_ab_mask3 & (1u << 25))) {
        if (nvs_fp_sparse(g_nvs_base + off, len) == s_dst[k].fp32) {
            s_nvs_fp = s_dst[k].fp;
            s_dst[k].gen = s_nv_gen;
            g_nvs_sparse++;
            return 1;
        }
        /* (changed: sampled in full below) */
    }
    g_nvs_sampled++;
    uint32_t fp = nvs_fp(g_nvs_base + off, len);
    s_nvs_fp = fp;
    s_dst[k].gen = s_nv_gen;
    if (s_dst[k].off == off && s_dst[k].len == len && s_dst[k].fp == fp) {
        if (s_dst[k].n < 255) s_dst[k].n++;
        if (s_dst[k].n == SPARSE_AFTER) s_dst[k].fp32 = nvs_fp_sparse(g_nvs_base + off, len);
        return s_dst[k].n >= 2 ? 1 : 2;
    }
    s_dst[k].off = off; s_dst[k].len = len; s_dst[k].fp = fp; s_dst[k].n = 0;
    return 2;
}
static inline int nvs_on(void) {
    if (__builtin_expect(s_nvst_on < 0, 0)) {
        if (!gpu_still_size())
            return 0;   /* (not yet, or none) */
        s_nvst_on = 1;
        rt_log("VU1: native strips that do not change copied once into the still region (%u K vertices), drawn from there after (IW_NV_STILL=0: copied every picture)",
               gpu_still_size() >> 10);
    }
    extern volatile uint32_t g_ab_mask3;
    return s_nvst_on > 0 && !s_nvst_closing && !(g_ab_mask3 & 32u);   /* (IW_AB=nvstill: not by turns) */
}
/* (nv_strip_dir) the strip's place in the still region: 1 found (*idx, *q1), 0 not there but it may go there now
   (*slot), -1 neither */
static __attribute__((noinline)) int nvs_find_(const uint8_t *raw, uint32_t n, uint32_t *idx, uint32_t *q1, uint32_t *slot) {
    if (!nvs_on())
        return -1;
    if (!g_nvs_state)
        g_nvs_state = nvs_check();
    if (g_nvs_state != 1)
        return -1;
    uint32_t off = (uint32_t)(raw - g_nvs_base);
    if (raw < g_nvs_base + g_nvs_off || off + 48u * n > g_nvs_off + g_nvs_len)
        return -1;
    uint32_t h = ((off >> 4) * 2654435761u) >> 19;   /* (13 bits) */
    for (uint32_t k = 0; k < 8; k++) {
        uint32_t i = (h + k) & (NVS_TAB - 1);
        if (s_nvst[i].gen != s_nvst_gen) {
            *slot = i;
            return 0;
        }
        if (s_nvst[i].off == off && s_nvst[i].n == n && s_nvst[i].fp == s_nvs_fp) {
            *idx = s_nvst[i].idx & 0x7FFFFFFFu;
            *q1 = s_nvst[i].idx >> 31;
            *slot = i;   /* (build 228: the strip's entry, for its record across pictures) */
            return 1;
        }
    }
    *slot = (h + (g_nvst_puts & 7u)) & (NVS_TAB - 1);   /* (all eight taken: one of them given up) */
    return 0;
}
static inline int nvs_find(const uint8_t *raw, uint32_t n, uint32_t *idx, uint32_t *q1, uint32_t *slot) {
    if (!g_nvs_len || g_nvs_state == 2)   /* (the characters' strips: their pieces found not still at their first strip) */
        return -1;
    return nvs_find_(raw, n, idx, q1, slot);
}
/* (nv_frame_reset, the picture's end) the region emptied once the GPU is done with what may draw from it */
static void nv_still_frame(void) {
    if (s_nvst_on <= 0)
        return;
    if (s_nvst_closing) {
        if (gpu_raw_done(s_nvst_mark)) {
            gpu_still_empty();
            s_nvst_gen++;
            s_nvst_closing = 0;
            s_nvst_full = 0;
            g_nvst_empties++;
        }
    } else if (s_nvst_full) {
        s_nvst_mark = gpu_raw_head();
        s_nvst_closing = 1;
    }
}
static void ska_frame(void);
uint32_t nv_pic_gen(void) { return s_nv_gen; }   /* (gs.c's upload tokens: the picture being walked) */
void nv_frame_reset(void) {   /* (gs.c: each picture's end, before its G_FRAME) */
    ska_frame();
    s_nv_gen++;
    s_nv_nextid = 0;
    nv_still_frame();
    gpu_raw_frame();
}
/* ---- (build 218) The skinned strips' arena (gs_gles.c gpu_ska_*; IW_NV_SKA=0: none). A character's strip lies in the
   pages the skinning writes, and the draw thread copied it into the raw ring every picture (r218chr, the ARM model:
   that copy, with the misses of reading the vertices, a fifth of the draw thread's time in the characters' strips).
   Now the first time the draw thread meets such a strip it gives it a place in the arena (the same in each of its
   four copies: the strip's vertices as they are, its s t q there for good), and notes for each vertex's position
   quadword, page by page (g_ska_tab: per 4 KB page of main memory, per quadword, the vertex's place), so that the
   skinning, which writes each vertex's position and normal to that quadword, writes them into the step's copy too
   (hle_skin.c; the step's number mod 4, the copy the GPU was done with). The draw thread then sends the strip by
   reference into the copy of the step whose fence (Q_SKINWAIT) it last passed: when the strip was placed two steps
   before or more (the skinning of that step began after the place was noted) and its pages were written by that
   step's skinning (g_ska_vst: per copy, per vertex, the step that wrote it; its first, middle and last vertices
   looked at). Otherwise as before. IW_SKA_CHECK=1 (PC): each reference's vertices compared with the
   guest's. ---- */
#define SKA_HT 8192u
uint32_t *volatile g_ska_tab[IW_RAM_SIZE >> 12];
uint32_t *volatile g_ska_vst[4];   /* (hle_skin.c: per copy, per vertex of the arena, the step whose skinning last wrote it there) */
static struct { uint32_t off, n, base, regp; uint8_t q1, used; uint32_t st0[4], st1[4]; } s_ska[SKA_HT];   /* (st0 / st1: the
    first and last vertices' s t q as placed: a strip whose model was read in again elsewhere placed again) */
static uint32_t s_ska_next, s_ska_cap;
static int s_ska_on = -1, s_ska_chk, s_ska_sim;
volatile uint32_t g_ska_p;                       /* (the draw thread) the skinning step of the fence it last passed; 0: none */
volatile uint32_t g_ska_busy[4], g_ska_draw_c = ~0u;   /* (hle_skin.c's test of a copy: the raw ring's head at the end of the
                                                     last picture that drew from it; the copy the draw thread's picture draws from) */
volatile uint32_t g_ska_refs, g_ska_ref_verts, g_ska_placed, g_ska_placed_verts, g_ska_stale, g_ska_moved;   /* (the report) */
volatile uint32_t g_ska_stale_mid;   /* (build 228: the first, middle and last written, another vertex not) */
static int s_ska_all = -1;   /* (build 228) IW_SKA_ALL=0: only the first, middle and last vertices' stamps looked at, as before */
static inline int ska_all_on(void) {
    if (__builtin_expect(s_ska_all < 0, 0)) {
        s_ska_all = !(getenv("IW_SKA_ALL") && atoi(getenv("IW_SKA_ALL")) == 0);
        rt_log("VU1: a strip from the skinned strips' arena only when the step's skinning wrote %s", s_ska_all ? "every vertex of it (IW_SKA_ALL=0: its first, middle and last)" :
               "its first, middle and last vertices (IW_SKA_ALL=0)");
    }
    return s_ska_all;
}
extern uint8_t g_skin_pages[];
static inline uint32_t ska_hash(uint32_t off) { return (off >> 4) * 2654435761u >> 19; }
/* (hle_skin.c's fence, through gs.c) the skinning step whose vertices the draw thread's strips from here on are */
void GsVu1_SkaFence(uint32_t p) {
    if (p != g_ska_p) {
        g_ska_p = p;
        __atomic_store_n(&g_ska_draw_c, p ? (p & 3u) : ~0u, __ATOMIC_RELEASE);
    }
}
/* (the arena full: build 218's r-PC test filled 16 K in a fight, new pieces of the models met as it went) the places
   forgotten, every page's quadwords none, and no place handed out again till the GPU is done with every picture that
   may draw from the old ones (the raw ring's head at this picture's end) */
static uint32_t s_ska_hold, s_ska_hold_mark;
volatile uint32_t g_ska_resets;
static void ska_forget(void) {
    for (uint32_t i = 0; i < (IW_RAM_SIZE >> 12); i++) {
        uint32_t *t = g_ska_tab[i];
        if (t)
            for (uint32_t k = 0; k < 256; k++)
                __atomic_store_n(&t[k], ~0u, __ATOMIC_RELAXED);
    }
    memset(s_ska, 0, sizeof s_ska);
    s_ska_next = 0;
    s_ska_hold = 1;
    g_ska_resets++;
}
/* (the draw thread, a picture's end) the copy its picture drew from: busy till the GPU is past this picture */
extern uint32_t gpu_raw_head(void);
static void ska_frame(void) {
    if (s_ska_hold == 1) {
        s_ska_hold_mark = gpu_raw_head();
        s_ska_hold = 2;
    }
    uint32_t c = g_ska_draw_c;
    if (c < 4u) {
        __atomic_store_n(&g_ska_busy[c], gpu_raw_head(), __ATOMIC_RELEASE);
    }
}
/* (the decimation's end) the arena's places forgotten: the next fight's models are elsewhere */
void GsVu1_SkaReset(void) {
    for (uint32_t i = 0; i < (IW_RAM_SIZE >> 12); i++) {
        uint32_t *t = g_ska_tab[i];
        if (t) {
            g_ska_tab[i] = NULL;
            free(t);
        }
    }
    memset(s_ska, 0, sizeof s_ska);
    s_ska_next = 0;
    s_ska_hold = 1;   /* (the GPU may still draw from the last fight's places) */
    g_ska_p = 0;
    g_ska_draw_c = ~0u;
}
/* the strip's reference into the arena (1: *idx, *q1), or 0; a strip of the skinning's pages not yet placed is placed */
extern uint32_t gpu_ska_cap(void);
extern uint8_t *gpu_ska_at(uint32_t c, uint32_t i);
extern uint32_t gpu_ska_index(uint32_t c, uint32_t i);
int gs_ram_offset(const void *p, uint32_t n, uint32_t *off);
extern int gpu_raw_done(uint32_t mark);
static int ska_strip(const uint8_t *raw, uint32_t n, uint32_t *idx, uint32_t *q1) {
    extern uint8_t *g_ram;
    if (__builtin_expect(s_ska_on < 0, 0)) {
        if (!gpu_ska_cap())
            return 0;   /* (not yet, or none) */
        const char *e = getenv("IW_NV_SKA");
        s_ska_on = !(e && atoi(e) == 0);
        s_ska_cap = gpu_ska_cap();
        for (uint32_t c = 0; c < 4 && s_ska_on; c++) {
            uint32_t *v = (uint32_t *)calloc(s_ska_cap, sizeof(uint32_t));
            if (!v)
                s_ska_on = 0;
            __atomic_store_n(&g_ska_vst[c], v, __ATOMIC_RELEASE);
        }
#ifndef PLATFORM_VITA
        s_ska_chk = getenv("IW_SKA_CHECK") && atoi(getenv("IW_SKA_CHECK"));
#endif
        rt_log("VU1: the characters' strips %s", s_ska_on ? "drawn from the skinned strips' arena, written by the skinning (IW_NV_SKA=0: copied each picture)" :
               "copied into the raw ring each picture (IW_NV_SKA=0)");
    }
    uint32_t off = ~0u, p = g_ska_p;
    {   /* (the game's memory, or the decimation's mirror of it, where the last picture's rest is read from) */
        if (!gs_ram_offset(raw, 48u * n, &off))
            return 0;
    }
#ifdef IW_DQPLAY_BUILD
    {   /* IW_SKA_SIM=lo:hi (hex; the ARM model's replay, which has no skinning): the strips there taken as the skinning's,
           placed the first time and drawn from the arena after, its contents left as placed: the draw thread's side */
        static int sim = -1;
        static uint32_t lo, hi;
        if (sim < 0) s_ska_sim = sim = getenv("IW_SKA_SIM") && sscanf(getenv("IW_SKA_SIM"), "%x:%x", &lo, &hi) == 2;
        if (sim > 0) {
            if (!s_ska_on || off < lo || off >= hi)
                return 0;
            g_ska_p = p = 1000;
        }
        else if (!s_ska_on || !p || off >= IW_RAM_SIZE || n > IW_RAM_SIZE - off || !g_skin_pages[off >> 12])
            return 0;
    }
#else
    if (!s_ska_on || !p || off >= IW_RAM_SIZE || n > IW_RAM_SIZE - off || !g_skin_pages[off >> 12])
        return 0;
#endif
    {
        extern volatile uint32_t g_ab_mask3;
        if (g_ab_mask3 & 4096u)   /* (IW_AB=ska: copied by turns) */
            return 0;
    }
    uint32_t h = ska_hash(off);
    for (uint32_t k = 0; k < 16; k++) {
        uint32_t i = (h + k) & (SKA_HT - 1u);
        if (s_ska[i].used && s_ska[i].off == off) {
            if (s_ska[i].n != n || !eq16(s_ska[i].st0, raw + 32) || !eq16(s_ska[i].st1, raw + 48u * (n - 1u) + 32u)) {
                s_ska[i].used = 0;   /* (another strip there now, or the model read in again: placed anew below) */
                g_ska_moved++;
                k--;
                continue;
            }
            /* (its first, middle and last vertices written into this copy by this step's skinning: a strip of a model the
               skinning did not write this step, or whose places another strip's took, copied as before) */
            const uint32_t *vs = g_ska_vst[p & 3u], b = s_ska[i].base;
            if (((int32_t)(p - s_ska[i].regp) < 2 || vs[b] != p || vs[b + n / 2u] != p || vs[b + n - 1u] != p) && !s_ska_sim) {
                g_ska_stale++;
                return 0;
            }
            if (ska_all_on() && !s_ska_sim) {   /* (build 228: every vertex, not three: r227c's fighters' glitches, a strip of which
                                                   the skinning wrote the three looked at and not all the rest) */
                uint32_t bad = 0;
                for (uint32_t k = 1; k + 1 < n; k++)
                    bad |= vs[b + k] ^ p;
                if (bad) {
                    g_ska_stale++;
                    g_ska_stale_mid++;
                    return 0;
                }
            }
            *idx = gpu_ska_index(p & 3u, s_ska[i].base);
            *q1 = s_ska[i].q1;
#ifndef PLATFORM_VITA
            if (s_ska_chk) {
                static unsigned nchk, nbad;
                nchk++;
                if (memcmp(gpu_ska_at(p & 3u, s_ska[i].base), raw, 48u * n)) {
                    nbad++;
                    if (nbad < 10 || nbad % 1000 == 0) {
                        const uint8_t *a = gpu_ska_at(p & 3u, s_ska[i].base);
                        uint32_t v = 0, q = 0, nv = 0;
                        for (uint32_t k = 0; k < 3u * n; k++)
                            if (memcmp(a + 16u * k, raw + 16u * k, 16)) { if (!nv++) { v = k / 3u; q = k % 3u; } }
                        uint32_t pa = off + 48u * v, *t = g_ska_tab[pa >> 12];
                        float g[4], r[4];
                        memcpy(g, raw + 48u * v + 16u * q, 16);
                        memcpy(r, a + 48u * v + 16u * q, 16);
                        rt_log("ska check: %08x (%u vertices, step %u, placed at %u): differs from the guest's (%u of %u checks)", off, n, p, s_ska[i].regp, nbad, nchk);
                        {   /* (build 228: the rest on lines of their own; the stamps of every vertex of the strip) */
                            uint32_t tw = t ? t[(pa & 4095u) >> 4] : 0xdeadu, st = g_ska_vst[p & 3u][s_ska[i].base + v];
                            rt_log("ska check:   %u quadwords differ, the first vertex %u quadword %u (table %08x, wanted %08x; its stamp %u)", nv, v, q, tw,
                                   s_ska[i].base + v, st);
                            rt_log("ska check:   guest %g %g %g %g, arena %g %g %g %g", (double)g[0], (double)g[1], (double)g[2], (double)g[3],
                                   (double)r[0], (double)r[1], (double)r[2], (double)r[3]);
                            char sb[600];
                            int so = snprintf(sb, sizeof sb, "ska check:   stamps (step %u):", p);
                            for (uint32_t k = 0; k < n && so < (int)sizeof sb - 24; k++) {
                                int dk = memcmp(a + 48u * k, raw + 48u * k, 48) != 0;
                                so += snprintf(sb + so, sizeof sb - (size_t)so, " %u%s", g_ska_vst[p & 3u][s_ska[i].base + k], dk ? "*" : "");
                            }
                            rt_log("%s", sb);
                        }
                    }
                }
                if (nchk % 20000 == 0)
                    rt_log("ska check: %u references, %u differed", nchk, nbad);
            }
#endif
            g_ska_refs++;
            g_ska_ref_verts += n;
            return 1;
        }
        if (!s_ska[i].used) {   /* (placed now: the four copies as the vertices are, each vertex's position quadword noted) */
            if (s_ska_hold) {
                if (s_ska_hold == 2 && gpu_raw_done(s_ska_hold_mark))
                    s_ska_hold = 0;
                else
                    return 0;
            }
            if (s_ska_next + n > s_ska_cap) {
                ska_forget();
                return 0;
            }
            uint32_t base = s_ska_next, bad = 0;
            for (uint32_t c = 0; c < 4; c++)
                memcpy(gpu_ska_at(c, base), raw, 48u * n);
            for (uint32_t v = 0; v < n; v++) {
                uint32_t q;
                memcpy(&q, raw + 48u * v + 40u, 4);
                bad |= (q != 0x3f800000u) & ((q & 0x7fffffffu) != 0u);
                uint32_t a = off + 48u * v, pg = a >> 12;
                uint32_t *t = g_ska_tab[pg];
                if (!t) {
                    t = (uint32_t *)malloc(256 * sizeof(uint32_t));
                    if (!t)
                        return 0;
                    memset(t, 0xFF, 256 * sizeof(uint32_t));
                    __atomic_store_n(&g_ska_tab[pg], t, __ATOMIC_RELEASE);
                }
                __atomic_store_n(&t[(a & 4095u) >> 4], base + v, __ATOMIC_RELEASE);
            }
            s_ska_next += n;
            s_ska[i].n = n;
            s_ska[i].base = base;
            s_ska[i].regp = p;
            s_ska[i].q1 = !bad;
            s_ska[i].off = off;
            memcpy(s_ska[i].st0, raw + 32, 16);
            memcpy(s_ska[i].st1, raw + 48u * (n - 1u) + 32u, 16);
            s_ska[i].used = 1;
            g_ska_placed++;
            g_ska_placed_verts += n;
            return 0;   /* (this picture: copied as before) */
        }
    }
    return 0;
}
/* (a direct block) the strip's place in the raw ring: where it went earlier in the picture, or copied there now */
extern int gs_src_stable(const void *p, uint32_t bytes);
static inline void nv_strip_dir(const uint8_t *raw, uint32_t n) {
    uint32_t h = (uint32_t)(((uintptr_t)raw >> 4) * 2654435761u) >> 20, slot = ~0u;
    if (s_nv_dedup)
        for (uint32_t k = 0; k < 8; k++) {
            uint32_t i = (h + k) & (NV_IDTAB - 1);
            if (s_nvid[i].gen != s_nv_gen) {
                slot = i;
                break;
            }
            if (s_nvid[i].p == raw && s_nvid[i].n == n) {
                if (s_nvid[i].id >> 31) {
                    g_nv_lastref = 1;
                    g_nv_rec = s_nvid[i].rec;
                    g_nv_slot = i;
                    g_nv_remem = 1;
                    sNvRefs++;
                    sNvRefVerts += n;
                    s_nv.st[s_nv.ns] = s_nvid[i].id >> 30 & 1 ? n | 0x8000u : n;
                    s_nv.stx[s_nv.ns++] = s_nvid[i].id & 0x3FFFFFFFu;
                    s_nv.n += n;
                    return;
                }
                slot = i;   /* (sent in full to the GS thread before: here now instead) */
                break;
            }
        }
    g_nv_lastref = 0;
    g_nv_rec = ~0u;
    g_nv_remem = 0;
    uint32_t idx, q1, sslot = ~0u;
    uint8_t *d = NULL;
    g_nv_lastplaced = 1;
    g_nv_still_slot = ~0u;
    if (ska_strip(raw, n, &idx, &q1))   /* (build 218: a character's strip, from the skinned strips' arena) */
        goto have;
    int sf = nvs_find(raw, n, &idx, &q1, &sslot);
    if (sf == 1) {   /* (in the still region already) */
        g_nvst_hits++;
        g_nvst_hit_verts += n;
        g_nv_still_slot = sslot;
        goto have;
    }
    g_nv_lastplaced = 0;
    if (sf == 0) {
        d = gpu_still_take(n, &idx);
        if (!d) {
            s_nvst_full = 1;   /* (emptied once the GPU is done with it: nv_still_frame) */
            sslot = ~0u;
        }
    }
    if (!d) {
        d = gpu_raw_take(n, &idx);
        s_nv.took += n;
        sNvRawVerts += n;   /* (build 227: the report's "copied into the raw ring", truly; still / arena hits apart) */
    }
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    static int fused = -1;   /* (IW_NV_FUSED=0: the plain copy and test below, for the ARM model's comparison) */
    if (__builtin_expect(fused < 0, 0))
        fused = !(getenv("IW_NV_FUSED") && atoi(getenv("IW_NV_FUSED")) == 0);
    if (fused) {   /* (the copy and the q 1 test in one pass, NEON throughout: the Vita's ring is uncached, its stores go through
           the write buffer a quadword at a time; the test's lanes ANDed in NEON, one move to the core at the end) */
        const uint32x4_t one = vdupq_n_u32(0x3f800000u), abs = vdupq_n_u32(0x7fffffffu), zero = vdupq_n_u32(0);
        uint32x4_t good = vdupq_n_u32(~0u);
        const uint32_t *sp = (const uint32_t *)(const void *)raw;
        uint32_t *dp = (uint32_t *)(void *)d;
        for (uint32_t k = 0; k < n; k++, sp += 12, dp += 12) {
            uint32x4_t a0 = vld1q_u32(sp), a1 = vld1q_u32(sp + 4), a2 = vld1q_u32(sp + 8);
            vst1q_u32(dp, a0);
            vst1q_u32(dp + 4, a1);
            vst1q_u32(dp + 8, a2);
            good = vandq_u32(good, vorrq_u32(vceqq_u32(a2, one), vceqq_u32(vandq_u32(a2, abs), zero)));
        }
        q1 = vgetq_lane_u32(good, 2) != 0;
    } else
#endif
    {
    uint32_t bad = 0;
    for (uint32_t k = 0; k < n; k++) {   /* (q 1 everywhere, exactly: the game's data has 1.0; 0 is made 1) */
        uint32_t q;
        memcpy(&q, raw + 48u * k + 40u, 4);
        bad |= (q != 0x3f800000u) & ((q & 0x7fffffffu) != 0u);
    }
    memcpy(d, raw, 48u * n);
    q1 = !bad;
    }
    if (sslot != ~0u) {   /* (copied into the still region: found there from the next picture on) */
        s_nvst[sslot].off = (uint32_t)(raw - g_nvs_base);
        s_nvst[sslot].n = n;
        s_nvst[sslot].fp = s_nvs_fp;
        s_nvst[sslot].gen = s_nvst_gen;
        s_nvst[sslot].idx = idx | q1 << 31;
        s_nvst[sslot].srec = ~0u;
        g_nv_still_slot = sslot;
        g_nvst_puts++;
        g_nvst_put_verts += n;
    }
have:
    if (slot != ~0u) {
        if (gs_src_stable(raw, 48u * n)) {
            s_nvid[slot].gen = s_nv_gen;
            s_nvid[slot].p = raw;
            s_nvid[slot].n = n;
            s_nvid[slot].id = 0x80000000u | q1 << 30 | idx;
            s_nvid[slot].rec = ~0u;
            g_nv_slot = slot;
            g_nv_remem = 1;
        }
    }
    sNvDirect++;
    sNvDirVerts += n;
    s_nv.st[s_nv.ns] = q1 ? n | 0x8000u : n;
    s_nv.stx[s_nv.ns++] = idx;
    s_nv.n += n;
}
/* the strip's reference (an earlier strip's id) when its vertices went out already this picture, else NV_INLINE
   (an id given to it, remembered if it can be) */
extern int gs_src_stable(const void *p, uint32_t bytes);
static inline uint32_t nv_strip_ref(const uint8_t *raw, uint32_t n) {
    uint32_t id = s_nv_nextid;
    if (s_nv_dedup && id < NV_IDS) {
        uint32_t h = (uint32_t)(((uintptr_t)raw >> 4) * 2654435761u) >> 20;   /* (12 bits) */
        for (uint32_t k = 0; k < 8; k++) {
            uint32_t i = (h + k) & (NV_IDTAB - 1);
            if (s_nvid[i].gen != s_nv_gen) {
                if (gs_src_stable(raw, 48u * n)) {
                    s_nvid[i].gen = s_nv_gen;
                    s_nvid[i].p = raw;
                    s_nvid[i].n = n;
                    s_nvid[i].id = id;
                    s_nvid[i].rec = ~0u;
                }
                break;
            }
            if (s_nvid[i].p == raw && s_nvid[i].n == n) {
                if (s_nvid[i].id >> 31)
                    break;   /* (in the raw ring: not for a block of the GS thread's ids) */
                sNvRefs++;
                sNvRefVerts += n;
                return s_nvid[i].id;
            }
        }
    }
    s_nv_nextid = id + 1;
    return NV_INLINE;
}
/* a strip into the open block: its vertices, or the reference to them */
static inline void nv_strip_put(const uint8_t *raw, uint32_t n) {
    g_nv_still_slot = ~0u;
    if (s_nv.direct) {
        nv_strip_dir(raw, n);
        return;
    }
    g_nv_lastref = 0;
    g_nv_lastplaced = 0;
    uint32_t ref = nv_strip_ref(raw, n);
    if (ref == NV_INLINE) {
        memcpy(s_nv.d + 48 + NV_HEAD + 48u * s_nv.ni, raw, 48u * n);
        s_nv.ni += n;
    }
    s_nv.st[s_nv.ns++] = n | ref << 16;
    s_nv.n += n;
}
static unsigned sNvBatches, sNvBlocks, sNvVerts, sNvPlain, sNvNoSrc, sNvRun;
static inline int lo_eop(const uint8_t *tag) { return (tag[1] >> 7) & 1; }
static int s_nv_on = -1;
int g_nv_want;   /* (gs_gles.c's report) */
static inline int nv_want(void) {
    if (__builtin_expect(s_nv_on < 0, 0)) {
        const char *e = getenv("IW_NATIVE");
        s_nv_on = e ? atoi(e) : 1;
        rt_log("VU1: the fight's five programs (the characters, their outlines and shadows, the stage) %s",
               s_nv_on ? "drawn by the GPU's own vertex programs (IW_NATIVE=0: through the fast path's vertices)" :
                         "drawn through the fast path's vertices (IW_NATIVE=0)");
        g_nv_want = s_nv_on;
    }
    extern volatile uint32_t g_ab_mask2;
    return s_nv_on && !(g_ab_mask2 & (1u << 31));
}
void nv_close(void) {
    g_hv_co_open = 0;
    g_nv_lastref = 0;
    g_nv_lastplaced = 0;
    uint8_t *d = s_nv.d;
    static const uint64_t magic[2] = {IW_HV_MAGIC_LO, IW_HV_MAGIC_HI};
    memcpy(d, magic, 16);
    memcpy(d + 16, s_nv.tag, 16);
    uint32_t sw = s_nv.direct ? 8u : 4u;
    uint32_t sb = (sw * s_nv.ns + 15u) & ~15u, vb = 48u * s_nv.ni;
    uint32_t data = NV_HEAD + vb + sb;
    uint32_t hdr[4] = {s_nv.n, data / 16, s_nv.flags | HV_NATIVE | (s_nv.direct ? NV_DIRECT : 0u), 1};
    memcpy(d + 32, hdr, 16);
    s_nv.u.ns = s_nv.ns;
    s_nv.u.n = s_nv.n;
    s_nv.u.ni = s_nv.ni;
    if (s_nv.direct && !s_nv.took) {   /* (build 210: every direct block takes a vertex of the ring, so that its pad is past the
                                           block before's: the still region's emptying waits on that) */
        uint32_t di;
        gpu_raw_take(1, &di);
    }
    s_nv.u.pad = s_nv.direct ? gpu_raw_head() : 0u;
    memcpy(d + 48, &s_nv.u, NV_HEAD);
    uint8_t *st = d + 48 + NV_HEAD + vb;
    if (s_nv.direct) {
        uint32_t *o = (uint32_t *)st;
        for (uint32_t k = 0; k < s_nv.ns; k++) {
            o[2 * k] = s_nv.st[k];
            o[2 * k + 1] = s_nv.stx[k];
        }
    } else
        memcpy(st, s_nv.st, 4u * s_nv.ns);
    memset(st + sw * s_nv.ns, 0, sb - sw * s_nv.ns);
    if (s_nv.tail_len)
        memcpy(d + 48 + data, s_nv.tail, s_nv.tail_len);
    sNvBlocks++;
    gs_stage_commit_bytes(48 + data + s_nv.tail_len);
}
/* the batch's tag at VU address ka (n vertices): a PACKED tag with PRE, triangles or a strip; with EOP (no tail), or
   followed by a tail packet of NOP registers with EOP (its place in *tat, its length in *tlen) */
static int nv_tag_ok(uint32_t ka, uint32_t n, uint32_t *tat, uint32_t *tlen) {
    uint64_t lo;
    memcpy(&lo, &vu.mem[ka * 16], 8);
    if (!((lo >> 46) & 1) || ((lo >> 58) & 3) != 0 || ((lo >> 47) & 7) < 3 || ((lo >> 47) & 7) > 4 || (lo & 0x7FFF) != n)
        return 0;
    if ((lo >> 15) & 1) {
        *tat = 0;
        *tlen = 0;
        return 1;
    }
    return co_block_ok(ka, n, tat, tlen);
}
/* a batch of a native kind: -1 not taken (nothing changed: the fast path then), 0 the fast path would not take
   it either, 1 done */
int g_nv_inrun;   /* (GsVu1_StripNext: the batch is the next of a run of strips, nothing between it and the last one) */
static int nv_take(const VuNativeProg *np, int kind, uint32_t r, const uint8_t *src, uint32_t n, VuJob *jdp);
static int nv_call(const VuNativeProg *np, int kind, const uint8_t *src, uint32_t cnt, uint32_t n) {
    static VuJob jd;
    uint32_t top = vu.top & 0x3FF;
    NvHead u;
    g_draw_where = DRW_HFP;
    uint32_t r = src ? np->dfn(&jd, src, cnt) : np->kfn(&jd);
    g_draw_where = DRW_HFPPOST;
    if (r == 0 || r == 0xFFFFFFFFu) {
        g_draw_where = DRW_VU;
        return r == 0 || src ? 0 : -1;   /* (kfn's 0xFFFFFFFF: only the fast path's hfn may take it) */
    }
    uint32_t flags = hv_flags(r) & (HV_CULL | HV_STU);
    uint32_t ka = (top + np->hkick) & 0x3FF, tat = 0, tlen = 0;
    const uint8_t *raw = src ? src + 16 : &vu.mem[(top + 1) * 16];
    if (g_nv_inrun && g_hv_co_open == 2 && s_nv.np->hash == np->hash && s_nv.flags == flags && s_nv.n + n <= NV_MAXV && s_nv.ns < NV_MAXS &&
        nv_same_tag(&vu.mem[ka * 16], s_nv.tag) && (lo_eop(s_nv.tag) || co_block_ok(ka, n, &tat, &tlen))) {
        /* (the next strip of a run whose last went into the open block: its constants are that one's, nothing but
           the strip itself came between; its tag as the block's, its tail as the last one's) */
        nv_strip_put(raw, n);
        if (tlen)
            qcopy(s_nv.tail, &vu.mem[tat], tlen / 16);
        s_nv.tail_len = tlen;
        sStatKicks++;
        sKickInline++;
        sNvBatches++;
        sNvRun++;
        sNvVerts += n;
        sHfpCalls++;
        vu.pc = r & 0x7FF;
        g_draw_where = DRW_VU;
        return 1;
    }
    return nv_take(np, kind, r, src, n, &jd);
}
/* (nv_call, GsVu1_NativeNext) the batch whose vd_ / vk_ returned r: into a native block (the open one if it is its
   mesh's, else a new one), or a plain one of the fast path's vertices (jd's loop) when it is not such a strip */
static int nv_take(const VuNativeProg *np, int kind, uint32_t r, const uint8_t *src, uint32_t n, VuJob *jdp) {
    #define jd (*jdp)   /* (build 222: not copied: only the fallback's loop reads it; the copy was 13% of the draw thread's
                           library time in the ARM model, d221) */
    uint32_t top = vu.top & 0x3FF;
    NvHead u;
    uint32_t flags = hv_flags(r) & (HV_CULL | HV_STU);
    uint32_t ka = (top + np->hkick) & 0x3FF, tat = 0, tlen = 0;
    const uint8_t *raw = src ? src + 16 : &vu.mem[(top + 1) * 16];
    native_consts(kind, &u);
    if (!nv_tag_ok(ka, n, &tat, &tlen) || !nv_ok(&u)) {
#ifdef IW_PC_DEBUG
        {
            static int nl;
            uint64_t lo, hi;
            memcpy(&lo, &vu.mem[ka * 16], 8);
            memcpy(&hi, &vu.mem[ka * 16 + 8], 8);
            if (nl++ < 6)
                rt_log("native: kind %d, n %u: not a strip's tag: %016llx %016llx", kind, n, (unsigned long long)lo, (unsigned long long)hi);
        }
#endif
        /* (not a strip as the native blocks have them: its vertices as the fast path makes them, a block as hfp_call_x's) */
        uint32_t room = (n * 36 + 15) & ~15u, room4 = (n + 6) / 4 * 144;
        uint8_t *d = gs_stage_reserve(48 + (room > room4 ? room : room4) + KICK_INLINE_MAX);
        int aos = hv_aos_want();
        g_hv_aos = aos;
        jd.loop(&jd, d + 48);
        g_hv_aos = 0;
        uint32_t f = hv_flags(r);
        if (aos)
            f = hv_aos_fix(d + 48, n, f);
        uint32_t data = hv_bytes(n, f);
        static const uint64_t magic[2] = {IW_HV_MAGIC_LO, IW_HV_MAGIC_HI};
        memcpy(d, magic, 16);
        memcpy(d + 16, &vu.mem[ka * 16], 16);
        uint32_t hdr[4] = {n, data / 16, f, 1};
        memcpy(d + 32, hdr, 16);
        uint64_t lo;
        memcpy(&lo, &vu.mem[ka * 16], 8);
        if (!((lo >> 15) & 1)) {
            uint32_t nreg = (uint32_t)(lo >> 60) & 15;
            if (!nreg) nreg = 16;
            uint32_t extra = kick_inline(ka + 1 + n * nreg, d + 48 + data);
            if (extra)
                gs_stage_commit_bytes(48 + data + extra);
            else {
                gs_stage_commit_bytes(48 + data);
                GsVu1_Kick(ka + 1 + n * nreg);
            }
        } else
            gs_stage_commit_bytes(48 + data);
        sNvPlain++;
        sHfpCalls++;
        vu.pc = r & 0x7FF;
        g_draw_where = DRW_VU;
        return 1;
    }
    const uint8_t *tag = &vu.mem[ka * 16];
    if (g_hv_co_open == 2 && s_nv.np->hash == np->hash && s_nv.flags == flags && s_nv.n + n <= NV_MAXV && s_nv.ns < NV_MAXS &&
        nv_same_tag(tag, s_nv.tag) && nv_same_consts(&u, &s_nv.u)) {
        /* the same mesh's next strip: on in the open block */
        nv_strip_put(raw, n);
    } else {
        uint8_t *d = gs_stage_reserve(NV_ROOM);   /* (the block open before, if any, finished first) */
        s_nv.d = d;
        s_nv.np = np;
        nv_lean_reset();
        s_nv.n = s_nv.ni = s_nv.ns = 0;
        s_nv.took = 0;
        s_nv.flags = flags;
        memcpy(s_nv.tag, tag, 16);
        s_nv.u = u;
        if (s_nv_dedup < 0) {
            s_nv_dedup = !(getenv("IW_NATIVE_DEDUP") && atoi(getenv("IW_NATIVE_DEDUP")) == 0);
            rt_log("VU1: native strips drawn again in a picture %s", s_nv_dedup ? "sent as references to their vertices (IW_NATIVE_DEDUP=0: in full)" :
                   "sent in full (IW_NATIVE_DEDUP=0)");
        }
        /* (into the raw ring when there is one and the picture has room there for a whole block) */
        extern volatile uint32_t g_ab_mask3;
        s_nv.direct = gpu_raw_ready() && gpu_raw_room(NV_MAXV) && !(g_ab_mask3 & 1u);   /* (IW_AB=nvdir: not by turns) */
        nv_strip_put(raw, n);
        g_hv_co_open = 2;
    }
    if (tlen)
        qcopy(s_nv.tail, &vu.mem[tat], tlen / 16);
    s_nv.tail_len = tlen;
    sStatKicks++;
    sKickInline++;
    sNvBatches++;
    sNvVerts += n;
    sNvNoSrc += !src;
    sHfpCalls++;
    vu.pc = r & 0x7FF;
    g_draw_where = DRW_VU;
    return 1;
    #undef jd
}
static int hfp_call_x(const VuNativeProg *np, const uint8_t *src, uint32_t cnt) {
    g_draw_where = DRW_HFPSET;
#ifdef IW_PC_DEBUG
    int nk_pre = native_check_on() ? native_kind(np) : NK_NONE;
#endif
    uint32_t top = vu.top & 0x3FF, n;
    memcpy(&n, src ? src + 4 : &vu.mem[top * 16 + 4], 4);
    n &= 0xFFFF;
    if (n < 1 || n > 96)
        return 0;
    if (nv_want() && !gpu_arena_direct()) {
        /* (not from VU memory: some of the loops write there, the cel program's its ramp's coordinate) */
        int nk = native_kind(np);
        if (nk && src) {
            int x = nv_call(np, nk, src, cnt, n);
            if (x >= 0)
                return x;
        }
    }
    uint8_t *d;
    uint32_t r, flags, data;
    if (src && gpu_arena_direct())
        return 0;
    if (gpu_arena_direct()) {
        /* IW_HV_DIRECT: the vertices into a buffer the cache keeps, then into the GPU arena as its records; the GS
           thread gets their ADC bits and where they are */
        static uint8_t sc[(96 + 6) / 4 * 144] __attribute__((aligned(64)));
        g_draw_where = DRW_HFP;
        int aos = hv_aos_want();
        g_hv_aos = aos;
        r = np->hfn(sc);
        g_hv_aos = 0;
        g_draw_where = DRW_VU;
        if (!r)
            return 0;
        flags = hv_flags(r);
        if (aos)
            flags = hv_aos_fix(sc, n, flags);
        uint32_t base, end;
        void *dst = gpu_arena_take(n, &base, &end);
        if (dst) {
            d = gs_stage_reserve(48 + 32);
            uint8_t bits[16] = {0};
            if (flags & HV_SOA) {
                uint32_t soff = (flags >> 3) & 3u;
                for (uint32_t k = 0; k < n; k++) {
                    uint32_t slot = k + soff;
                    if (sc[144u * (slot >> 2) + 128u + 4u * (slot & 3u) + 1u])
                        bits[k >> 3] |= (uint8_t)(1u << (k & 7));
                }
                gpu_hv_from_soa(dst, sc, n, soff);
            } else {
                for (uint32_t k = 0; k < n; k++)
                    if (sc[36u * k + 33u])
                        bits[k >> 3] |= (uint8_t)(1u << (k & 7));
                memcpy(dst, sc, 36u * n);
            }
            uint32_t loc[4] = {base, end, 0, 0};
            memcpy(d + 48, bits, 16);
            memcpy(d + 64, loc, 16);
            flags = (flags & (HV_CULL | HV_STU)) | HV_ARENA;
            data = 32;
        } else {   /* (its frame has used half the arena: through the stream) */
            data = hv_bytes(n, flags);
            d = gs_stage_reserve(48 + data);
            memcpy(d + 48, sc, data);
        }
    } else {
        /* (room for either layout: hv_block.h) */
        uint32_t room = (n * 36 + 15) & ~15u, room4 = (n + 6) / 4 * 144;
        int aos = 0;
        int co = hv_co_want() && n + 4 <= CO_MAXV;   /* (strips run together: above) */
        int append = co && g_hv_co_open == 1 && s_co.np == np && s_co.n + 1 + n + 4 <= CO_MAXV;
        uint32_t pad = append ? (s_co.n & 1) : 0;
        uint8_t *out;
        if (append) {
            d = NULL;
            out = s_co.d + 48 + 36u * (s_co.n + pad);
        } else {
            d = gs_stage_reserve(co ? CO_ROOM : 48 + (room > room4 ? room : room4) + KICK_INLINE_MAX);
            out = d + 48;
        }
        g_draw_where = DRW_HFP;
        static int warm = -1;
        if (warm < 0)
            warm = getenv("IW_VU_WARM") ? atoi(getenv("IW_VU_WARM")) : 0;
        static unsigned wtick;
        if (src) {
            /* (vd_: the checks, the registers and the stores after the vertices, as vk_; then the vertices read from
               the unpack's data; build 197: vf_, the two in one, when there is one) */
            static VuJob jd;
            aos = hv_aos_want();
            if (np->ffn && vf_on()) {
                g_hv_aos = aos;
                r = np->ffn(src, cnt, out);
                g_hv_aos = 0;
                if (r == 0xFFFFFFFFu)
                    r = 0;
            } else {
                r = np->dfn(&jd, src, cnt);
                if (r == 0xFFFFFFFFu)
                    r = 0;
                if (r) {
                    g_hv_aos = aos;
                    jd.loop(&jd, out);
                    g_hv_aos = 0;
                }
            }
        } else if (warm > 0 && (++wtick % (unsigned)warm) == 0) {
            /* IW_VU_WARM=n (a test): one batch in n run twice from the same state, each timed: as it comes (its code
               and data as the caches have them) and again at once (both in the caches) */
            static uint8_t sregs[offsetof(VuState, mem)], smem[0x4000], stail[sizeof(VuState) - offsetof(VuState, top)];
            memcpy(sregs, &vu, sizeof sregs);
            memcpy(smem, vu.mem, sizeof smem);
            memcpy(stail, &vu.top, sizeof stail);
            uint64_t t0 = rt_now_us();
            r = np->hfn(d + 48);
            uint64_t t1 = rt_now_us();
            if (r) {
                memcpy(&vu, sregs, sizeof sregs);
                memcpy(vu.mem, smem, sizeof smem);
                memcpy(&vu.top, stail, sizeof stail);
                uint64_t t2 = rt_now_us();
                r = np->hfn(d + 48);
                uint64_t t3 = rt_now_us();
                sWarmCold += t1 - t0;
                sWarmWarm += t3 - t2;
                sWarmN++;
                sWarmVerts += n;
            }
        } else {
#ifdef IW_PC_DEBUG
            if (g_vu_poison < 0)
                g_vu_poison = getenv("IW_VU_POISON") ? atoi(getenv("IW_VU_POISON")) : 0;
            if (g_vu_poison > 0 && np->kfn)
                r = poison_run(np, out);
            else
#endif
            {
                aos = hv_aos_want();
#ifdef IW_PC_DEBUG
                static int achk = -1;
                if (achk < 0) achk = getenv("IW_HV_AOS_CHECK") != NULL;
                if (aos && achk) {   /* (PC: the batch run both ways from the same state, the vertices compared) */
                    static uint8_t sregs[offsetof(VuState, mem)], smem[0x4000], stail[sizeof(VuState) - offsetof(VuState, top)];
                    static uint8_t soa[(96 + 6) / 4 * 144 + 64];
                    static uint64_t nchk, nbad, nverts;
                    memcpy(sregs, &vu, sizeof sregs);
                    memcpy(smem, vu.mem, sizeof smem);
                    memcpy(stail, &vu.top, sizeof stail);
                    uint32_t r0 = np->hfn(soa);
                    memcpy(&vu, sregs, sizeof sregs);
                    memcpy(vu.mem, smem, sizeof smem);
                    memcpy(&vu.top, stail, sizeof stail);
                    g_hv_aos = 1;
                    r = np->hfn(d + 48);
                    g_hv_aos = 0;
                    if (r != r0) {
                        if (nbad++ < 20) rt_log("hv aos check: return %08x against %08x", r, r0);
                    } else if (r) {
                        uint32_t f0 = hv_flags(r0), f1 = hv_aos_fix(d + 48, n, hv_flags(r));
                        for (uint32_t v = 0; v < n; v++) {
                            uint32_t w0[9], w1[9];
                            hv_vertex(soa, f0, v, w0);
                            hv_vertex(d + 48, f1, v, w1);
                            if (memcmp(w0, w1, 36)) {
                                if (nbad++ < 20)
                                    rt_log("hv aos check: vertex %u of %u differs (flags %x): %08x %08x %08x %08x / %08x %08x %08x %08x", v, n, f0,
                                           w0[0], w0[1], w0[7], w0[8], w1[0], w1[1], w1[7], w1[8]);
                                break;
                            }
                        }
                        /* (the records are in place now: the flags fixed once more below must see them as such) */
                        r &= ~0x38000000u;
                        nverts += n;
                    }
                    if ((++nchk & 0xFFFF) == 0)
                        rt_log("hv aos check: %llu batches, %llu vertices, %llu differ", (unsigned long long)nchk, (unsigned long long)nverts,
                               (unsigned long long)nbad);
                } else
#endif
                {
                g_hv_aos = aos;
                r = np->hfn(out);
                g_hv_aos = 0;
                }
            }
        }
        g_draw_where = DRW_HFPPOST;
        if (!r) {
            g_draw_where = DRW_VU;
            return 0;   /* (the space reserved is not committed: the next reserve takes it again; an open block's
                           vertices are as they were, what the run wrote past them is written over) */
        }
        flags = hv_flags(r);
        if (aos)
            flags = hv_aos_fix(out, n, flags);
        data = hv_bytes(n, flags);
#ifdef IW_PC_DEBUG
        if (g_vu_poison > 0)
            poison_scan_hv(out, n, flags, &g_poison_hv_hits, &g_poison_hv_nans);
        if (native_check_on() && nk_pre && src) {   /* (build 227: only batches read where their unpack has them, as the native
                                                       path takes: a loop may write its vertices back into VU memory, 2d19851e's
                                                       entry 8 its moved s t, which the check then read moved twice) */
            NatU u;
            native_consts(nk_pre, &u);
            native_check(nk_pre, &u, src, n, out, flags);
        }
#endif
        if (co) {
            uint32_t ka = (top + np->hkick) & 0x3FF, tlen = 0, tat = 0;
            int ok = aos && !(flags & HV_SOA) && co_block_ok(ka, n, &tat, &tlen);
            if (append && ok && flags == s_co.flags && nv_same_tag(&vu.mem[ka * 16], s_co.tag)) {
                /* the same program's next strip: on in the open block */
                uint8_t *base = s_co.d + 48;
                if (pad) {
                    memcpy(base + 36u * s_co.n, base + 36u * (s_co.n - 1), 36);
                    base[36u * s_co.n + 33] = 1;
                }
                out[33] = 1;
                if (n > 1) out[36 + 33] = 1;
                s_co.n += pad + n;
                qcopy(s_co.tail, &vu.mem[tat], tlen / 16);
                s_co.tail_len = tlen;
                sStatKicks++;
                sKickInline++;
                sCoBatches++;
                sHfpCalls++;
                vu.pc = r & 0x7FF;
                g_draw_where = DRW_VU;
                return 1;
            }
            if (append) {   /* (not the open block's: it is finished, this batch's vertices go to a block of their own) */
                memcpy(s_co_tmp, out, 36u * n);
                hv_co_close();
                d = gs_stage_reserve(CO_ROOM);
                out = d + 48;
                memcpy(out, s_co_tmp, 36u * n);
            }
            if (ok) {   /* a block opened with this batch */
                s_co.d = d;
                s_co.np = np;
                s_co.n = n;
                s_co.flags = flags;
                memcpy(s_co.tag, &vu.mem[ka * 16], 16);
                qcopy(s_co.tail, &vu.mem[tat], tlen / 16);
                s_co.tail_len = tlen;
                sStatKicks++;
                sKickInline++;
                g_hv_co_open = 1;
                sCoBatches++;
                sHfpCalls++;
                vu.pc = r & 0x7FF;
                g_draw_where = DRW_VU;
                return 1;
            }
        }
    }
    uint32_t ka = (top + np->hkick) & 0x3FF;
    static const uint64_t magic[2] = {IW_HV_MAGIC_LO, IW_HV_MAGIC_HI};
    memcpy(d, magic, 16);
    memcpy(d + 16, &vu.mem[ka * 16], 16);
    uint32_t hdr[4] = {n, data / 16, flags, 1};   /* (1: the vertices are there) */
    memcpy(d + 32, hdr, 16);
    uint64_t lo;
    memcpy(&lo, &vu.mem[ka * 16], 8);
    if (!((lo >> 15) & 1)) {
        uint32_t nreg = (uint32_t)(lo >> 60) & 15;
        if (!nreg) nreg = 16;
        /* (the packet after the vertices, nearly always one: right after the block in the room reserved with it, one
           reserve and commit less a batch, as GsVu1_Kick would put it; IW_AB=kinl: kicked as before by turns) */
        uint32_t extra = 0;
        extern volatile uint32_t g_ab_mask2;
        if (!gpu_arena_direct() && !(g_ab_mask2 & 131072u))
            extra = kick_inline(ka + 1 + n * nreg, d + 48 + data);
        if (extra)
            gs_stage_commit_bytes(48 + data + extra);
        else {
            gs_stage_commit_bytes(48 + data);
            GsVu1_Kick(ka + 1 + n * nreg);
        }
    } else
        gs_stage_commit_bytes(48 + data);
    sHfpCalls++;
#ifdef IW_PC_DEBUG
    {   /* IW_HFP_STATS (PC): the fast path's vertices by program entry */
        static int st = -1;
        static uint64_t nv[256], nb[256], tot, sk[256], skb[256];
        extern uint16_t *g_skin_mark;
        if (st < 0) {
            st = getenv("IW_HFP_STATS") != NULL;
            if (st) g_skin_mark = calloc(1u << 17, 2);
        }
        if (st) {
            int i = (int)(np - gVu1Native) & 255;
            nv[i] += n; nb[i]++; tot += n;
            if (g_hfp_skinned) { sk[i] += n; skb[i]++; }
            g_hfp_skinned = 0;
            static unsigned tick;
            if (++tick % 300000 == 0) {
                for (int j = 0; j < 256 && j < gVu1NativeCount; j++)
                    if (nv[j] * 100 >= tot)
                        rt_log("hfp: %016llx entry %u: %.1f%% of the vertices (%llu batches, %.1f vertices each; skinned data in %.0f%% of the batches)", (unsigned long long)gVu1Native[j].hash,
                               gVu1Native[j].entry, nv[j] * 100.0 / tot, (unsigned long long)nb[j], (double)nv[j] / nb[j], skb[j] * 100.0 / nb[j]);
                rt_log("hfp: ---");
            }
        }
    }
#endif
    vu.pc = r & 0x7FF;
    g_draw_where = DRW_VU;
    return 1;
}

static int hfp_call(const VuNativeProg *np) { return hfp_call_x(np, NULL, 0); }

/* (build 197, a run of strips: GsVu1_StripNext) hfp_call_x for a batch read where its unpack has it when a block of
   strips of the same program is open: its vertices straight after the block's, the checks hfp_call_x makes once
   for any batch left out; the same result. -1: not such a batch (nothing done: hfp_call_x then), 0: the fast path
   does not take it (nothing changed), 1: done */
static int hfp_strip_append(const VuNativeProg *np, const uint8_t *src, uint32_t cnt) {
    uint32_t top = vu.top & 0x3FF, n;
    memcpy(&n, src + 4, 4);
    n &= 0xFFFF;
    if (n < 1 || n > 96 || n + 4 > CO_MAXV || s_co.n + 1 + n + 4 > CO_MAXV)
        return -1;
    uint32_t pad = s_co.n & 1;
    uint8_t *out = s_co.d + 48 + 36u * (s_co.n + pad);
    static VuJob jd;
    g_draw_where = DRW_HFP;
    uint32_t r;
    if (np->ffn && vf_on()) {
        g_hv_aos = 1;
        r = np->ffn(src, cnt, out);
        g_hv_aos = 0;
        if (r == 0 || r == 0xFFFFFFFFu) {
            g_draw_where = DRW_VU;
            return 0;
        }
    } else {
        r = np->dfn(&jd, src, cnt);
        if (r == 0 || r == 0xFFFFFFFFu) {
            g_draw_where = DRW_VU;
            return 0;
        }
        g_hv_aos = 1;
        jd.loop(&jd, out);
        g_hv_aos = 0;
    }
    g_draw_where = DRW_HFPPOST;
    uint32_t flags = hv_aos_fix(out, n, hv_flags(r));
    uint32_t ka = (top + np->hkick) & 0x3FF, tlen = 0, tat = 0;
    int ok = !(flags & HV_SOA) && co_block_ok(ka, n, &tat, &tlen);
    if (ok && flags == s_co.flags && nv_same_tag(&vu.mem[ka * 16], s_co.tag)) {
        /* the same program's next strip: on in the open block */
        uint8_t *base = s_co.d + 48;
        if (pad) {
            memcpy(base + 36u * s_co.n, base + 36u * (s_co.n - 1), 36);
            base[36u * s_co.n + 33] = 1;
        }
        out[33] = 1;
        if (n > 1) out[36 + 33] = 1;
        s_co.n += pad + n;
        qcopy(s_co.tail, &vu.mem[tat], tlen / 16);
        s_co.tail_len = tlen;
        sStatKicks++;
        sKickInline++;
        sCoBatches++;
        sHfpCalls++;
        vu.pc = r & 0x7FF;
        g_draw_where = DRW_VU;
        return 1;
    }
    /* (not the open block's: it is finished, this batch's vertices go to a block of their own, as hfp_call_x) */
    memcpy(s_co_tmp, out, 36u * n);
    hv_co_close();
    uint8_t *d = gs_stage_reserve(CO_ROOM);
    out = d + 48;
    memcpy(out, s_co_tmp, 36u * n);
    if (ok) {   /* a block opened with this batch */
        s_co.d = d;
        s_co.np = np;
        s_co.n = n;
        s_co.flags = flags;
        memcpy(s_co.tag, &vu.mem[ka * 16], 16);
        qcopy(s_co.tail, &vu.mem[tat], tlen / 16);
        s_co.tail_len = tlen;
        sStatKicks++;
        sKickInline++;
        g_hv_co_open = 1;
        sCoBatches++;
        sHfpCalls++;
        vu.pc = r & 0x7FF;
        g_draw_where = DRW_VU;
        return 1;
    }
    uint32_t data = hv_bytes(n, flags);
    static const uint64_t magic[2] = {IW_HV_MAGIC_LO, IW_HV_MAGIC_HI};
    memcpy(d, magic, 16);
    memcpy(d + 16, &vu.mem[ka * 16], 16);
    uint32_t hdr[4] = {n, data / 16, flags, 1};
    memcpy(d + 32, hdr, 16);
    uint64_t lo;
    memcpy(&lo, &vu.mem[ka * 16], 8);
    if (!((lo >> 15) & 1)) {
        uint32_t nreg = (uint32_t)(lo >> 60) & 15;
        if (!nreg) nreg = 16;
        uint32_t extra = 0;
        extern volatile uint32_t g_ab_mask2;
        if (!(g_ab_mask2 & 131072u))
            extra = kick_inline(ka + 1 + n * nreg, d + 48 + data);
        if (extra)
            gs_stage_commit_bytes(48 + data + extra);
        else {
            gs_stage_commit_bytes(48 + data);
            GsVu1_Kick(ka + 1 + n * nreg);
        }
    } else
        gs_stage_commit_bytes(48 + data);
    sHfpCalls++;
    vu.pc = r & 0x7FF;
    g_draw_where = DRW_VU;
    return 1;
}

/* the same with the vertices left to the VU worker: 1 posted, 0 the batch is the fast path's but not the
   worker's (hfp_call takes it), -1 not the fast path's at all (nothing changed either way) */
static int hfp_post(const VuNativeProg *np) {
    VuJob *j = vu_wk_slot();
    if (!j)
        return 0;
#ifndef PLATFORM_VITA
    {   /* IW_VU_SPLIT_CHECK=1 (PC): vk_ then vl_ against vh_ from the same state: the same vertices, memory and
           registers (the state put back after) */
        static int chk = -1;
        if (chk < 0) chk = getenv("IW_VU_SPLIT_CHECK") != NULL;
        if (chk) {
            vu_wk_drain();   /* (the jobs posted would change memory under the copies) */
            static VuState before, afterh;
            static uint8_t bh[96 * 36 + 1024], bl[96 * 36 + 1024];
            static unsigned nchk, nbad;
            memcpy(&before, &vu, sizeof vu);
            memset(bh, 0, sizeof bh);
            memset(bl, 0, sizeof bl);
            uint32_t rh = np->hfn(bh);
            memcpy(&afterh, &vu, sizeof vu);
            memcpy(&vu, &before, sizeof vu);
            VuJob jj;
            uint32_t rk = np->kfn(&jj);
            const char *what = NULL;
            if (rk == 0xFFFFFFFFu) {
                /* (not the worker's: nothing may have changed) */
                if (memcmp(&vu, &before, sizeof vu)) what = "state changed by a refused split";
            } else if ((rk == 0) != (rh == 0)) {
                what = "taken by one and not the other";
            } else if (rk) {
                jj.loop(&jj, bl);
                uint32_t n = jj.n, flags = hv_flags(rk);
                if (rk != rh) what = "return value";
                else if (memcmp(bh, bl, hv_bytes(n, flags))) what = "vertices";
                else if (memcmp(afterh.mem, vu.mem, sizeof vu.mem)) what = "memory";
                else if (memcmp(afterh.vf, vu.vf, sizeof vu.vf) || memcmp(afterh.vi, vu.vi, sizeof vu.vi) ||
                         memcmp(&afterh.acc, &vu.acc, sizeof vu.acc)) what = "registers";
            }
            nchk++;
            if (what) {
                nbad++;
                char key[96];
                snprintf(key, sizeof key, "splitchk_%016llx_%u_%s", (unsigned long long)np->hash, np->entry, what);
                int at = -1;
                for (int q = 0; q < 1024 && !strcmp(what, "memory"); q++)
                    if (memcmp(&afterh.mem[q * 16], &vu.mem[q * 16], 16)) { at = q; break; }
                uint32_t a[4] = {0}, b[4] = {0}, o[4] = {0};
                if (at >= 0) { memcpy(a, &afterh.mem[at * 16], 16); memcpy(b, &vu.mem[at * 16], 16); memcpy(o, &before.mem[at * 16], 16); }
                rt_log_once(key, "VU1 split check: %016llx entry %u: %s differs (n %u, top %u, lend %u, span %u): at %d (top+%d) whole %08x %08x %08x %08x split %08x %08x %08x %08x before %08x %08x %08x %08x",
                            (unsigned long long)np->hash, np->entry, what, jj.n, jj.top, jj.lend, jj.span, at, at - (int)jj.top,
                            a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3], o[0], o[1], o[2], o[3]);
            }
            if (nchk % 20000 == 0)
                rt_log("VU1 split check: %u batches, %u differed", nchk, nbad);
            memcpy(&vu, &before, sizeof vu);
        }
    }
#endif
    {   /* (what vk_ reads and writes, generously: not where a batch on the worker is; its count read only then) */
        uint32_t top = vu.top & 0x3FF, n;
        vu_wk_conflict(top, 1);
        memcpy(&n, &vu.mem[top * 16 + 4], 4);
        n &= 0xFFFF;
        vu_wk_conflict(top, n > 96 ? 1024 : 4 * n + 260);
    }
    uint32_t r = np->kfn(j);
    if (r == 0)
        return -1;
    if (r == 0xFFFFFFFFu)
        return 0;
    {   /* (the worker's own copy of the batch's quadwords: vl_ reads and writes those, VU memory goes on without it;
           lend + 16: the four at a time loop's lanes past the batch's end read up to 2 vertices' worth on) */
        uint32_t q = j->lend + 16, have = 1024u - j->top;
        uint8_t *buf = vu_wk_inbuf(q * 16);
        if (buf) {
            qcopy(buf, &vu.mem[j->top * 16], q <= have ? q : have);
            if (q > have)
                memset(buf + have * 16, 0, (q - have) * 16);
#ifndef PLATFORM_VITA
            {   /* IW_VU_COPY_CHECK=1 (PC): the vertices from the copy against those from VU memory itself */
                static int cc = -1;
                if (cc < 0) cc = getenv("IW_VU_COPY_CHECK") != NULL;
                if (cc) {
                    static uint8_t sbuf[(1024 + 16) * 16], smem[0x4000], oa[96 * 36 + 1024], ob[96 * 36 + 1024];
                    static unsigned ncc, nbad;
                    memcpy(sbuf, buf, q * 16);
                    memcpy(smem, vu.mem, sizeof smem);
                    memset(oa, 0, sizeof oa);
                    memset(ob, 0, sizeof ob);
                    j->mem = sbuf;
                    j->loop(j, oa);
                    j->mem = vu.mem + 16u * j->top;
                    j->loop(j, ob);
                    memcpy(vu.mem, smem, sizeof smem);
                    uint32_t fl = hv_flags(r);
                    int bad = 0;
                    for (uint32_t v = 0; v < j->n && !bad; v++) {
                        uint32_t wa[9], wb[9];
                        hv_vertex(oa, fl, v, wa);
                        hv_vertex(ob, fl, v, wb);
                        bad = memcmp(wa, wb, 36) != 0;
                    }
                    ncc++;
                    if (bad) {
                        nbad++;
                        char key[64];
                        snprintf(key, sizeof key, "copychk_%016llx_%u", (unsigned long long)np->hash, np->entry);
                        rt_log_once(key, "VU1 copy check: %016llx entry %u: the vertices from the copy differ (n %u, top %u, lend %u)",
                                    (unsigned long long)np->hash, np->entry, j->n, j->top, j->lend);
                    }
                    if (ncc % 50000 == 0)
                        rt_log("VU1 copy check: %u batches, %u differed", ncc, nbad);
                }
            }
#endif
            j->mem = buf;
        }
    }
    uint32_t top = j->top, n = j->n, flags = hv_flags(r), data = hv_bytes(n, flags);
    uint32_t ka = (top + np->hkick) & 0x3FF;
    /* (IW_HV_DIRECT: the records' room in the GPU arena kept here, filled by the worker; the block carries their
       ADC bits and place, as hfp_call's) */
    uint32_t abase = 0, aend = 0, bflags = flags;
    j->hret = r;
    j->adst = gpu_arena_direct() ? gpu_arena_take(n, &abase, &aend) : NULL;
    if (j->adst) {
        data = 32;
        bflags = (flags & (HV_CULL | HV_STU)) | HV_ARENA;
    }
    uint8_t *d = gs_stage_reserve(48 + data);
    static const uint64_t magic[2] = {IW_HV_MAGIC_LO, IW_HV_MAGIC_HI};
    memcpy(d, magic, 16);
    memcpy(d + 16, &vu.mem[ka * 16], 16);   /* (the tag: vk_ stored it) */
    uint32_t hdr[4] = {n, data / 16, bflags, 0};   /* (0: not yet; the worker sets it) */
    memcpy(d + 32, hdr, 16);
    if (j->adst) {
        uint32_t loc[4] = {abase, aend, 0, 0};
        memcpy(d + 64, loc, 16);
    }
    j->out = d + 48;
    j->ready = (uint32_t *)(d + 44);
    gs_stage_commit_bytes(48 + data);
    vu_wk_publish();
    uint64_t lo;
    memcpy(&lo, &vu.mem[ka * 16], 8);
    if (!((lo >> 15) & 1)) {
        uint32_t nreg = (uint32_t)(lo >> 60) & 15;
        if (!nreg) nreg = 16;
        GsVu1_Kick(ka + 1 + n * nreg);   /* (beyond what the worker reads and writes: vk_ made sure) */
    }
    sHfpCalls++;
    sHfpPosted++;
    vu.pc = r & 0x7FF;
    return 1;
}

/* a batch continuation (MSCNT) through its native loop: 1 done, 0 not (the compiled program runs it) */
static unsigned sNatCalls, sNatFall, sNatChecks, sNatBad;
/* (the perf report: the native loops by program, sampled with the calls GsVu1_Call times; calls and vertices all) */
static int sNatLast = -1;
static uint64_t sNatPUs[256];
static uint32_t sNatPCalls[256], sNatPVerts[256];
static int nat_call(uint32_t pc) {
    if (sNatOn < 0) {
        sNatOn = !(getenv("IW_VU_NATIVE") && atoi(getenv("IW_VU_NATIVE")) == 0);
#ifdef IW_PC_DEBUG
        g_batch_log = getenv("IW_BATCH_LOG") ? atoi(getenv("IW_BATCH_LOG")) : -1;
#endif
        rt_log("VU1: %d native batch loops%s", gVu1NativeCount, sNatOn ? "" : " (not used: IW_VU_NATIVE=0)");
    }
    if (!sNatOn)
        return 0;
    if (sRecOn < 0 || sRecDirty) {
        if (sRecOn < 0) return 0;   /* (the first call goes through rec_call, which sets things up) */
        { uint8_t w_ = g_draw_where; g_draw_where = DRW_MATCH; rec_match(); g_draw_where = w_; }
    }
    int i = sNatAt[pc & 0x7FF];
    if (i < 0)
        return 0;
    const VuNativeProg *np = &gVu1Native[i];
#ifdef IW_PC_DEBUG
    if (g_vu_poison == 3) {
        if (sMicroFrame[(np->start / 8) & 0x7FF] != sPoisonFrame || sMicroFrame[np->entry & 0x7FF] != sPoisonFrame) {
            sStaleProg++;
            char key[64];
            snprintf(key, sizeof key, "stale_%016llx_%u", (unsigned long long)np->hash, np->entry);
            rt_log_once(key, "VU1 frame check: %016llx entry %u ran from a program uploaded in an earlier picture", (unsigned long long)np->hash, np->entry);
        } else
            sFreshProg++;
    }
#endif
    sNatLast = i & 255;
    sNatPCalls[i & 255]++;
#ifdef IW_PC_DEBUG
    {
        if (g_batch_log > 0 && batch_log_now()) {
            uint16_t c16; memcpy(&c16, &vu.mem[(vu.top & 0x3FF) * 16 + 4], 2);
            fprintf(stderr, "BL call %016llx_%u top %u n %u\n", (unsigned long long)np->hash, np->entry, vu.top, c16);
        }
    }
#endif
    sNatPVerts[i & 255] += vu.mem[(vu.top & 0x3FF) * 16 + 4] | (uint32_t)vu.mem[(vu.top & 0x3FF) * 16 + 5] << 8;
#ifdef IW_PC_DEBUG
    static int check = -1;
    if (check < 0) check = getenv("IW_VU_NATIVE_CHECK") != NULL;
    if (check) {
        /* the native loop and the compiled program from the same state: the same memory, kicks and live registers */
        static VuState before, after;
        static uint8_t capn[0x40000], capr[0x40000];
        memcpy(&before, &vu, sizeof vu);
        sCap = capn; sCapLen = 0; sCapMax = sizeof capn;
        uint32_t rn = np->fn();
        uint32_t lenn = sCapLen;
        sCap = NULL;
        if (!rn) {
            memcpy(&vu, &before, sizeof vu);
            sNatFall++;
            return 0;
        }
        memcpy(&after, &vu, sizeof vu);
        memcpy(&vu, &before, sizeof vu);
        sCap = capr; sCapLen = 0; sCapMax = sizeof capr;
        int ok = 0;
        for (int v = 0; v < sRecNValid; v++) {
            const VuRecProg *p = &gVu1Rec[sRecValid[v]];
            if (p->hash == np->hash && p->start == np->start) {
                uint32_t r = p->fn(pc);
                if (!(r & VU_REC_INTERP)) { vu.pc = r & 0x7FF; ok = 1; }
                break;
            }
        }
        uint32_t lenr = sCapLen;
        sCap = NULL;
        sNatChecks++;
        const char *what = NULL;
        int at = -1;
        if (!ok) what = "compiled program did not run";
        if (!what && lenn != lenr) what = "kick length";
        if (!what && memcmp(capn, capr, lenn)) { what = "kick bytes"; for (at = 0; at < (int)lenn && capn[at] == capr[at]; at++) {} }
        if (!what && rn != vu.pc) what = "next pc";
        for (int q = 0; q < 0x4000 && !what; q += 16)
            if (memcmp(&after.mem[q], &vu.mem[q], 16)) { what = "memory"; at = q / 16; }
        for (int r = 1; r < 32 && !what; r++)
            if (((np->live_vf >> r) & 1) && memcmp(&after.vf[r], &vu.vf[r], 16)) { what = "vf"; at = r; }
        for (int r = 1; r < 16 && !what; r++)
            if (((np->live_vi >> r) & 1) && after.vi[r] != vu.vi[r]) { what = "vi"; at = r; }
        if (what) {
            sNatBad++;
            char key[96];
            snprintf(key, sizeof key, "natchk_%016llx_%u_%s", (unsigned long long)np->hash, np->entry, what);
            if (!strcmp(what, "memory")) {
                uint32_t a[4], b[4];
                memcpy(a, &after.mem[at * 16], 16); memcpy(b, &vu.mem[at * 16], 16);
                rt_log_once(key, "VU1 native check: %016llx entry %u: memory %d (top %u) differs: native %08x %08x %08x %08x, compiled %08x %08x %08x %08x",
                            (unsigned long long)np->hash, np->entry, at, before.top, a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3]);
            } else {
                char pk[256]; int pl = 0;
                for (uint32_t o = 0; o + 4 <= lenn && pl < 100;) { uint32_t l; memcpy(&l, capn + o, 4); pl += snprintf(pk + pl, sizeof pk - pl, " %u", l); o += 4 + l; }
                pl += snprintf(pk + pl, sizeof pk - pl, " /");
                for (uint32_t o = 0; o + 4 <= lenr && pl < 200;) { uint32_t l; memcpy(&l, capr + o, 4); pl += snprintf(pk + pl, sizeof pk - pl, " %u", l); o += 4 + l; }
                rt_log_once(key, "VU1 native check: %016llx entry %u: %s %d differs (kicks %u / %u bytes:%s; n %u, vi13 %u)", (unsigned long long)np->hash,
                            np->entry, what, at, lenn, lenr, pk, (unsigned)(before.mem[(before.top & 0x3FF) * 16 + 4] | before.mem[(before.top & 0x3FF) * 16 + 5] << 8), before.vi[13]);
            }
        }
        if (sNatChecks % 20000 == 0)
            rt_log("VU1 native check: %u batches compared, %u differed, %u fell back", sNatChecks, sNatBad, sNatFall);
        /* the compiled program's results stand: its kicks go out */
        for (uint32_t o = 0; o + 4 <= lenr;) {
            uint32_t l;
            memcpy(&l, capr + o, 4);
            vu1_send(capr + o + 4, l);
            o += 4 + l;
        }
        return 1;
    }
#endif
#ifdef IW_PC_DEBUG
    static unsigned hfp_took[256];
#endif
    if (np->hfn && hfp_on()) {
        extern int g_vu_wk_mode;
        extern volatile int g_vu_wk_active;
        int p = np->kfn && g_vu_wk_mode && g_vu_wk_active && (!gpu_arena_direct() || vu_wk_copies()) ? hfp_post(np) : 0;
        if (p > 0) {
            sNatCalls++;
#ifdef IW_PC_DEBUG
            hfp_took[i & 255]++;
#endif
            return 1;
        }
        vu_wk_drain();   /* (what follows runs here, on VU memory the worker may still use) */
        if (p == 0 && hfp_call(np)) {
            sNatCalls++;
#ifdef IW_PC_DEBUG
            hfp_took[i & 255]++;
#endif
            return 1;
        }
    }
    vu_wk_drain();
    g_draw_where = DRW_VUFN;
    uint32_t r = np->fn();
    g_draw_where = DRW_VU;
#ifdef IW_PC_DEBUG
    {   /* IW_VU_NATIVE_STATS: which batch entries fall back how often */
        static int st = -1;
        static unsigned fb[256], all[256];
        if (st < 0) st = getenv("IW_VU_NATIVE_STATS") != NULL;
        if (st) {
            all[i & 255]++;
            if (!r) fb[i & 255]++;
            static unsigned tick;
            if (++tick % 200000 == 0)
                for (int j = 0; j < gVu1NativeCount && j < 256; j++)
                    if (all[j] > 2000)
                        rt_log("native: %016llx entry %u: %u of %u fell back (the fast path took %u)%s", (unsigned long long)gVu1Native[j].hash, gVu1Native[j].entry, fb[j], all[j],
                               hfp_took[j], gVu1Native[j].hfn ? "" : " (no fast path)");
        }
    }
#endif
    if (!r) {
        sNatFall++;
        return 0;
    }
    sNatCalls++;
    vu.pc = r & 0x7FF;
    return 1;
}

/* MSCAL / MSCALF (addr = instruction address) or MSCNT (addr < 0: continue where the last run stopped). */
/* ---- A batch read where its unpack has it (IW_VU_DSRC=0: off; IW_AB=vdsrc by turns). A fight's batch is one
   UNPACK V4-32 of its header and vertices to TOPS, then MSCNT: 3.6 MB a picture copied into VU memory (the unpacks: a
   quarter of the draw thread on the Vita, the copy waiting for each line of data the game's thread wrote a picture's
   work earlier), read again by the batch's loop, and never by anything else (the poison runs: below). gs_core.c's
   VIF walk hands such an unpack here before it copies it, when the code after its data is MSCNT: where the program's
   continuation has a fast-path loop that can read its vertices from the data itself (vd_, tools/vu/vuhfp.py: all n
   vertices in the data, what the batch stores into VU memory past it, no stores by the vertices), the call is done
   here and the copy never made: the loop's loads wait for the data instead, with its arithmetic to do meanwhile.
   VU memory's quadwords of the batch stay as the batch before left them.
   IW_VU_DSRC_CHECK=1 (PC): each such batch both ways from the same state (the usual one's vertices, registers and
   memory outside the batch's quadwords against this one's, run on a copy of the data with the poison after it and
   in VU memory's quadwords of it), then done the usual way; =2: then done this way, VU memory's quadwords of it
   poisoned (0x7FBADBAD) and the kicks and the fast path's blocks scanned for it as IW_VU_POISON=2 does. ---- */
static int s_dsrc = -1, s_dsrc_chk;
static uint64_t sDsrcBatches, sDsrcRefused, sDsrcPoisonIn, sStripBatches;
static int s_strip_lean = -1;
int gs_vif_src_ok(const void *p, uint32_t bytes);   /* (gs.c: memory that can be read that far: the game's, the draw queue's) */
static inline void call_tops(void) {   /* (a call's registers: GsVu1_Call's) */
    vu.top = vu.tops;
    vu.itop = vu.itops;
    if (vu.dbf) {
        vu.tops = vu.base;
        vu.dbf = 0;
    } else {
        vu.tops = vu.base + vu.ofst;
        vu.dbf = 1;
    }
}
#ifdef IW_PC_DEBUG
static void dsrc_check(const VuNativeProg *np, const uint8_t *src, uint32_t cnt) {
    static VuState s0, sref;
    static uint8_t bA[(96 + 6) / 4 * 144 + 4096], bB[(96 + 6) / 4 * 144 + 4096], chk[(256 + 32) * 16];
    static VuJob j;
    static uint64_t nchk, nbad, ntaken, nverts;
    static const uint32_t pat[4] = {0x7FBADBADu, 0x7FBADBADu, 0x7FBADBADu, 0x7FBADBADu};
    uint32_t top = vu.tops & 0x3FF;
    memcpy(&s0, &vu, sizeof vu);
    memcpy(&vu.mem[top * 16], src, cnt * 16);   /* the usual way */
    call_tops();
    int aos = hv_aos_want();
    g_hv_aos = aos;
    uint32_t rA = np->hfn(bA);
    g_hv_aos = 0;
    memcpy(&sref, &vu, sizeof vu);
    memcpy(&vu, &s0, sizeof vu);                /* from the data */
    memcpy(chk, src, cnt * 16);
    for (uint32_t q = 0; q < 32; q++)
        memcpy(chk + (cnt + q) * 16, pat, 16);
    for (uint32_t q = 0; q < cnt; q++)
        memcpy(&vu.mem[(top + q) * 16], pat, 16);
    call_tops();
    uint32_t rB = np->dfn(&j, chk, cnt);
    const char *what = NULL;
    int at = -1;
    if (rB == 0 || rB == 0xFFFFFFFFu) {
        if (memcmp(vu.vf, s0.vf, sizeof vu.vf) || memcmp(vu.vi, s0.vi, sizeof vu.vi))
            what = "registers changed by a refused batch";
    } else {
        ntaken++;
        g_hv_aos = aos;
        j.loop(&j, bB);
        g_hv_aos = 0;
        if (rA != rB)
            what = "return value";
        else {
            uint32_t n = j.n, fA = hv_flags(rA), fB = hv_flags(rB);
            if (aos) { fA = hv_aos_fix(bA, n, fA); fB = hv_aos_fix(bB, n, fB); }
            for (uint32_t v = 0; v < n && !what; v++) {
                uint32_t w0[9], w1[9];
                hv_vertex(bA, fA, v, w0);
                hv_vertex(bB, fB, v, w1);
                if (memcmp(w0, w1, 36)) { what = "vertices"; at = (int)v; }
            }
            nverts += n;
            if (!what && (memcmp(sref.vf, vu.vf, sizeof vu.vf) || memcmp(sref.vi, vu.vi, sizeof vu.vi) || memcmp(&sref.acc, &vu.acc, sizeof vu.acc)))
                what = "registers";
            for (uint32_t q = 0; q < 1024 && !what; q++)
                if ((q < top || q >= top + cnt) && memcmp(&sref.mem[q * 16], &vu.mem[q * 16], 16)) { what = "memory"; at = (int)q; }
            if (!what && memcmp(&sref.top, &vu.top, sizeof(VuState) - offsetof(VuState, top)))
                what = "the state after memory";
        }
    }
    nchk++;
    if (what) {
        nbad++;
        char key[112];
        snprintf(key, sizeof key, "dsrcchk_%016llx_%u_%s", (unsigned long long)np->hash, np->entry, what);
        rt_log_once(key, "VU1 in-place check: %016llx entry %u: %s differs (n %u, top %u, %u quadwords unpacked, at %d; returns %08x / %08x)",
                    (unsigned long long)np->hash, np->entry, what, j.n, top, cnt, at, rA, rB);
    }
    if (nchk % 50000 == 0)
        rt_log("VU1 in-place check: %llu batches, %llu taken (%llu vertices), %llu differed", (unsigned long long)nchk, (unsigned long long)ntaken,
               (unsigned long long)nverts, (unsigned long long)nbad);
    memcpy(&vu, &s0, sizeof vu);
}
#endif
/* (at: the call's start, MSCAL / MSCALF's address, or -1 for MSCNT: the program's continuation) */
int GsVu1_UnpackCont(const uint32_t *data, uint32_t num, uint32_t imm, int at) {
    extern volatile uint32_t g_perf_vu1_calls, g_ab_mask2;
    extern int g_vu_wk_mode;
    extern volatile int g_vu_wk_active;
    static int dbg = -1;
    if (__builtin_expect(s_dsrc < 0, 0)) {
        s_dsrc = !(getenv("IW_VU_DSRC") && atoi(getenv("IW_VU_DSRC")) == 0);
        dbg = getenv("BT3_VU_DUMP") || getenv("BT3_VU_CALLS");
#ifdef IW_PC_DEBUG
        dbg = dbg || getenv("IW_VU_NATIVE_CHECK") || getenv("IW_VU_POISON") || getenv("IW_VU_NATIVE_STATS") || getenv("IW_HFP_STATS") ||
              getenv("IW_VU_WARM") || getenv("IW_HV_AOS_CHECK") || getenv("IW_BATCH_LOG");
        s_dsrc_chk = getenv("IW_VU_DSRC_CHECK") ? atoi(getenv("IW_VU_DSRC_CHECK")) : 0;
        if (s_dsrc_chk == 2 && !dbg)
            g_vu_poison = 2;   /* (the scans; IW_VU_POISON unset: the lanes stay on) */
#endif
        rt_log("VU1: a batch's vertices %s", s_dsrc ? "read where its unpack has them when its program's loop can (IW_VU_DSRC=0: copied into VU memory first)" :
               "copied into VU memory first (IW_VU_DSRC=0)");
    }
    if (!s_dsrc || dbg || (g_ab_mask2 & (1u << 26)))
        return 0;
    if ((imm & 0x83FFu) != 0x8000u || vu.mode != 0 || vu.cl != vu.wl || gPortResim || gVuSkipFrame)
        return 0;
    if (!(sNatOn > 0 && sRecOn > 0 && !sRecDirty && g_vu_hfp > 0) || !(g_perf_vu1_calls & 63) || (g_vu_wk_mode && g_vu_wk_active) ||
        (g_ab_mask2 & 262144u))
        return 0;
    uint32_t pc = at < 0 ? vu.pc : (uint32_t)at;
    int i = sNatAt[pc & 0x7FF];
    if (i < 0)
        return 0;
    const VuNativeProg *np = &gVu1Native[i];
    uint32_t cnt = num ? num : 256, top = vu.tops & 0x3FF;
    if (!np->hfn || !np->dfn || top + cnt > 0x400u || !gs_vif_src_ok(data, (cnt + 16u) * 16u))
        return 0;
    uint32_t pc0 = vu.pc;
    vu.pc = pc;
#ifdef IW_PC_DEBUG
    if (s_dsrc_chk) {
        dsrc_check(np, (const uint8_t *)data, cnt);
        if (s_dsrc_chk == 1) {
            vu.pc = pc0;
            return 0;
        }
    }
#endif
    uint32_t top0 = vu.top, itop0 = vu.itop, tops0 = vu.tops, dbf0 = vu.dbf, nv = data[1] & 0xFFFFu;
    uint8_t was = g_draw_where;
    call_tops();
    g_draw_where = DRW_VU;
    sVsCur = VSTAT_N - 1;
    if (hfp_call_x(np, (const uint8_t *)data, cnt)) {
        g_perf_vu1_calls++;
        sNatLast = i & 255;
        sNatPCalls[i & 255]++;
        sNatPVerts[i & 255] += nv;
        sNatCalls++;
        sVsCalls[VSTAT_N - 3]++;
        sDsrcBatches++;
#ifdef IW_PC_DEBUG
        if (s_dsrc_chk == 2) {
            static const uint32_t pat[4] = {0x7FBADBADu, 0x7FBADBADu, 0x7FBADBADu, 0x7FBADBADu};
            for (uint32_t q = 0; q < cnt; q++)
                memcpy(&vu.mem[(top + q) * 16], pat, 16);
        }
#endif
        g_draw_where = was;
        return 1;
    }
    vu.top = top0; vu.itop = itop0; vu.tops = tops0; vu.dbf = dbf0; vu.pc = pc0;
    sDsrcRefused++;
    g_draw_where = was;
    return 0;
}

/* (build 207, gs_core.c's run of strips) the next batch of a run while a native block of its program is open (the
   run's last batch went into it): GsVu1_StripNext's and hfp_call_x's work for it without their layers, the checks
   that hold for the run not made again; its checks and stores (the program's vd_), its vertices into the block (or
   nv_take's way when it is not its mesh's next strip after all). 1: taken; 0: not (nothing changed: StripNext then) */
/* ---- (build 209) The lean run of strips (IW_NV_LEAN, on by default; IW_AB=nvlean by turns): within a native block
   the next strip of the same pass taken without its program's vd_ (the batch's checks and what it leaves in VU memory
   and registers), once a strip of the pass with as many vertices or more has had its vd_ run in the same half of the
   double buffer (the checks depend only on the vertex count, the half's place and the pass's constants). Only the
   five programs' strip entries (6fcc31fd 150, 19b3e9d3 160, 5108cf4a 153, 9d7b9307 150, d8bfbb85 180: their vd_
   neither read nor write VI registers), whose vd_ writes two quadwords of VU memory, the GIF tag at TOP + 205 (M74 with
   the vertex count) and the tail at TOP + 206 + 3n (M72): those are written here for each strip; the registers they
   leave (VF27-29) come from the last strip's vertices or pass through, so the run's last strip has its vd_ run at the
   run's end (GsVu1_NativeLeanFlush, from the registers it began with, before anything else touches the VU). ---- */
static struct { const uint32_t *data; uint32_t cnt, top, itop, tops, dbf, n; } s_lean_last;
static uint32_t s_lean_owed;                 /* (the last lean strip's vd_ still to run) */
static uint32_t s_lean_k, s_lean_v;          /* (the lean strips and their vertices since the flush: the counters then) */
static const VuNativeProg *s_lean_np;        /* (the program entry the pass's vd_ ran as) */
static uint32_t s_lean_top[2], s_lean_maxn[2];   /* (the halves' places and the most vertices a vd_ took there) */
static int s_lean_on = -1;
static unsigned sNvLean;
static void nv_lean_reset(void) {
    s_lean_np = NULL;
    s_lean_maxn[0] = s_lean_maxn[1] = 0;
}
static inline int nv_lean_entry(const VuNativeProg *np) {   /* (the strip entries whose vd_ is as described above) */
    switch (np->hash) {
    case 0x6fcc31fd650f610full: return np->entry == 150;
    case 0x19b3e9d376c7abb6ull: return np->entry == 160;
    case 0x5108cf4a54c9c88bull: return np->entry == 153;
    case 0x15b82280d8a55b01ull: return np->entry == 152;   /* (build 227: as 5108cf4a's 153) */
    case 0x2d19851eefae3358ull: return np->entry == 159;
    case 0x9d7b9307e4522116ull: return np->entry == 150;
    case 0xd8bfbb855cbaed9cull: return np->entry == 180;
    }
    return 0;
}
/* (build 212) what the entries' vd_ took in earlier blocks: each block learnt its halves again from NativeNext strips (each
   a vd_ run: ~2-3 a block, 330 blocks a picture), though what a lean entry's vd_ takes (n against its span checks at
   top, hv_tag_okm of M74) depends on top and n alone but for M74, which the block's first strip has had checked by its
   own vd_ already: the halves and their most vertices kept by entry, given to its next block at its first strip when
   that strip is at one of them. IW_LEAN_HINT=0: learnt anew each block. */
static struct { const VuNativeProg *np; uint32_t top[2], maxn[2], flags; uint8_t m74[16]; } s_lean_hint[256];
static int s_lean_hint_on = -1;
volatile uint32_t g_lean_hint_first;   /* (a block's first strips taken lean by the hint: the report) */
static inline void nv_lean_note(const VuNativeProg *np, uint32_t top, uint32_t n) {   /* (a vd_ took n vertices at top) */
    if (np != s_lean_np) {
        nv_lean_reset();
        if (!nv_lean_entry(np))
            return;
        s_lean_np = np;
        if (__builtin_expect(s_lean_hint_on < 0, 0))
            s_lean_hint_on = !(getenv("IW_LEAN_HINT") && atoi(getenv("IW_LEAN_HINT")) == 0);
        typeof(s_lean_hint[0]) *h = &s_lean_hint[(uint32_t)(np - gVu1Native) & 255u];
        extern volatile uint32_t g_ab_mask3;
        if (s_lean_hint_on && !(g_ab_mask3 & 512u) && h->np == np && (h->top[0] == top || (h->maxn[1] && h->top[1] == top))) {
            s_lean_top[0] = h->top[0]; s_lean_top[1] = h->top[1];
            s_lean_maxn[0] = h->maxn[0]; s_lean_maxn[1] = h->maxn[1];
        }
    }
    int k = s_lean_maxn[0] && s_lean_top[0] != top ? 1 : 0;
    if (s_lean_maxn[k] && s_lean_top[k] != top)
        return;   /* (a third place: not counted) */
    s_lean_top[k] = top;
    if (n > s_lean_maxn[k])
        s_lean_maxn[k] = n;
    typeof(s_lean_hint[0]) *h = &s_lean_hint[(uint32_t)(np - gVu1Native) & 255u];
    h->np = np;
    h->top[0] = s_lean_top[0]; h->top[1] = s_lean_top[1];
    h->maxn[0] = s_lean_maxn[0]; h->maxn[1] = s_lean_maxn[1];
    h->flags = s_nv.flags;   /* (NativeNext notes only a strip whose vd_ gave the block's flags) */
    memcpy(h->m74, vu.mem + 74u * 16u, 16);
}
/* (build 212, NativeLean) a block's first strip of a lean entry, before any NativeNext strip of the block: lean when the
   entry's vd_ took strips at this half before with the same M74 (the GIF tag it checks and writes) and the block's
   flags; the strip's tag and tail written as its vd_ writes them and NativeNext's checks of them against the block's
   (nv_same_tag, co_block_ok: the block's tail packet) made here; then the halves the entry had */
static int lean_from_hint(uint32_t n, uint32_t top) {
    extern volatile uint32_t g_ab_mask3;
    if (s_lean_hint_on <= 0 || (g_ab_mask3 & 512u) || g_hv_co_open != 2 || !s_nv.np)
        return 0;
#ifdef IW_PC_DEBUG
    extern uint64_t g_lh_rej[8];
#define LHR(k) (g_lh_rej[k]++)
#else
#define LHR(k) ((void)0)
#endif
    int i = sNatAt[vu.pc & 0x7FF];
    if (i < 0) {
        LHR(0);
        return 0;
    }
    const VuNativeProg *np = &gVu1Native[i];
    typeof(s_lean_hint[0]) *h = &s_lean_hint[(uint32_t)i & 255u];
    if (h->np != np || np->hash != s_nv.np->hash || h->flags != s_nv.flags || np->hkick != 205u) {
        LHR(h->np != np ? 1 : np->hash != s_nv.np->hash ? 2 : h->flags != s_nv.flags ? 3 : 4);
#ifdef IW_PC_DEBUG
        { static int nl; if (h->np != np && nl++ < 12) rt_log("lean hint: none for %016llx_%u (index %d, pc %u; the block's %016llx_%u; lean entry %d)", (unsigned long long)np->hash, np->entry, i, vu.pc & 0x7FF,
                                    (unsigned long long)s_nv.np->hash, s_nv.np->entry, nv_lean_entry(np)); }
#endif
        return 0;
    }
    int k = h->top[0] == top ? 0 : h->maxn[1] && h->top[1] == top ? 1 : -1;
    if (k < 0 || n < 1 || n > h->maxn[k] || !eq16(vu.mem + 74u * 16u, h->m74)) {
        LHR(k < 0 ? 5 : n < 1 || n > h->maxn[k] ? 6 : 7);
        return 0;
    }
    uint8_t *tag = vu.mem + ((top + 205u) & 0x3FFu) * 16u, *tail = vu.mem + ((top + 206u + 3u * n) & 0x3FFu) * 16u;
    memcpy(tag, vu.mem + 74u * 16u, 16);
    uint32_t w0 = n & 0xFFFFu;
    memcpy(tag, &w0, 4);
    memcpy(tail, vu.mem + 72u * 16u, 16);
    uint32_t tat = 0, tlen = 0;
    if (!nv_same_tag(tag, s_nv.tag) || !(lo_eop(s_nv.tag) || co_block_ok((top + 205u) & 0x3FFu, n, &tat, &tlen)))
        return 0;
    if (tlen)
        qcopy(s_nv.tail, &vu.mem[tat], tlen / 16);
    s_nv.tail_len = tlen;
    s_lean_np = np;
    s_lean_top[0] = h->top[0]; s_lean_top[1] = h->top[1];
    s_lean_maxn[0] = h->maxn[0]; s_lean_maxn[1] = h->maxn[1];
    g_lean_hint_first++;
    return 1;
}
void GsVu1_NativeLeanFlush(void) {
    if (__builtin_expect(!s_lean_owed, 1))
        return;
    static VuJob jd;
    uint32_t top = vu.top, itop = vu.itop, tops = vu.tops, dbf = vu.dbf;
    vu.top = s_lean_last.top; vu.itop = s_lean_last.itop; vu.tops = s_lean_last.tops; vu.dbf = s_lean_last.dbf;
    call_tops();
    uint32_t ltop = vu.top & 0x3FFu;
    uint32_t r = s_lean_np->dfn(&jd, (const uint8_t *)s_lean_last.data, s_lean_last.cnt);
    if (r && r != 0xFFFFFFFFu)
        vu.pc = r & 0x7FF;
    if (s_nv.tail_len) {   /* (the block's tail packet as NativeNext takes it: from after the last strip's vertices) */
        uint64_t lo;
        memcpy(&lo, s_nv.tag, 8);
        uint32_t nreg = (uint32_t)(lo >> 60) & 15;
        if (!nreg) nreg = 16;
        uint32_t ta = (((ltop + s_lean_np->hkick) & 0x3FFu) + 1u + s_lean_last.n * nreg) & 0x3FFu;
        if (ta * 16u + s_nv.tail_len <= 0x4000u)
            qcopy(s_nv.tail, &vu.mem[ta * 16u], s_nv.tail_len / 16);
    }
    vu.top = top; vu.itop = itop; vu.tops = tops; vu.dbf = dbf;   /* (as the run left them) */
    {   /* (the counters a strip of the fast path adds, for the run's lean strips at once) */
        uint32_t k = s_lean_k, v = s_lean_v;
        int i = s_lean_np - gVu1Native;
        sStatKicks += k; sKickInline += k; sNvBatches += k; sNvRun += k; sNvVerts += v; sHfpCalls += k; sNvLean += k;
        sNatPCalls[i & 255] += k; sNatPVerts[i & 255] += v; sNatCalls += k; sVsCalls[VSTAT_N - 3] += k;
        sDsrcBatches += k; sStripBatches += k;
        s_lean_k = s_lean_v = 0;
    }
    s_lean_owed = 0;
}
/* ---- (build 211) A mesh's passes replayed: a character's mesh is drawn by four programs a picture from the same strips
   (its colour, cel shading, outline and shadow passes), the second to fourth sending each strip as a reference to the
   first's (nv_strip_dir), yet walking each strip's VIF codes, its checks and the lean bookkeeping again (~300
   instructions and a cache line of codes a strip, ~1600 strips a picture). The lean strips of a run are recorded as
   they go (s_lr: each one's strip entry, where it lies in the run, where its codes end); a later pass whose lean strip
   is a reference to a recorded one takes the strips after it from the record, as references, with NativeLean's own
   checks (the half's most vertices, the block's room, the 64th call), without reading their codes: the same block,
   the same TOPS turns (call_tops), the same two quadwords of VU memory a strip (its GIF tag and tail), the last one's
   registers (s_lean_last) for the flush. Only in a
   picture (the ids are the picture's), only strips the dedup holds (the game's memory or its mirror: the same bytes
   each pass), only within the piece being walked. IW_NV_REPLAY=0 / IW_AB=lrep: off. ---- */
#define LR_POOL 8192u
typedef struct { uint32_t st, stx, pos, endw, last; } LrRec;
static LrRec s_lr[LR_POOL];   /* (pos: words from the run's first strip's data; endw: from this strip's data to past its
                                 MSCNT) */
static uint32_t s_lr_n, s_lr_gen, s_lr_cur = ~0u;
static const uint32_t *s_lr_base;
static int s_lr_on = -1;
volatile uint32_t g_lr_strips, g_lr_verts, g_lr_runs;   /* (the report) */
/* ---- (build 228) A still piece's runs recorded across pictures: the stage's strips (still pieces: the same bytes picture
   after picture, their vertices in the still region) were walked code by code in every picture's first pass (the
   later passes replayed from s_lr since 211), ~1800 strips a fight's picture on the island and the Rocky Area, the
   VIF walk's loads of their codes the draw thread's biggest share (r227a: GsRef_Vif1 15%, UnpackCont 6.7%,
   nv_strip_put 3.5%, nvs_find 1.4% of its core). Now the lean strips of a run whose strips are in the still region
   are also recorded in s_sr, which lasts as long as the still region's entries (s_nvst_gen), each strip's entry
   pointing at its record (s_nvst.srec); in a later picture, the first strip of such a run found in the still region
   (its piece's sampled bytes the same: nvs_check, the entry's fp) has the strips after it taken from that record as
   lr_replay takes a later pass's (the same checks: the halves' most vertices, the block's room, the 64th call, the
   piece's words), noted as this picture's strips (s_nvid, s_lr) so that the later passes still find them.
   IW_NV_SREPLAY=0: not; IW_AB=srep (the third mask's bit 20): not by turns. ---- */
#define SR_POOL 16384u
static LrRec s_sr[SR_POOL];
static uint32_t s_sr_n, s_sr_gen, s_sr_cur = ~0u;
static const uint32_t *s_sr_base;
static int s_sr_on = -1;
volatile uint32_t g_sr_strips, g_sr_verts, g_sr_runs, g_sr_recorded;   /* (the report) */
volatile uint32_t g_sr_why[5];   /* (a still strip not followed by its record's: the last of its run, the replay's checks,
                                    a recording run open, never recorded, its record unlike) */
static inline int sr_on(void) {
    if (__builtin_expect(s_sr_on < 0, 0)) {
        s_sr_on = !(getenv("IW_NV_SREPLAY") && atoi(getenv("IW_NV_SREPLAY")) == 0);
        rt_log("VU1: the still pieces' strips %s", s_sr_on ? "recorded across pictures and taken from the record after a run's first (IW_NV_SREPLAY=0: walked in every picture)" :
               "walked in every picture (IW_NV_SREPLAY=0)");
    }
    extern volatile uint32_t g_ab_mask3;
    return s_sr_on && !(g_ab_mask3 & (1u << 20));
}
static void sr_run_end(void) {
    if (s_sr_cur == ~0u)
        return;
    for (uint32_t k = s_sr_cur; k < s_sr_n; k++)
        s_sr[k].last = s_sr_n - 1;
    s_sr_cur = ~0u;
}
void GsVu1_LeanRunEnd(void) {
    sr_run_end();
    if (s_lr_cur == ~0u)
        return;
    for (uint32_t k = s_lr_cur; k < s_lr_n; k++)
        s_lr[k].last = s_lr_n - 1;
    s_lr_cur = ~0u;
}
/* (lr_replay_ from s_sr) the strips just taken from a still piece's record, as this picture's: each in s_nvid (its
   vertices' id, for the later passes' references) and in this picture's records (s_lr, the run going on) */
static void sr_note_replayed(const uint32_t *base, const LrRec *r, uint32_t took) {
    for (uint32_t k = 0; k < took; k++) {
        const uint32_t *d = base + r[k].pos;
        const uint8_t *raw = (const uint8_t *)d + 16;
        uint32_t n = r[k].st & 0x7FFFu, q1 = (r[k].st >> 15) & 1u;
        uint32_t h = (uint32_t)(((uintptr_t)raw >> 4) * 2654435761u) >> 20, slot = ~0u;
        for (uint32_t j = 0; j < 8; j++) {
            uint32_t i = (h + j) & (NV_IDTAB - 1);
            if (s_nvid[i].gen != s_nv_gen || (s_nvid[i].p == raw && s_nvid[i].n == n)) {
                slot = i;
                break;
            }
        }
        if (slot == ~0u || !gs_src_stable(raw, 48u * n))
            continue;
        s_nvid[slot].gen = s_nv_gen;
        s_nvid[slot].p = raw;
        s_nvid[slot].n = n;
        s_nvid[slot].id = 0x80000000u | q1 << 30 | r[k].stx;
        s_nvid[slot].rec = ~0u;
        if (s_lr_n >= LR_POOL)
            continue;
        uint32_t i = s_lr_n++;
        if (s_lr_cur == ~0u || d < s_lr_base) {
            s_lr_cur = i;
            s_lr_base = d;
        }
        s_lr[i].st = r[k].st;
        s_lr[i].stx = r[k].stx;
        s_lr[i].pos = (uint32_t)(d - s_lr_base);
        s_lr[i].endw = r[k].endw;
        s_lr[i].last = ~0u;
        s_nvid[slot].rec = i;
    }
}
/* the strips after the recorded one at e (data: its data, room: the piece's words left from there) taken from its run's
   record as NativeLean would take them; the words from data to go on by (0: none taken) */
static void sr_note_replayed(const uint32_t *base, const LrRec *r, uint32_t took);
static __attribute__((noinline)) uint32_t lr_replay_(const LrRec *const s_lr_, const uint32_t *data, uint32_t e, uint32_t room, int still) {
#define s_lr s_lr_   /* (build 228: this picture's records, or the still pieces' across pictures, s_sr) */
    extern volatile uint32_t g_perf_vu1_calls;
    uint32_t last = s_lr[e].last, calls = g_perf_vu1_calls;
    uint32_t lim = (calls & 63u) ? 64u - (calls & 63u) : 0u;   /* (NativeLean leaves every 64th call to the full path) */
    if (last == ~0u || last <= e || !lim || sRecDirty)
        return 0;
    if (lim > last - e)
        lim = last - e;
    if (lim > NV_MAXS - s_nv.ns)
        lim = NV_MAXS - s_nv.ns;
    /* (the halves the strips take by turns: TOPS before each call S0, S1, S0, ... as call_tops leaves it) */
    const uint32_t top0 = vu.top, itop0 = vu.itop, s0 = vu.tops, d0 = vu.dbf, base = vu.base, ofst = vu.ofst;
    const uint32_t s1 = d0 ? base : base + ofst;
    if (s0 != (d0 ? base + ofst : base))
        return 0;   /* (BASE written since the last OFFSET: the turns not yet S0, S1, S0) */
    const uint32_t ta0 = s0 & 0x3FFu, ta1 = s1 & 0x3FFu;
    const uint32_t mx0 = s_lean_top[0] == ta0 ? s_lean_maxn[0] : s_lean_top[1] == ta0 ? s_lean_maxn[1] : 0u;
    const uint32_t mx1 = s_lean_top[0] == ta1 ? s_lean_maxn[0] : s_lean_top[1] == ta1 ? s_lean_maxn[1] : 0u;
    const uint32_t pe = s_lr[e].pos, vroom = NV_MAXV - s_nv.n, endlim = room + pe;
    if (((ta0 + 205u) & 0x3FFu) - 72u <= 2u || ((ta1 + 205u) & 0x3FFu) - 72u <= 2u)
        return 0;   /* (a GIF tag over M72-M74, which the strips read: the walk's) */
    uint8_t *const mem = vu.mem;
    const uint32_t mxs[2] = {mx0, mx1}, tas[2] = {ta0, ta1};
    uint8_t *const tagp[2] = {mem + ((ta0 + 205u) & 0x3FFu) * 16u, mem + ((ta1 + 205u) & 0x3FFu) * 16u};
    uint32_t tg[4], tl[4];   /* (the vd_'s two quadwords, as NativeLean writes them: the tag M74 with the count first, the tail M72) */
    memcpy(tg, mem + 74u * 16u, 16);
    memcpy(tl, mem + 72u * 16u, 16);
    uint32_t *st = &s_nv.st[s_nv.ns], *stx = &s_nv.stx[s_nv.ns];
    uint32_t took = 0, v = 0;
    const typeof(s_lr[0]) *r = &s_lr[e + 1];
    for (; took < lim; took++, r++) {
        const uint32_t h = took & 1u, w = r->st, n = w & 0x7FFFu, tb = (tas[h] + 206u + 3u * n) & 0x3FFu;
        if (n - 1u >= mxs[h] || v + n > vroom || r->pos + r->endw > endlim || tb - 72u <= 2u)
            break;   /* (a tail over M72-M74: the walk's from there) */
        tg[0] = n;
        memcpy(tagp[h], tg, 16);
        memcpy(mem + tb * 16u, tl, 16);
        st[took] = w;
        stx[took] = r->stx;
        v += n;
    }
    if (!took)
        return 0;
    /* (the VU's registers as the calls leave them, and the last strip's as they were before its call, for the flush) */
    const uint32_t odd = took & 1u;
    const typeof(s_lr[0]) *lr = &s_lr[e + took];
    uint32_t ln = lr->st & 0x7FFFu;
    s_lean_last.data = data + (lr->pos - pe); s_lean_last.cnt = 1u + 3u * ln; s_lean_last.n = ln;
    s_lean_last.top = took >= 2 ? (odd ? s1 : s0) : top0;   /* (the TOPS before the call before) */
    s_lean_last.itop = took >= 2 ? vu.itops : itop0;
    s_lean_last.tops = odd ? s0 : s1;
    s_lean_last.dbf = odd ? d0 : !d0;
    vu.top = odd ? s0 : s1;
    vu.itop = vu.itops;
    vu.tops = odd ? s1 : s0;
    vu.dbf = odd ? !d0 : d0;
    s_nv.ns += took;
    s_nv.n += v;
    g_perf_vu1_calls = calls + took;
    s_lean_k += took;
    s_lean_v += v;
    if (still) {   /* (a strip's first time in the picture, from the still region: as nv_strip_dir counts it) */
        sNvDirect += took;
        sNvDirVerts += v;
        g_nvst_hits += took;
        g_nvst_hit_verts += v;
        g_sr_strips += took;
        g_sr_verts += v;
        g_sr_runs++;
        sr_note_replayed(data - pe, &s_lr[e + 1], took);
    } else {
        sNvRefs += took;
        sNvRefVerts += v;
        g_lr_strips += took;
        g_lr_verts += v;
        g_lr_runs++;
    }
    return lr->pos - pe + lr->endw;
#undef s_lr
}
static inline uint32_t lr_replay(const uint32_t *data, uint32_t e, uint32_t room) { return lr_replay_(s_lr, data, e, room, 0); }
/* (NativeLean) the strip just put: recorded, or the strips after it taken from the record; the words to go on by */
static inline uint32_t lr_after(const uint32_t *data, uint32_t endw, uint32_t room) {
    extern volatile uint32_t g_ab_mask3;
    if (__builtin_expect(s_lr_on < 0, 0)) {
        s_lr_on = !(getenv("IW_NV_REPLAY") && atoi(getenv("IW_NV_REPLAY")) == 0);
        rt_log("VU1: a mesh's later passes %s", s_lr_on ? "take their lean strips from the first's record (IW_NV_REPLAY=0: walked)" :
               "walk their strips (IW_NV_REPLAY=0)");
    }
    if (!s_lr_on || !s_nv.direct || (g_ab_mask3 & 256u)) {
        GsVu1_LeanRunEnd();
        return endw;
    }
    if (s_lr_gen != s_nv_gen) {   /* (a new picture: the records of the last one go) */
        s_lr_gen = s_nv_gen;
        s_lr_n = 0;
        s_lr_cur = ~0u;
    }
    uint32_t e = g_nv_rec;
    if (g_nv_lastref && e < s_lr_n) {
        GsVu1_LeanRunEnd();
        uint32_t adv = lr_replay(data, e, room);
        return adv ? adv : endw;
    }
    if (!g_nv_remem || e != ~0u || s_lr_n >= LR_POOL) {   /* (not one to record: the run's record ends here) */
        GsVu1_LeanRunEnd();
        return endw;
    }
    uint32_t i = s_lr_n++;
    if (s_lr_cur == ~0u || data < s_lr_base) {
        s_lr_cur = i;
        s_lr_base = data;
    }
    const uint32_t st = s_nv.st[s_nv.ns - 1], stx = s_nv.stx[s_nv.ns - 1];
    s_lr[i].st = st;
    s_lr[i].stx = stx;
    s_lr[i].pos = (uint32_t)(data - s_lr_base);
    s_lr[i].endw = endw;
    s_lr[i].last = ~0u;
    s_nvid[g_nv_slot].rec = i;
    {   /* (build 228) a still strip: the strips after it from its run's record of an earlier picture, or it recorded */
        const uint32_t ss = g_nv_still_slot;
        if (ss == ~0u || !sr_on()) {
            sr_run_end();
            return endw;
        }
        if (s_sr_gen != s_nvst_gen) {   /* (the still region emptied since: its records go with it) */
            s_sr_gen = s_nvst_gen;
            s_sr_n = 0;
            s_sr_cur = ~0u;
        }
        const uint32_t se = s_nvst[ss].srec;
        if (se < s_sr_n && s_sr[se].st == st && s_sr[se].stx == stx && s_sr[se].endw == endw) {
            if (s_sr_cur == ~0u) {
                uint32_t adv = lr_replay_(s_sr, data, se, room, 1);
                if (!adv)
                    g_sr_why[s_sr[se].last == ~0u || s_sr[se].last <= se ? 0 : 1]++;
                return adv ? adv : endw;
            }
            g_sr_why[2]++;   /* (its record matches, but a recording run is open) */
        } else
            g_sr_why[se == ~0u ? 3 : 4]++;   /* (never recorded / its record unlike) */
        if (s_sr_n >= SR_POOL) {
            sr_run_end();
            return endw;
        }
        uint32_t k = s_sr_n++;
        if (s_sr_cur == ~0u || data < s_sr_base) {
            s_sr_cur = k;
            s_sr_base = data;
        }
        s_sr[k].st = st;
        s_sr[k].stx = stx;
        s_sr[k].pos = (uint32_t)(data - s_sr_base);
        s_sr[k].endw = endw;
        s_sr[k].last = ~0u;
        s_nvst[ss].srec = k;
        g_sr_recorded++;
    }
    return endw;
}
/* (gs_core.c's run of strips) the strip at data, its codes ending endw words on, the piece's words from data room: 0 not
   taken, else the words from data to go on by (past it, or past the later strips taken from a record) */
uint32_t GsVu1_NativeLean(const uint32_t *data, uint32_t num, uint32_t endw, uint32_t room) {
    extern volatile uint32_t g_perf_vu1_calls;
    if (__builtin_expect(s_lean_on < 0, 0)) {
        s_lean_on = !(getenv("IW_NV_LEAN") && atoi(getenv("IW_NV_LEAN")) == 0);
        rt_log("VU1: a native pass's strips %s", s_lean_on ? "taken without their programs' checks after the first (IW_NV_LEAN=0: each checked)" :
               "each checked by its program (IW_NV_LEAN=0)");
    }
    extern volatile uint32_t g_ab_mask3;
#ifdef IW_PC_DEBUG
    extern uint64_t g_lean_rej[8];
#define LREJ(k) (g_lean_rej[k]++)
#else
#define LREJ(k) ((void)0)
#endif
    if (!s_lean_on || (g_ab_mask3 & 4u) || !(g_perf_vu1_calls & 63) || sRecDirty) {
        LREJ(1);
        return 0;
    }
    uint32_t n = data[1] & 0xFFFFu, cnt = num ? num : 256, top = vu.tops & 0x3FFu;
    if (!s_lean_np && (cnt != 1u + 3u * n || !lean_from_hint(n, top))) {
        LREJ(0);
        return 0;
    }
    int k = s_lean_top[0] == top ? 0 : s_lean_top[1] == top ? 1 : -1;
    if (k < 0 || n < 1 || n > s_lean_maxn[k] || cnt != 1u + 3u * n || s_nv.n + n > NV_MAXV || s_nv.ns >= NV_MAXS ||
        sNatAt[vu.pc & 0x7FF] != (int)(s_lean_np - gVu1Native)) {
        LREJ(k < 0 ? 2 : n > s_lean_maxn[k] ? 3 : s_nv.n + n > NV_MAXV || s_nv.ns >= NV_MAXS ? 4 : 5);
        return 0;
    }
    s_lean_last.data = data; s_lean_last.cnt = cnt; s_lean_last.n = n;
    s_lean_last.top = vu.top; s_lean_last.itop = vu.itop; s_lean_last.tops = vu.tops; s_lean_last.dbf = vu.dbf;
    s_lean_owed = 1;
    call_tops();
    {   /* (the vd_'s two quadwords of VU memory: the GIF tag, M74 with the count in its first word, and the tail, M72) */
        uint8_t *tag = vu.mem + ((top + 205u) & 0x3FFu) * 16u, *tail = vu.mem + ((top + 206u + 3u * n) & 0x3FFu) * 16u;
        memcpy(tag, vu.mem + 74u * 16u, 16);
        uint32_t w0 = n & 0xFFFFu;   /* (VSETU: the whole first word) */
        memcpy(tag, &w0, 4);
        memcpy(tail, vu.mem + 72u * 16u, 16);
    }
    nv_strip_put((const uint8_t *)data + 16, n);
    g_perf_vu1_calls++;
    s_lean_k++;
    s_lean_v += n;
    return lr_after(data, endw, room);
}
int GsVu1_NativeNext(const uint32_t *data, uint32_t num) {
    extern volatile uint32_t g_perf_vu1_calls;
    if (g_hv_co_open != 2 || !(g_perf_vu1_calls & 63) || sRecDirty)
        return 0;
    int i = sNatAt[vu.pc & 0x7FF];
    if (i < 0)
        return 0;
    const VuNativeProg *np = &gVu1Native[i];
    uint32_t cnt = num ? num : 256, n = data[1] & 0xFFFFu;
    if (np->hash != s_nv.np->hash || !np->dfn || n < 1 || n > 96 || (vu.tops & 0x3FF) + cnt > 0x400u || s_nv.n + n > NV_MAXV ||
        s_nv.ns >= NV_MAXS || !nv_want() || !gs_vif_src_ok(data, (cnt + 16u) * 16u))
        return 0;
    uint32_t top0 = vu.top, itop0 = vu.itop, tops0 = vu.tops, dbf0 = vu.dbf;
    uint8_t was = g_draw_where;
    call_tops();
    sVsCur = VSTAT_N - 1;
    static VuJob jd;
    g_draw_where = DRW_HFP;
    uint32_t r = np->dfn(&jd, (const uint8_t *)data, cnt);
    if (r == 0 || r == 0xFFFFFFFFu) {
        vu.top = top0; vu.itop = itop0; vu.tops = tops0; vu.dbf = dbf0;
        g_draw_where = was;
        return 0;
    }
    g_draw_where = DRW_HFPPOST;
    uint32_t top = vu.top & 0x3FF, flags = hv_flags(r) & (HV_CULL | HV_STU), ka = (top + np->hkick) & 0x3FF, tat = 0, tlen = 0;
    if (flags == s_nv.flags && nv_same_tag(&vu.mem[ka * 16], s_nv.tag) && (lo_eop(s_nv.tag) || co_block_ok(ka, n, &tat, &tlen))) {
        nv_lean_note(np, top, n);
        nv_strip_put((const uint8_t *)data + 16, n);
#ifdef IW_PC_DEBUG
        { extern uint64_t g_nn_ref[2]; g_nn_ref[g_nv_lastref ? 1 : 0]++; }
#endif
        if (tlen)
            qcopy(s_nv.tail, &vu.mem[tat], tlen / 16);
        s_nv.tail_len = tlen;
        sStatKicks++;
        sKickInline++;
        sNvBatches++;
        sNvRun++;
        sNvVerts += n;
        sHfpCalls++;
        vu.pc = r & 0x7FF;
    } else
        nv_take(np, native_kind(np), r, (const uint8_t *)data, n, &jd);
    g_perf_vu1_calls++;
    sNatLast = i & 255;
    sNatPCalls[i & 255]++;
    sNatPVerts[i & 255] += n;
    sNatCalls++;
    sVsCalls[VSTAT_N - 3]++;
    sDsrcBatches++;
    sStripBatches++;
    g_draw_where = was;
    return 1;
}

/* (gs_core.c's run of strips) the next batch of a run whose first went through GsVu1_UnpackCont just before, nothing
   between them but NOPs: the checks that hold for the whole run (the settings, the VIF's mode, the picture skip,
   the compiled programs' state, no worker) are that batch's; 0: not taken, nothing changed */
int GsVu1_StripNext(const uint32_t *data, uint32_t num, uint32_t imm) {
    extern volatile uint32_t g_perf_vu1_calls;
    (void)imm;
    if (__builtin_expect(s_strip_lean < 0, 0)) {   /* (IW_STRIP_LEAN=0: the run's batches through hfp_call_x) */
        const char *e = getenv("IW_STRIP_LEAN");
        s_strip_lean = !(e && atoi(e) == 0);
    }
    if (!(g_perf_vu1_calls & 63) || sRecDirty)
        return 0;
    uint32_t pc = vu.pc;
    int i = sNatAt[pc & 0x7FF];
    if (i < 0)
        return 0;
    const VuNativeProg *np = &gVu1Native[i];
    uint32_t cnt = num ? num : 256, top = vu.tops & 0x3FF;
    if (!np->hfn || !np->dfn || top + cnt > 0x400u || !gs_vif_src_ok(data, (cnt + 16u) * 16u))
        return 0;
#ifdef IW_PC_DEBUG
    if (s_dsrc_chk)
        return 0;
#endif
    uint32_t top0 = vu.top, itop0 = vu.itop, tops0 = vu.tops, dbf0 = vu.dbf, nv = data[1] & 0xFFFFu;
    uint8_t was = g_draw_where;
    call_tops();
    g_draw_where = DRW_VU;
    sVsCur = VSTAT_N - 1;
    int k = -1;
    if (g_hv_co_open == 1 && s_co.np == np && s_strip_lean && hv_co_want())
        k = hfp_strip_append(np, (const uint8_t *)data, cnt);
    if (k < 0) {
        g_nv_inrun = 1;
        k = hfp_call_x(np, (const uint8_t *)data, cnt);
        g_nv_inrun = 0;
    }
    if (k) {
        g_perf_vu1_calls++;
        sNatLast = i & 255;
        sNatPCalls[i & 255]++;
        sNatPVerts[i & 255] += nv;
        sNatCalls++;
        sVsCalls[VSTAT_N - 3]++;
        sDsrcBatches++;
        sStripBatches++;
        g_draw_where = was;
        return 1;
    }
    vu.top = top0; vu.itop = itop0; vu.tops = tops0; vu.dbf = dbf0; vu.pc = pc;
    g_draw_where = was;
    return 0;
}

uint64_t rt_now_us(void);
void GsVu1_Call(int addr) {
    vu.top = vu.tops;
    vu.itop = vu.itops;
    if (vu.dbf) {
        vu.tops = vu.base;
        vu.dbf = 0;
    } else {
        vu.tops = vu.base + vu.ofst;
        vu.dbf = 1;
    }
    if (gPortResim || gVuSkipFrame) {
        /* A frame that is skipped (gs.c: the draw or GS thread is behind) or only being re-run (rollback, an online session's silent start-up): the program is not
           run. A vertex program's whole output is primitives for the GS, none of which would be drawn; what a
           later frame's programs need (their code, the data unpacked for them, the registers above) is kept up
           by the rest of the list, which is still walked. */
        return;
    }
    static int envDump = -2, envCalls = -1;
    if (envDump == -2) {
        envDump = getenv("BT3_VU_DUMP") ? atoi(getenv("BT3_VU_DUMP")) : -1;
        envCalls = getenv("BT3_VU_CALLS") != NULL;
    }
    {   /* (a batch continuation whose program has a fast-path loop, the worker off: straight to it, as the way below
           comes to it through nat_call, its checks once a batch less; one call in 64 still goes that way, timed;
           IW_AB=vcall: the way below by turns) */
        extern volatile uint32_t g_perf_vu1_calls, g_ab_mask2;
        extern int g_vu_wk_mode;
        extern volatile int g_vu_wk_active;
        static int pcdbg = -1;
        if (pcdbg < 0) {
            pcdbg = 0;
#ifdef IW_PC_DEBUG
            pcdbg = getenv("IW_VU_NATIVE_CHECK") || getenv("IW_VU_POISON") || getenv("IW_VU_NATIVE_STATS") || getenv("IW_HFP_STATS");
#endif
        }
        if (addr < 0 && envDump < 0 && !envCalls && sNatOn > 0 && sRecOn > 0 && !sRecDirty && g_vu_hfp > 0 && !pcdbg &&
            (g_perf_vu1_calls & 63) && !(g_vu_wk_mode && g_vu_wk_active) && !(g_ab_mask2 & 262144u)) {
            int i = sNatAt[vu.pc & 0x7FF];
            if (i >= 0 && gVu1Native[i].hfn) {
                uint32_t nv = vu.mem[(vu.top & 0x3FF) * 16 + 4] | (uint32_t)vu.mem[(vu.top & 0x3FF) * 16 + 5] << 8;
                sVsCur = VSTAT_N - 1;
                if (hfp_call(&gVu1Native[i])) {
                    g_perf_vu1_calls++;
                    sNatLast = i & 255;
                    sNatPCalls[i & 255]++;
                    sNatPVerts[i & 255] += nv;
                    sNatCalls++;
                    sVsCalls[VSTAT_N - 3]++;
                    return;
                }
            }
        }
    }
    if (envDump >= 0 && (int)gGsFrame == envDump && sProgSize == 127) {
        static int shown;
        if (shown < 3 && addr < 0) {
            uint32_t q, w[4];
            float f[4];
            shown++;
            fprintf(stderr, "vu1 dump: program %u, MSCNT, top %u, itop %u\n", sProgSize, vu.top, vu.itop);
            for (q = 0; q < 24; q++) {
                memcpy(w, &vu.mem[q * 16], 16); memcpy(f, w, 16);
                fprintf(stderr, "  const %2u: %08x %08x %08x %08x  %10.4g %10.4g %10.4g %10.4g\n", q, w[0], w[1], w[2], w[3], f[0], f[1], f[2], f[3]);
            }
            for (q = 0; q < 11; q++) {
                memcpy(w, &vu.mem[((vu.top + q) & 0x3FF) * 16], 16); memcpy(f, w, 16);
                fprintf(stderr, "  top+%2u: %08x %08x %08x %08x  %10.4g %10.4g %10.4g %10.4g\n", q, w[0], w[1], w[2], w[3], f[0], f[1], f[2], f[3]);
            }
        }
    }
    if (envCalls) { /* which entry addresses each program is called with (-1 = MSCNT) */
        static struct { unsigned size; int addr; unsigned n; } seen[64];
        static unsigned total;
        int k;
        for (k = 0; k < 63 && seen[k].n != 0 && !(seen[k].size == sProgSize && seen[k].addr == addr); k++) {
        }
        seen[k].size = sProgSize;
        seen[k].addr = addr;
        seen[k].n++;
        if (++total % 20000 == 0) {
            for (k = 0; k < 64 && seen[k].n != 0; k++) {
                fprintf(stderr, "vucalls: program of %u instructions, entry %d: %u calls\n", seen[k].size, seen[k].addr, seen[k].n);
            }
        }
    }
    if (sProgSize == 399 && 0 && GsGpu_Enabled()) {
        if (addr >= 0) {          /* MSCALF 0: constants only */
            sP4Batches = 0;
            sHle++;
            return;
        }
        if (sP4Batches++ == 0) {  /* the object header: only the clipper used it */
            sHle++;
            return;
        }
        if (hle_program4()) {
            sHle++;
            return;
        }
        /* a batch the shader path cannot take: the interpreter needs the state the skipped calls would have left */
        run(0);
        vu.pc = 21;
    }
    if (sProgSize == 451 && 0 && GsGpu_Enabled()) {
        if (addr >= 0) {          /* MSCALF 0: constants to registers only */
            sP6Batches = 0;
            sHle++;
            return;
        }
        if (sP6Batches++ == 0 || hle_program6()) { /* the first MSCNT: the fan tag, only the clipper uses it */
            sHle++;
            return;
        }
        /* a batch the shader path cannot take (fewer than 3 vertices): nothing to draw either */
        sHle++;
        return;
    }
    if ((sProgSize == 94 || sProgSize == 104) && 0 && GsGpu_Enabled()) {
        /* MSCALF 0 only loads registers; every MSCNT is one batch */
        if (addr >= 0 || hle_program78(sProgSize == 94 ? 3 : 4)) {
            sHle++;
            return;
        }
        run(0); /* a batch the shader path cannot take: give the interpreter the registers the setup loads */
        vu.pc = sProgSize == 94 ? 15 : 52;
    }
    if ((sProgSize == 99 || sProgSize == 101) && 0 && GsGpu_Enabled()) {
        /* MSCALF 0 only loads registers; every MSCNT is one batch */
        if (addr >= 0 || hle_program2()) {
            sHle++;
            return;
        }
        run(0); /* a batch the shader path cannot take: give the interpreter the registers the setup loads */
        vu.pc = 16;
    }
    if (sProgSize == 124 && 0 && GsGpu_Enabled()) {
        /* MSCALF 0 only loads registers; every MSCNT is one batch */
        if (addr >= 0 || hle_program1()) {
            sHle++;
            return;
        }
        run(0);
        vu.pc = 15;
    }
    if (sProgSize == 127 && 0 && GsGpu_Enabled()) {
        /* MSCALF 0 only prepares derived constants (the shader derives them itself); every MSCNT is one batch */
        if (addr >= 0 || hle_program0()) {
            sHle++;
            return;
        }
    }
    {
        extern volatile int g_perf_where;
        extern volatile uint64_t g_perf_vu1_us;
        extern int g_gs_threaded;
        int was = g_perf_where;
        if (!g_gs_threaded)
            g_perf_where = 2;   /* PERF_VU1 */
        extern volatile uint32_t g_perf_vu1_calls;
        int timed = (g_perf_vu1_calls++ & 63) == 0;   /* (one in 64 timed) */
        uint64_t t0 = timed ? rt_now_us() : 0;
        sVsCur = VSTAT_N - 1;
        if (nat_call(addr < 0 ? vu.pc : (uint32_t)addr)) {
            sVsCalls[VSTAT_N - 3]++;
            if (timed) {
                uint64_t dt = (rt_now_us() - t0) * 64;
                g_perf_vu1_us += dt;
                sVsUs[VSTAT_N - 3] += dt;
                if (sNatLast >= 0) sNatPUs[sNatLast] += dt;
            }
            if (!g_gs_threaded)
                g_perf_where = was;
            return;
        }
        vu_wk_drain();
        g_draw_where = DRW_VUFN;
        int r = rec_call(addr < 0 ? vu.pc : (uint32_t)addr);
        g_draw_where = DRW_VU;
        if (r == 0) {
            run(addr < 0 ? vu.pc : (uint32_t)addr);
        } else if (r & 0x10000) {
            run((uint32_t)r & 0x7FF);
        }
        sVsCalls[sVsCur]++;
        if (timed) {
            uint64_t dt = (rt_now_us() - t0) * 64;
            g_perf_vu1_us += dt;
            sVsUs[sVsCur] += dt;
        }
        if (!g_gs_threaded)
            g_perf_where = was;
    }
}

/* the native batch loops four periods at a time (tools/vu/vusoa.py) or one vertex at a time: IW_VU_SOA=1 / 0;
   2 (the Vita's default for now): each perf report period the other way, for comparing the two on the device */
int g_vu_soa = 1;
static int sSoaMode = -1;

/* the perf report's vu1 line: the programs that took the most time since the last report */
int gs_dma_report_toggle(int toggle);
int gs_gq_report_toggle(void);
int gs_dq_report_toggle(void);
extern void plat_ab_apply(uint32_t mask2);
int GsVu1_Report(char *buf, int n, double secs) {
    if (sSoaMode < 0) {
        const char *e = getenv("IW_VU_SOA");
#ifdef PLATFORM_VITA
        sSoaMode = e ? atoi(e) : 1;
#else
        sSoaMode = e ? atoi(e) : 1;
#endif
        g_vu_soa = sSoaMode != 0;
    }
    static unsigned period;
    period++;
    /* (with the fast path on and off by turns too: the DMA way changes every other period, the four combinations) */
    int dma_was = gs_dma_report_toggle(sHfpMode != 2 || !(period & 1));
    int gq_was = gs_gq_report_toggle();
    int dq_was = gs_dq_report_toggle();
    int soa_was = g_vu_soa, hfp_was = g_vu_hfp > 0;
    /* IW_AB=name: that feature off every other period (gqpf: the GS queue's prefetch, vifpf: the VIF data's, tokens:
       upload tokens, bake: sprites' boxes baked, tail: a fast-path batch's last vertices (fewer than four) through the
       four at a time loop), for the comparison in one run */
    extern volatile uint32_t g_ab_mask;
    static int ab_bit = -1;
    static uint32_t ab_bit2, ab_bit3;
    if (ab_bit < 0) {
        const char *e = getenv("IW_AB");
        static const char *const names[] = {"gqpf", "vifpf", "tokens", "bake", "tail", "l2pf", "dtail", "l2seq", "picskip", "upld", "skinpf", "evb", "tailkb", "dasync", "dearly", "dshadow", "dmix", "dqpf", "dpoll", "pace", "dgap", "l2dd", "vsig", "upc", "rbrect", "rbfast", "dfrac", "dahead", "skinpar", "vbdmac", "adxm", "mixpf"};
        ab_bit = 0;
        for (int k = 0; e && k < 32; k++)
            if (!strcmp(e, names[k])) ab_bit = (int)(1u << k);
        static const char *const names2[] = {"dmah", "gs0", "gsalone", "gsswap", "hvaos", "vifpf2", "rbgpu", "mdrop", "masync", "mdec", "meven", "mwait", "vifnext", "shstill", "vlazy", "vmpgpf", "gssig", "kinl", "vcall", "mip", "date3", "hoist", "scull", "hvmerge", "qw1", "hvco", "vdsrc", "dsend", "strip", "gsmall", "vfused", "native"};   /* (g_ab_mask2) */
        for (int k = 0; e && k < (int)(sizeof names2 / sizeof names2[0]); k++)
            if (!strcmp(e, names2[k])) ab_bit2 = 1u << k;
        static const char *const names3[] = {"nvdir", "deven", "nvlean", "flip", "pkdual", "nvstill", "gscan", "refpf", "lrep", "lhint", "zbias", "skasync", "ska", "defer", "meshpk",
                                             "placedpf", "idiom", "ixr", "stagef", "hoistp", "srep", "pfhalf", "mixseq", "fppf", "picmemo", "sparse"};   /* (g_ab_mask3, build 208; flip 209, pkdual / nvstill 210, gscan / refpf / lrep 211, lhint 212, zbias 214, skasync 217, ska 218, defer 219, meshpk 220, placedpf / idiom 222, ixr 225, stagef / hoistp 227, srep 228, pfhalf / mixseq / fppf 230, picmemo 235, sparse 236) */
        for (int k = 0; e && k < (int)(sizeof names3 / sizeof names3[0]); k++)
            if (!strcmp(e, names3[k])) ab_bit3 = 1u << k;
    }
    extern volatile uint32_t g_ab_mask3, g_ab_pic_bit3, g_ab_pic_bit1;
    static int ab_pic = -1;   /* (build 229, IW_AB_PIC=1: a third-mask A/B flipped by the draw thread each drawn picture,
                                 each half's draw time apart in the "draw:" line: the periods' own swing, 12-32 ms in a
                                 fight, hid ~1 ms effects; build 230: the first mask's too, e.g. mixpf) */
    if (ab_pic < 0) {
        ab_pic = getenv("IW_AB_PIC") && atoi(getenv("IW_AB_PIC"));
        if (ab_pic && ab_bit3)
            g_ab_pic_bit3 = ab_bit3;
        if (ab_pic && ab_bit != 0 && ab_bit != -1)   /* (bit 31, mixpf, is a negative int: build 230 missed it with > 0) */
            g_ab_pic_bit1 = (uint32_t)ab_bit;
    }
    if (ab_bit3 && !ab_pic)
        g_ab_mask3 ^= ab_bit3;
    extern volatile uint32_t g_ab_mask2;
    uint32_t ab_was = g_ab_mask, ab_was2 = g_ab_mask2;
    if (ab_bit && !ab_pic)
        g_ab_mask ^= (uint32_t)ab_bit;
    if (ab_bit2) {
        g_ab_mask2 ^= ab_bit2;
        plat_ab_apply(g_ab_mask2);
    }
    if (sSoaMode == 2)
        g_vu_soa = !g_vu_soa;
    if (sHfpMode == 2)
        g_vu_hfp = !g_vu_hfp;
    extern int g_vu_wk_mode;
    extern volatile int g_vu_wk_active;
    int wk_was = g_vu_wk_active;
    if (g_vu_wk_mode == 2)
        g_vu_wk_active = !g_vu_wk_active;   /* (the jobs posted finish as they are; the next batches go the other way) */
    static unsigned hf0, hp0;
    unsigned hfc = sHfpCalls - hf0, hpc = sHfpPosted - hp0;
    hf0 = sHfpCalls;
    hp0 = sHfpPosted;
    static uint64_t un0;
    double unms = (double)(sUnpackUs - un0) / 1000.0 / secs;
    un0 = sUnpackUs;
    static uint32_t c0[VSTAT_N], q0[VSTAT_N];
    static uint64_t u0[VSTAT_N];
    uint32_t dc[VSTAT_N], dq[VSTAT_N];
    uint64_t du[VSTAT_N], total = 0;
    for (int i = 0; i < VSTAT_N; i++) {
        uint32_t c = sVsCalls[i], q = sVsKickQw[i];
        uint64_t u = sVsUs[i];
        dc[i] = c - c0[i]; dq[i] = q - q0[i]; du[i] = u - u0[i];
        c0[i] = c; q0[i] = q; u0[i] = u;
        total += du[i];
    }
    if (!total)
        return 0;
    static unsigned up0, us0, mh0, mm0;
    int len = snprintf(buf, (size_t)n, "vu1: %.1f ms/s in programs, %.1f in unpacks (%s, homogeneous fast path %s: %.0f batches/s, %.0f/s of them on the worker%s; VIF1 data %s; GS queue %d KB; draw queue %d KB; programs uploaded %.0f/s, %.0f/s the same again, matches %.0f/s from memory, %.0f/s worked out):", (double)total / 1000.0 / secs,
                       unms, soa_was ? "loops 4 vertices at a time" : "loops 1 vertex at a time", hfp_was ? "on" : "off", hfc / secs, hpc / secs, wk_was ? "" : " (off this period)",
                       dma_was == 3 ? "by reference, copied by the copier thread" : dma_was == 2 ? "by reference where the chain points (REF), copied otherwise" : dma_was ? "by reference" : "copied", gq_was, dq_was, (sUploads - up0) / secs, (sUploadsSame - us0) / secs,
                       (sMemoHits - mh0) / secs, (sMemoMiss - mm0) / secs);
    up0 = sUploads; us0 = sUploadsSame; mh0 = sMemoHits; mm0 = sMemoMiss;
    {   /* the match's and the uploads' memos, the compares, the pool, the strips, the batches read where they lie */
        static uint64_t cb0[4];
        if (len < n - 120)
            len += snprintf(buf + len, (size_t)(n - len), " [compared KB/s: uploads %.0f, match inside %.0f, partly %.0f, hashed %.0f]",
                            (double)(sCmpBytes[0] - cb0[0]) / 1024.0 / secs, (double)(sCmpBytes[1] - cb0[1]) / 1024.0 / secs,
                            (double)(sCmpBytes[2] - cb0[2]) / 1024.0 / secs, (double)(sCmpBytes[3] - cb0[3]) / 1024.0 / secs);
        memcpy(cb0, sCmpBytes, sizeof cb0);
        static unsigned um0, uc0;
        if (len < n - 90)
            len += snprintf(buf + len, (size_t)(n - len), " [uploads known from the game's image %.0f/s, %.0f/s from copies]",
                            (sUploadsMemo - um0) / secs, (sUploadsCopy - uc0) / secs);
        um0 = sUploadsMemo; uc0 = sUploadsCopy;
        static unsigned sh0, sm0, sn0, uh0, ph0, pm0;
        if (len < n - 200)
            len += snprintf(buf + len, (size_t)(n - len), " [matches by micro memory's state %.0f/s, worked out %.0f/s, no state %.0f/s; uploads there already %.0f/s, from the pool %.0f/s, put in it %.0f/s]",
                            (sSigHits - sh0) / secs, (sSigMiss - sm0) / secs, (sSigNone - sn0) / secs, (sUploadsHeld - uh0) / secs,
                            (sUpcHits - ph0) / secs, (sUpcMiss - pm0) / secs);
        sh0 = sSigHits; sm0 = sSigMiss; sn0 = sSigNone; uh0 = sUploadsHeld; ph0 = sUpcHits; pm0 = sUpcMiss;
        static unsigned lp0, ls0, lq0, ki0;
        if (len < n - 140)
            len += snprintf(buf + len, (size_t)(n - len), " [pieces left in the pool %.0f/s, copied in %.0f/s (%.0f times all); kicks put after their vertices %.0f/s]",
                            (sLzPut - lp0) / secs, (sLzSyncPieces - lq0) / secs, (sLzSync - ls0) / secs, (sKickInline - ki0) / secs);
        lp0 = sLzPut; ls0 = sLzSync; lq0 = sLzSyncPieces; ki0 = sKickInline;
        static unsigned co0, ck0;
        if (len < n - 80)
            len += snprintf(buf + len, (size_t)(n - len), " [strips run together: %.0f batches/s in %.0f blocks/s]", (sCoBatches - co0) / secs,
                            (sCoBlocks - ck0) / secs);
        co0 = sCoBatches; ck0 = sCoBlocks;
        static unsigned nb0, nk0, nv0, np0, ns0;
        static unsigned nr0, nd0, nw0;
        extern volatile uint32_t g_raw_waits, g_raw_wait_us;
        static uint32_t rw0, ru0;
        if (s_nv_on > 0)   /* (build 227: a line of its own) */
            rt_log("native: %.0f batches/s, %.0f vertices/s (%.0f/s of them references to a strip sent before in the picture, %.0f/s a strip's first time: %.0f/s of those copied into the raw ring, the rest from the still region or the arena), in %.0f blocks/s; %.0f/s not strips; "
                            "the ring waited for %.0f times/s, %.1f ms/s",
                            (sNvBatches - nb0) / secs, (sNvVerts - nv0) / secs, (sNvRefVerts - nr0) / secs, (sNvDirVerts - nd0) / secs, (sNvRawVerts - nw0) / secs, (sNvBlocks - nk0) / secs, (sNvPlain - np0) / secs,
                            (g_raw_waits - rw0) / secs, (g_raw_wait_us - ru0) / 1000.0 / secs);
        nb0 = sNvBatches; nk0 = sNvBlocks; nv0 = sNvVerts; np0 = sNvPlain; ns0 = sNvNoSrc; nr0 = sNvRefVerts; nd0 = sNvDirVerts; nw0 = sNvRawVerts;
        rw0 = g_raw_waits; ru0 = g_raw_wait_us;
        {   /* (build 210: the still strips) */
            static uint32_t sh0, sp0, se0;
            if (s_nvst_on > 0)   /* (a line of its own: the VU1 line is full) */
                rt_log("native: still strips: %.0f vertices/s drawn from the still region, %.0f/s copied there; %u K of it used, emptied %u times",
                       (g_nvst_hit_verts - sh0) / secs, (g_nvst_put_verts - sp0) / secs, gpu_still_used() >> 10, g_nvst_empties);
            sh0 = g_nvst_hit_verts; sp0 = g_nvst_put_verts; se0 = g_nvst_empties;
            static uint32_t lr0, lv0, ln0;   /* (build 211: the passes replayed) */
            if (s_lr_on > 0)
                rt_log("native: later passes: %.0f strips/s (%.0f vertices/s) taken from the first pass's record, in %.0f runs/s",
                       (g_lr_strips - lr0) / secs, (g_lr_verts - lv0) / secs, (g_lr_runs - ln0) / secs);
            lr0 = g_lr_strips; lv0 = g_lr_verts; ln0 = g_lr_runs;
            static uint32_t sr0, sv0, sn0, sc0;   /* (build 228: the still pieces' runs across pictures) */
            if (s_sr_on > 0)
                rt_log("native: still pieces: %.0f strips/s (%.0f vertices/s) taken from their runs' records of earlier pictures, in %.0f runs/s; %.0f strips/s recorded (%u in the pool)",
                       (g_sr_strips - sr0) / secs, (g_sr_verts - sv0) / secs, (g_sr_runs - sn0) / secs, (g_sr_recorded - sc0) / secs, s_sr_n);
            sr0 = g_sr_strips; sv0 = g_sr_verts; sn0 = g_sr_runs; sc0 = g_sr_recorded;
            static uint32_t kr0, kv0, kp0, kq0, ks0, ko0, km0;   /* (build 218: the skinned strips' arena) */
            extern volatile uint32_t g_skin_ska_off;
            if (s_ska_on > 0)
                rt_log("native: the characters' strips from the skinned strips' arena: %.0f/s (%.0f vertices/s), %.0f/s placed (%.0f vertices/s; %u K of %u K), "
                       "%.0f/s not written by the step's skinning yet (%.0f/s of them only past the first, middle and last vertices); the skinning's steps without a copy free %.0f/s; emptied %u times, %u placed again",
                       (g_ska_refs - kr0) / secs, (g_ska_ref_verts - kv0) / secs, (g_ska_placed - kp0) / secs, (g_ska_placed_verts - kq0) / secs,
                       s_ska_next >> 10, s_ska_cap >> 10, (g_ska_stale - ks0) / secs, (g_ska_stale_mid - km0) / secs, (g_skin_ska_off - ko0) / secs, g_ska_resets, g_ska_moved);
            kr0 = g_ska_refs; kv0 = g_ska_ref_verts; kp0 = g_ska_placed; kq0 = g_ska_placed_verts; ks0 = g_ska_stale; ko0 = g_skin_ska_off; km0 = g_ska_stale_mid;
        }
        static uint64_t db0, dr0, ds0;
        if (len < n - 120)
            len += snprintf(buf + len, (size_t)(n - len), " [batches read where their unpack has them: %.0f/s, %.0f/s refused; %.0f/s of them in runs of strips]",
                            (double)(sDsrcBatches - db0) / secs, (double)(sDsrcRefused - dr0) / secs, (double)(sStripBatches - ds0) / secs);
        db0 = sDsrcBatches; dr0 = sDsrcRefused; ds0 = sStripBatches;
        static uint64_t wc0, ww0, wn0, wv0;
        if (sWarmN != wn0 && len < n - 120)
            len += snprintf(buf + len, (size_t)(n - len), " [IW_VU_WARM: %.2f us a batch as it came, %.2f us again at once (%llu batches, %.1f vertices each)]",
                            (double)(sWarmCold - wc0) / (double)(sWarmN - wn0), (double)(sWarmWarm - ww0) / (double)(sWarmN - wn0),
                            (unsigned long long)(sWarmN - wn0), (double)(sWarmVerts - wv0) / (double)(sWarmN - wn0));
        wc0 = sWarmCold; ww0 = sWarmWarm; wn0 = sWarmN; wv0 = sWarmVerts;
    }
    for (int shown = 0; shown < 6 && len < n - 80; shown++) {
        int best = -1;
        for (int i = 0; i < VSTAT_N; i++)
            if (du[i] && (best < 0 || du[i] > du[best]))
                best = i;
        if (best < 0)
            break;
        const char *name = best == VSTAT_N - 1 ? "interpreter" : best == VSTAT_N - 3 ? "native loops" : best < gVu1RecCount ? gVu1Rec[best].name : "?";
        len += snprintf(buf + len, (size_t)(n - len), " %.13s %.1f ms/s (%.0f calls/s, %.1f us, %.0f qw/call)%s", name,
                        (double)du[best] / 1000.0 / secs, dc[best] / secs, dc[best] ? (double)du[best] / dc[best] : 0.0,
                        dc[best] ? (double)dq[best] / dc[best] : 0.0, "");
        du[best] = 0;
    }
    {   /* the native loops by program: time (sampled), calls, vertices a call */
        static uint64_t pu0[256];
        static uint32_t pc0[256], pv0[256];
        uint64_t pu[256];
        for (int i = 0; i < 256; i++) pu[i] = sNatPUs[i] - pu0[i];
        char nb[900];
        int nl = snprintf(nb, sizeof nb, "vu1 native loops by program (time sampled):");
        for (int shown = 0; shown < 8 && nl < (int)sizeof nb - 100; shown++) {
            int best = -1;
            for (int i = 0; i < 256 && i < gVu1NativeCount; i++)
                if (pu[i] && (best < 0 || pu[i] > pu[best]))
                    best = i;
            if (best < 0)
                break;
            uint32_t c = sNatPCalls[best] - pc0[best], v = sNatPVerts[best] - pv0[best];
            nl += snprintf(nb + nl, sizeof nb - (size_t)nl, " %08x_%u %.1f ms/s (%.0f calls/s, %.1f vertices, %.2f us a vertex)",
                           (unsigned)(gVu1Native[best].hash >> 32), gVu1Native[best].entry, (double)pu[best] / 1000.0 / secs, c / secs,
                           c ? (double)v / c : 0.0, v ? (double)pu[best] / v : 0.0);
            pu[best] = 0;
        }
        for (int i = 0; i < 256; i++) { pu0[i] = sNatPUs[i]; pc0[i] = sNatPCalls[i]; pv0[i] = sNatPVerts[i]; }
        if (nl > 50)
            rt_log("%s", nb);
    }
    return len;
}

/* IW_VU_POISON=3 (PC): at each picture's end the VU's memory and registers poisoned (the poison counted where it
   reaches the GS, the report's poison words), and the programs run in a picture that were uploaded in an earlier
   one counted: whether a picture's VIF stream sets up all the VU state it uses (two pictures drawn at once, by two
   draw threads, would need it) */
void GsVu1_FrameEnd(void) {
    int k, i;
#ifndef PLATFORM_VITA
    if (g_vu_poison == 3) {
        static const uint32_t pat[4] = {0x7FBADBADu, 0x7FBADBADu, 0x7FBADBADu, 0x7FBADBADu};
        for (uint32_t q = 0; q < 1024; q++)
            memcpy(&vu.mem[q * 16], pat, 16);
        for (int r = 1; r < 32; r++)
            memcpy(&vu.vf[r], pat, 16);
        memcpy(&vu.acc, pat, 16);
        {   /* IW_VU_POISON_ALL=1: the integer registers and the VIF's too (would a picture drawn without the last one's
               state come out the same: two draw threads, a picture each) */
            static int all = -1;
            if (all < 0) all = getenv("IW_VU_POISON_ALL") != NULL;
            if (all) {
                for (int r = 1; r < 16; r++)
                    vu.vi[r] = (uint16_t)(0x2BAD + r);
                memcpy(&vu.q, pat, 4);
                memcpy(&vu.i, pat, 4);
                memcpy(&vu.p, pat, 4);
                memcpy(vu.row, pat, 16);
                memcpy(vu.col, pat, 16);
                vu.mask = 0x55555555u;
                vu.cl = 3; vu.wl = 2;
                vu.base = 0x155; vu.ofst = 0x0AA; vu.tops = 0x155; vu.itops = 0x0BAD & 0x3FF; vu.mode = 1;
            }
        }
        sPoisonFrame++;
    }
#endif

    if (getenv("BT3_GS_VERBOSE") != NULL && (gGsFrame < 4 || gGsFrame % 60 == 0)) {
        fprintf(stderr, "vu1: frame %u: %u interpreted runs, %u instructions, %u kicks; %u calls served by shaders\n", gGsFrame, sStatRuns, sStatInstr, sStatKicks, sHle);
        for (k = 0; k < 16 && sProg[k].size != 0; k++) {
            fprintf(stderr, "vu1:   program of %u instructions: %u runs, %u instructions (%u%%), %u kicks\n", sProg[k].size, sProg[k].runs,
                    sProg[k].instr, sStatInstr ? sProg[k].instr * 100 / sStatInstr : 0, sProg[k].kicks);
        }
    }
    sStatRuns = sStatInstr = sStatKicks = 0;
    sHle = 0;
    memset(sProg, 0, sizeof(sProg));
    for (k = 0; k < 2; k++) {
        for (i = 0; i < 128; i++) {
            if (sUnknown[k][i] != 0) {
                char key[24];
                snprintf(key, sizeof key, "vu1u%d_%d", k, i);
                rt_log_once(key, "VU1: unimplemented %s instruction %s%02x (%u times in a frame)", k ? "lower" : "upper", i >= 64 ? "special " : "", i & 63, sUnknown[k][i]);
                sUnknown[k][i] = 0;
            }
        }
    }
}

/* (gs.c's dqplay: what the native draws took, after each pass, and the programs' batches so far) */
void nv_stats_log(void) {
    rt_log("native: %u batches (%u from VU memory, %u in runs), %u vertices, in %u blocks; %u not strips; %u strips (%u vertices) sent as references; "
           "%u strips (%u vertices) copied into the raw ring; %u strips lean",
           sNvBatches, sNvNoSrc, sNvRun, sNvVerts, sNvBlocks, sNvPlain, sNvRefs, sNvRefVerts, sNvDirect, sNvDirVerts, sNvLean);
    extern volatile uint32_t g_rt_nat_draws, g_gs_nv_blocks, g_gs_nv_refs;
    rt_log("native: the GS thread's blocks %u (%u strips by reference), the render thread's native draws %u", g_gs_nv_blocks, g_gs_nv_refs, g_rt_nat_draws);
#ifdef IW_PC_DEBUG
    {
        extern uint64_t g_v4q[8];
        rt_log("lean refused: no program %llu, the 64th call or off %llu, not a half seen %llu, more vertices than seen %llu, the block full %llu, other %llu; "
               "NativeNext's strips: references %llu, not %llu; blocks' first strips lean by the hint %u",
               (unsigned long long)g_lean_rej[0], (unsigned long long)g_lean_rej[1], (unsigned long long)g_lean_rej[2], (unsigned long long)g_lean_rej[3],
               (unsigned long long)g_lean_rej[4], (unsigned long long)g_lean_rej[5], (unsigned long long)g_nn_ref[1], (unsigned long long)g_nn_ref[0],
               g_lean_hint_first);
        rt_log("lean hint refused: no entry at pc %llu, no hint %llu, not the block's program %llu, flags %llu, kick %llu, half %llu, vertices %llu, M74 %llu",
               (unsigned long long)g_lh_rej[0], (unsigned long long)g_lh_rej[1], (unsigned long long)g_lh_rej[2], (unsigned long long)g_lh_rej[3],
               (unsigned long long)g_lh_rej[4], (unsigned long long)g_lh_rej[5], (unsigned long long)g_lh_rej[6], (unsigned long long)g_lh_rej[7]);
        rt_log("unpacks V4-32 copied into VU memory (quadwords / unpacks): to TOPS %llu / %llu, fixed 11 or fewer %llu / %llu, 12-28 %llu / %llu, more %llu / %llu",
               (unsigned long long)g_v4q[0], (unsigned long long)g_v4q[4], (unsigned long long)g_v4q[1], (unsigned long long)g_v4q[5],
               (unsigned long long)g_v4q[2], (unsigned long long)g_v4q[6], (unsigned long long)g_v4q[3], (unsigned long long)g_v4q[7]);
    }
#endif
    if (s_nvst_on > 0)
        rt_log("native: still strips: %u (%u vertices) drawn from the still region, %u (%u vertices) copied there; %u K of it used, emptied %u times",
               g_nvst_hits, g_nvst_hit_verts, g_nvst_puts, g_nvst_put_verts, gpu_still_used() >> 10, g_nvst_empties);
    if (s_lr_on > 0)
        rt_log("native: later passes: %u strips (%u vertices) taken from the first pass's record, in %u runs", g_lr_strips, g_lr_verts, g_lr_runs);
    if (s_sr_on > 0)
        rt_log("native: still pieces: %u strips (%u vertices) taken from their runs' records of earlier pictures, in %u runs; %u strips recorded (%u in the pool)",
               g_sr_strips, g_sr_verts, g_sr_runs, g_sr_recorded, s_sr_n);
    if (s_sr_on > 0)
        rt_log("native: still strips not followed by their records: %u the last of their run, %u the replay's checks, %u a recording open, %u never recorded, %u their record unlike",
               g_sr_why[0], g_sr_why[1], g_sr_why[2], g_sr_why[3], g_sr_why[4]);
    {
        extern volatile uint32_t g_vif_idiom[3];
        rt_log("VIF: runs taken whole (build 222, IW_VIF_IDIOM): %u meshes' constants, %u headers, %u DIRECT alone", g_vif_idiom[0], g_vif_idiom[1], g_vif_idiom[2]);
    }
    uint64_t tot = 0;
    for (int j = 0; j < 256 && j < gVu1NativeCount; j++)
        tot += sNatPCalls[j];
    for (int j = 0; j < 256 && j < gVu1NativeCount; j++)
        if (sNatPCalls[j] * 100 >= tot && tot)
            rt_log("native: program %016llx entry %u: %u batches (%.1f%%), %u vertices", (unsigned long long)gVu1Native[j].hash, gVu1Native[j].entry,
                   sNatPCalls[j], sNatPCalls[j] * 100.0 / tot, sNatPVerts[j]);
}
