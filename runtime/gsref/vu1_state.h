/* VU1 state shared by the interpreter (gs_vu1.c) and the recompiled programs (gen-usa/vu1_rec.c) */
#ifndef VU1_STATE_H
#define VU1_STATE_H
#include <stdint.h>
#include <string.h>

typedef union Reg {
    float f[4];
    uint32_t u[4];
    int32_t i[4];
} Reg;

typedef struct VuState {
    Reg vf[32], acc;
    uint16_t vi[16];
    float q, i, p;
    float qPending;
    uint32_t qReady, cycle;
    uint32_t clip;                      /* what the flag instructions see */
    uint32_t clipLatest;                /* clipping results including those still in the pipeline */
    struct { uint32_t cycle, value; } clipQueue[8];
    int clipHead, clipCount;
    uint32_t mac;                       /* MAC flags as the flag instructions see them (Infinite World reads them) */
    uint32_t statusSticky;
    struct { uint32_t cycle, value; } macQueue[8];
    int macHead, macCount;
    uint32_t pc;                        /* in instructions */
    uint8_t mem[0x4000], micro[0x4000];
    /* VIF1 side */
    uint32_t top, tops, base, ofst, dbf, itop, itops, mode, mask, cl, wl, row[4], col[4];
} VuState;

extern VuState gVu1;
void GsVu1_Kick(uint32_t addr);

static inline float vu_clampf(float v) {
    uint32_t u;
    memcpy(&u, &v, 4);
    if ((u & 0x7F800000u) == 0x7F800000u) {
        u = (u & 0x80000000u) | 0x7F7FFFFFu;
        memcpy(&v, &u, 4);
    }
    return v;
}

/* the clipping and MAC flag pipelines: results become visible four instructions after they are made */
static inline void vu_clip_sync(uint32_t cycle) {
    while (gVu1.clipCount != 0 && gVu1.clipQueue[gVu1.clipHead].cycle <= cycle) {
        gVu1.clip = gVu1.clipQueue[gVu1.clipHead].value;
        gVu1.clipHead = (gVu1.clipHead + 1) & 7;
        gVu1.clipCount--;
    }
}
static inline void vu_clip_push(uint32_t cycle, uint32_t f) {
    int slot = (gVu1.clipHead + gVu1.clipCount) & 7;
    gVu1.clipLatest = ((gVu1.clipLatest << 6) | f) & 0xFFFFFF;
    gVu1.clipQueue[slot].cycle = cycle + 4;
    gVu1.clipQueue[slot].value = gVu1.clipLatest;
    if (gVu1.clipCount < 8) { gVu1.clipCount++; }
}
static inline void vu_mac_sync(uint32_t cycle) {
    while (gVu1.macCount != 0 && gVu1.macQueue[gVu1.macHead].cycle <= cycle) {
        gVu1.mac = gVu1.macQueue[gVu1.macHead].value;
        gVu1.macHead = (gVu1.macHead + 1) & 7;
        gVu1.macCount--;
    }
}
/* MAC flags of a result (the fields in wmask: x = 8 ... w = 1) */
static inline void vu_mac_push(uint32_t cycle, const Reg *res, uint32_t wmask) {
    uint32_t f = 0, st;
    int slot;
    for (int c = 0; c < 4; c++) {
        if ((wmask >> (3 - c)) & 1) {
            if ((res->u[c] & 0x7F800000u) == 0) { f |= 1u << (3 - c); }
            if (res->u[c] & 0x80000000u) { f |= 0x10u << (3 - c); }
        }
    }
    st = (f & 0xF ? 1u : 0u) | (f & 0xF0 ? 2u : 0u);
    gVu1.statusSticky |= st << 6;
    slot = (gVu1.macHead + gVu1.macCount) & 7;
    gVu1.macQueue[slot].cycle = cycle + 4;
    gVu1.macQueue[slot].value = f | st << 16;
    if (gVu1.macCount < 8) { gVu1.macCount++; } else { gVu1.macHead = (gVu1.macHead + 1) & 7; }
}
static inline void vu_q_sync(uint32_t cycle) {
    if (gVu1.qReady != 0 && cycle >= gVu1.qReady) {
        gVu1.q = gVu1.qPending;
        gVu1.qReady = 0;
    }
}

/* recompiled programs (gen-usa/vu1_rec.c, tools/vu/vurecomp.py): the image they were made from, and the code */
typedef uint32_t (*VuRecFn)(uint32_t pc);   /* returns the next pc at the end, or VU_REC_INTERP | pc */
#define VU_REC_INTERP 0x80000000u
typedef struct VuRecProg {
    uint32_t start, end;    /* in bytes of micro memory */
    uint64_t hash;          /* FNV-1a 64 of the words in [start, end) */
    VuRecFn fn;
    const char *name;
} VuRecProg;
extern const VuRecProg gVu1Rec[];
extern const int gVu1RecCount;

/* a homogeneous fast path batch split in two (tools/vu/vuhfp.py): its checks, the registers and the stores after
   its vertices (vk_: on the draw thread, at once) and its vertices (vl_: on the VU worker thread, later, from the
   registers and constants as they were, into the GS thread's stream where the block's room was kept) */
typedef struct VuJob {
    uint32_t top, n, span, lend;        /* lend: the quadwords from top the vertices read and write */
    uint32_t (*loop)(const struct VuJob *j, uint8_t *out);
    uint8_t *out;                       /* where the vertices go (the block's room in the GS thread's stream) */
    uint32_t *ready;                    /* set to 1 when they are there (the block's header) */
    uint8_t *mem;                       /* the batch's quadwords from top: VU memory itself (vk_ sets it), or the VU
                                           worker's copy of them (lend + 16 quadwords) */
    uint8_t *adst;                      /* (IW_HV_DIRECT) the vertices' records in the GPU arena: vl_ into the
                                           worker's own buffer, then into these; the block (out) gets their ADC bits */
    uint32_t hret;                      /* what vk_ returned (the layout's flags) */
    float r[32][4] __attribute__((aligned(16)));   /* the registers and constants the vertices read */
} VuJob;

/* native batch loops (gen-usa/vu1_native.c, tools/vu/vunative.py): a program's MSCNT continuation at `entry`
   without the VU's pipelining; returns the next pc, or 0 when the batch is left to the compiled program */
typedef struct VuNativeProg {
    uint32_t start;         /* the program's start in micro memory (bytes) */
    uint64_t hash;          /* its gVu1Rec hash */
    uint32_t entry;         /* the continuation (instruction address) */
    uint32_t (*fn)(void);
    uint32_t live_vf, live_vi;   /* the registers a later call may read (for IW_VU_NATIVE_CHECK) */
    uint32_t (*hfn)(uint8_t *out);   /* the homogeneous fast path (tools/vu/vuhfp.py), or NULL: the vertices for the
                                        GS thread (36 bytes each) at out; returns the next pc, or 0 */
    uint32_t hkick;                  /* where (from TOP) the batch kicks its packet */
    uint32_t (*kfn)(VuJob *j);       /* the fast path split for the VU worker (VuJob), or NULL: 0 when the fast
                                        path does not take the batch, 0xFFFFFFFF when only hfn may (nothing changed
                                        either way), else what hfn returns, the job filled in */
    uint32_t (*dfn)(VuJob *j, const uint8_t *src, uint32_t cnt);   /* kfn for a batch whose quadwords are still
                                        where the UNPACK before its MSCNT has them (cnt of them at src), not in VU
                                        memory (gs_vu1.c's GsVu1_UnpackCont), or NULL; the job's loop reads them there */
    uint32_t (*ffn)(const uint8_t *src, uint32_t cnt, uint8_t *out);   /* (build 197) dfn and the job's loop in one,
                                        the vertices into out: what hfp_call_x does with them on the draw thread,
                                        without the job; or NULL */
} VuNativeProg;
extern const VuNativeProg gVu1Native[];

extern const int gVu1NativeCount;

#endif
