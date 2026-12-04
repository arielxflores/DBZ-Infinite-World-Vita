/*
 * GS: the privileged registers (display set-up, CSR) and the GIF packets (drawing).
 * First version: registers are kept and the GIF stream is parsed and counted, nothing is drawn yet. The
 * renderer (from the Tenkaichi 3 port's GS layer, then its Vita GPU back end) plugs in at gs_gif_packet.
 */
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "rt.h"
#include "trace.h"
#include "pc_debug.h"
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

/* quadwords copied with the source read ahead (256 bytes): the game's DMA data is out of the caches, and a plain copy
   waited for each line in turn (the startup benchmark: 98 MB/s that way from memory, 267 read ahead) */
static inline void qcopy_ahead(uint8_t *d, const uint8_t *s, uint32_t bytes) {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    uint32_t n = bytes >> 6;
    __builtin_prefetch(s + 224);
    for (; n; n--, d += 64, s += 64) {
        __builtin_prefetch(s + 256);
        __builtin_prefetch(s + 288);
        uint32x4_t a = vld1q_u32((const uint32_t *)s), b = vld1q_u32((const uint32_t *)(s + 16));
        uint32x4_t c = vld1q_u32((const uint32_t *)(s + 32)), e = vld1q_u32((const uint32_t *)(s + 48));
        vst1q_u32((uint32_t *)d, a);
        vst1q_u32((uint32_t *)(d + 16), b);
        vst1q_u32((uint32_t *)(d + 32), c);
        vst1q_u32((uint32_t *)(d + 48), e);
    }
    bytes &= 63;
    for (; bytes >= 16; bytes -= 16, d += 16, s += 16)
        vst1q_u32((uint32_t *)d, vld1q_u32((const uint32_t *)s));
    if (bytes)
        memcpy(d, s, bytes);
#else
    memcpy(d, s, bytes);
#endif
}

static uint64_t s_priv[0x2000 / 8];
static uint64_t s_disp[0x100 / 8];   /* the display registers as they were when the frame being finished was queued */
static uint64_t s_disp_gs[0x100 / 8];   /* the same, for the GS thread (when the GS work is split off the draw thread) */
int g_gs_split;                         /* the GS (GIF packets -> GPU lists) runs on its own thread after the VU1 */
static uint32_t s_csr;
static int s_field;
static uint64_t s_gif_qw, s_gif_packets, s_prims;
static uint32_t s_last_report;
int g_gs_threaded;                   /* the GS work runs on the draw thread (IW_GS_THREAD=0: on the game's thread) */

volatile uint32_t g_csr_reads, g_csr_finish, g_csr_signal;   /* (the perf report: the game's CSR reads, FINISH / SIGNAL) */
uint32_t gs_priv_read32(uint32_t a) {
    a &= 0x1FFF;
    if (a == 0x1000 || a == 0x1004) {
        g_csr_reads++;
        /* CSR: FIFO empty, FIELD, VSINT once a VBLANK went by */
        uint32_t v = __atomic_load_n(&s_csr, __ATOMIC_ACQUIRE) | (2u << 14) | ((uint32_t)s_field << 13) | (0x1Bu << 16) | (0x55u << 24);
        return a == 0x1000 ? v : 0;
    }
    uint64_t v = s_priv[a >> 3];
    return (a & 4) ? (uint32_t)(v >> 32) : (uint32_t)v;
}

/* the display registers (PMODE, DISPFB, DISPLAY, ...) for the frame the GS side is finishing */
uint32_t gs_disp_read32(uint32_t a) {
    a &= 0x1FFF;
    if (!g_gs_threaded || a >= 0x100)
        return gs_priv_read32(a);
    uint64_t v = g_gs_split ? s_disp_gs[a >> 3] : s_disp[a >> 3];
    return (a & 4) ? (uint32_t)(v >> 32) : (uint32_t)v;
}

void gs_priv_write64(uint32_t a, uint64_t v) {
    a &= 0x1FF8;
    if (a == 0x1000) {   /* CSR: writing 1 clears an event bit; RESET */
        if (v & 0x200)
            __atomic_store_n(&s_csr, 0, __ATOMIC_RELEASE);
        else
            __atomic_fetch_and(&s_csr, ~((uint32_t)v & 0x1F), __ATOMIC_ACQ_REL);
        return;
    }
    if (s_priv[a >> 3] != v)
        LOGV("GS priv %04x = %016llx", a, (unsigned long long)v);
    s_priv[a >> 3] = v;
}

/* (tasks.c) a drawn step's time on the game's clock, in a display register no GS has (0xF8): it goes with the frame
   to the render thread (gs_gles.c's pace); 0: none */
void gs_frame_stamp(uint64_t us) { s_priv[0xF8 >> 3] = us; }

/* SIGNAL / FINISH register writes: the CSR event bits, and the GS interrupt when IMR lets it through */
uint32_t kernel_gs_imr(void);
void gs_csr_event(uint32_t bits) {
    if (bits & 1) g_csr_signal++;
    if (bits & 2) g_csr_finish++;
    __atomic_fetch_or(&s_csr, bits, __ATOMIC_ACQ_REL);
    uint32_t imr = kernel_gs_imr();
    if ((bits & 1 && !(imr & 0x100)) || (bits & 2 && !(imr & 0x200)))
        kernel_raise_intc(0);
}

static void gs_drain(void);
void gs_stage_drain(void);
extern volatile uint64_t g_gs_drain_us;
extern volatile uint32_t g_gs_readbacks;
uint32_t GsRef_ReadImage(uint8_t *dst, uint32_t bytes);
/* GS -> EE: the pixels of the current local -> host transfer (VIF1 FIFO reads, DMA channel 1 towards memory) */
volatile uint32_t g_rb_fast_n;   /* (the perf report: reads back answered without waiting) */
/* (tasks.c, a decimated fight's end) the draw and GS threads through everything queued, then no FINISH owed: one
   signalled at its kick that the GS thread has not reached would else swallow a later one the game waits for */
void gs_fight_end_sync(void) {
#ifdef IW_GSREF
    gs_drain();
    gs_stage_drain();
#endif
    __atomic_store_n(&g_finish_early, 0, __ATOMIC_RELEASE);
}
int GsRef_RectEmpty(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t y, uint32_t h);
/* GS memory pages the GPU has drawn into (frame and depth buffers, as the draws' FRAME / ZBUF name them; gs_gles.c
   sets them on the GS thread, bits only ever set): what the game reads back from them is the GPU's picture on the
   PS2, which GS memory here never holds, whatever uploads went there before. A read of those is zeros at once too
   (the stage intro's whole-picture reads of the 070 buffer, 10-13 a second, each waiting ~10 ms for the threads and
   ~11 ms reading on the Vita: its stutter). IW_AB=rbgpu: not. */
volatile uint32_t g_gpu_pages[16] __attribute__((aligned(64)));   /* (a cache line of its own: read by the game's thread) */
volatile uint32_t g_rb_slow_why[4];
int Gs_PsmBits(uint32_t psm);   /* (the perf report) reads that waited: not in a fight, setting unknown, pages with data, other */
static int rect_gpu(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t y, uint32_t h) {
    uint32_t bits = (uint32_t)Gs_PsmBits(psm);
    if (bits == 24) bits = 32;
    uint32_t rowbytes = (bw ? bw : 1) * 64 * bits / 8;
    uint32_t first = bp / 32 + (y * rowbytes) / 8192, last = bp / 32 + ((y + h) * rowbytes + 8191) / 8192 - 1;
    if (last < first || last - first >= 512)
        return 0;
    for (uint32_t pg = first; pg <= last; pg++)
        if (!(g_gpu_pages[(pg & 511) >> 5] & (1u << (pg & 31))))
            return 0;
    return 1;
}
/* What a fast read back of GPU pages gives: zeros, or for a whole picture (32-bit, 256 x 224 or more: the stage intro's
   cross fade reads the 070 buffer back every step, then writes it in again under the new shot's picture) the words
   FB_MARKER, which the GPU back end knows when they come back (gs_gles.c GsGpu_Transfer: the picture as the GPU had it
   when the read was set up, GsGpu_ReadBack's copy, put back in instead) with IW_FB_FEEDBACK=1. Zeros by default
   (build 173): the reader is the game's blur (Battle_FinishBlurEffectUpdate_ 0x1ddea0), the last picture under each
   new one, tuned for 60 pictures a second; at the Vita's ~20 each picture's trail is three steps' motion: the user saw
   the intros "muddy, underwater" with it (173p), sharp before. The zeros come back as a fill (cheap since 169). */
#define FB_MARKER 0x7a5b3c01u
static void rb_fill(uint8_t *dst, uint32_t bytes, uint64_t bitbltbuf, uint64_t trxreg) {
    static int on = -1;
    if (on < 0) on = getenv("IW_FB_FEEDBACK") && atoi(getenv("IW_FB_FEEDBACK")) != 0;   /* (off by default: build 173) */
    uint32_t psm = (uint32_t)(bitbltbuf >> 24) & 0x3F, w = (uint32_t)trxreg & 0xFFF, h = (uint32_t)(trxreg >> 32) & 0xFFF;
    if (on && psm == 0 && w >= 256 && h >= 224 && !(bytes & 3)) {
        uint32_t m = FB_MARKER;
        for (uint32_t i = 0; i < bytes; i += 4)
            memcpy(dst + i, &m, 4);
    } else
        memset(dst, 0, bytes);
}
uint32_t gs_readback(uint8_t *dst, uint32_t bytes) {
#ifdef IW_GSREF
    extern volatile uint32_t g_ab_mask, g_ab_mask2;
    extern int g_dec_active;
#ifdef IW_PC_DEBUG
    {   /* IW_RB_ALL=1 (PC): every read back, as it begins */
        static int lg = -1;
        if (lg < 0) lg = getenv("IW_RB_ALL") != NULL;
        if (lg) {
            extern volatile uint32_t g_task_steps;
            extern uint32_t g_cur_task;
            rt_log("readback: %u bytes, trx seq %u active %u bitbltbuf %llx trxpos %llx trxreg %llx | last seq %u bitbltbuf %llx trxreg %llx, step %u task %06x dec %d",
                   bytes, g_rb_trx.seq, g_rb_trx.active, (unsigned long long)g_rb_trx.bitbltbuf, (unsigned long long)g_rb_trx.trxpos,
                   (unsigned long long)g_rb_trx.trxreg, g_rb_last.seq, (unsigned long long)g_rb_last.bitbltbuf, (unsigned long long)g_rb_last.trxreg,
                   g_task_steps, g_cur_task, g_dec_active);
        }
    }
#endif
    if (g_rb_fast > 0 && g_dec_active && !g_rb_trx.seq && g_rb_last.seq && !(g_ab_mask & (1u << 25)) && !(g_ab_mask2 & 64u)) {
        /* the setting unknown (a VIF1 transfer longer than the scan's budget since: the stage intro's reads, r149a,
           10.8 a second waiting 25 ms each): the last read's again when that one was of GPU pages (the game reads
           the same picture over and over; its only reads are of GPU pages: the lens flare's depth, the pictures) */
        RbTrx *t = &g_rb_last;
        uint64_t b = t->bitbltbuf;
        if (rect_gpu((uint32_t)b & 0x3FFF, (uint32_t)(b >> 16) & 0x3F, (uint32_t)(b >> 24) & 0x3F, (uint32_t)(t->trxpos >> 16) & 0x7FF,
                     (uint32_t)(t->trxreg >> 32) & 0xFFF)) {
            rb_fill(dst, bytes, t->bitbltbuf, t->trxreg);
            g_rb_fast_n++;
            g_rb_slow_why[3]++;
            return bytes;
        }
    }
    if (g_rb_fast > 0 && !(g_ab_mask & (1u << 25))) {
        if (!g_dec_active) g_rb_slow_why[0]++;
        else if (!g_rb_trx.seq) g_rb_slow_why[1]++;
    }
    if (g_rb_fast > 0 && g_dec_active && g_rb_trx.seq && !(g_ab_mask & (1u << 25))) {   /* (hw.c: what the transfers set up, nothing in the pages read: zeros) */
        RbTrx *t = &g_rb_trx;
        int fast = !t->active;   /* (the read done: the GS gives zeros too) */
        if (t->active) {
            uint64_t b = t->bitbltbuf;
            uint32_t bp = (uint32_t)b & 0x3FFF, bw = (uint32_t)(b >> 16) & 0x3F, psm = (uint32_t)(b >> 24) & 0x3F;
            uint32_t y = (uint32_t)(t->trxpos >> 16) & 0x7FF, h = (uint32_t)(t->trxreg >> 32) & 0xFFF;
            fast = (!(g_ab_mask2 & 64u) && rect_gpu(bp, bw, psm, y, h)) || GsRef_RectEmpty(bp, bw, psm, y, h);
            if (!fast) g_rb_slow_why[2]++;
            if (t->left > bytes) t->left -= bytes;
            else t->left = 0, t->active = 0;
        }
        if (fast) {
            uint64_t b = t->bitbltbuf;
            if (rect_gpu((uint32_t)b & 0x3FFF, (uint32_t)(b >> 16) & 0x3F, (uint32_t)(b >> 24) & 0x3F, (uint32_t)(t->trxpos >> 16) & 0x7FF,
                         (uint32_t)(t->trxreg >> 32) & 0xFFF))
                rb_fill(dst, bytes, t->bitbltbuf, t->trxreg);
            else
                memset(dst, 0, bytes);
            g_rb_fast_n++;
            return bytes;
        }
    }
    uint64_t t0 = rt_now_us();
    gs_drain();   /* the GS must have done everything queued before */
    gs_stage_drain();
    g_gs_readbacks++;
    uint64_t t1 = rt_now_us();
    g_gs_drain_us += t1 - t0;
    uint32_t n = GsRef_ReadImage(dst, bytes);
#ifndef PLATFORM_VITA
    {   /* IW_RB_LOG=1 (PC): each read back that waited: what it read, the waits, the task running */
        static int lg = -1;
        if (lg < 0) lg = getenv("IW_RB_LOG") != NULL;
        if (lg) {
            extern volatile uint32_t g_task_steps;
            extern uint32_t g_cur_task;
            RbTrx *t = &g_rb_trx;
            rt_log("readback: %u bytes, bitbltbuf %llx trxpos %llx trxreg %llx (seq %u active %u), drain %llu us read %llu us, step %u task %06x dec %d",
                   bytes, (unsigned long long)t->bitbltbuf, (unsigned long long)t->trxpos, (unsigned long long)t->trxreg, t->seq,
                   t->active, (unsigned long long)(t1 - t0), (unsigned long long)(rt_now_us() - t1), g_task_steps, g_cur_task, g_dec_active);
        }
    }
#endif
#else
    uint32_t n = 0;
#endif
    if (n < bytes)
        memset(dst + n, 0, bytes - n);
    return bytes;
}

void gs_set_crt(int interlace, int mode, int field) {
    rt_log("SetGsCrt(interlace %d, mode %d, field %d)", interlace, mode, field);
}

void gs_vblank(void) {
    __atomic_fetch_or(&s_csr, 8, __ATOMIC_ACQ_REL);   /* VSINT */
    s_field ^= 1;
    if (g_frame_count - s_last_report >= 250) {
        s_last_report = g_frame_count;
        rt_log("GS: frame %u, %llu GIF packets, %llu qwords, %llu primitives so far; DISPFB1 %llx DISPFB2 %llx",
               g_frame_count, (unsigned long long)s_gif_packets, (unsigned long long)s_gif_qw,
               (unsigned long long)s_prims, (unsigned long long)s_priv[0x70 >> 3], (unsigned long long)s_priv[0x90 >> 3]);
    }
}

#ifdef IW_GSREF
/* the reference renderer: runtime/gsref, from the Tenkaichi 3 port */
void GsRef_Gif(const uint8_t *p, uint32_t qwc);
void GsRef_Vif1(const uint32_t *w, uint32_t count);
int GsRef_Vif1Idle(void);
extern volatile uint32_t g_ab_mask2;
void GsRef_FrameEnd(void);
int GsRef_On(void);
static int s_ref;
static uint32_t s_ref_frame;
static int s_ref_drawn;

/* ---- the work queues between the threads: one writer, one reader, a ring of [QHead, data] entries. No lock on
   the way: the writer publishes its head, the reader its tail; a side only takes the lock to sleep, and the other
   only signals when someone sleeps. On the Vita the readers have cores of their own and look again for a while
   before they sleep (each sleep and wake costs system calls). ---- */
typedef struct QHead { uint32_t kind, bytes, frame, pad; } QHead;
enum { Q_WRAP = 0 };
/* (each side's fields on cache lines of their own: the reader's tail stores, one an entry, made the writer's next
   look at buf / size / head miss in its cache, and the GS queue's reserve, thousands a frame, waited for that line) */
#define RING_LINE __attribute__((aligned(64)))
typedef struct Ring {
    uint8_t *buf;                  /* (both sides read these; written when the size changes) */
    uint32_t size;
    int game_writes;              /* the game's thread writes it: its waits count as being held back (frame skip) */
    PlatMutex *m;
    PlatCond *data, *space;
    uint32_t head RING_LINE;       /* the writer's: bytes written, counting on (positions modulo size) */
    uint32_t pos, need;            /* the writer's reservation */
    uint32_t whead;                /* the writer's own: bytes written, published or not (ring_commit_lazy) */
    uint32_t lazy;                 /* entries written and not yet published */
    uint32_t frames_in;
    uint32_t tail_seen;            /* the writer's last look at tail (it only grows: room known without reading it) */
    uint32_t tail RING_LINE;       /* the reader's: bytes read, counting on */
    uint32_t frames_out;
    int sleeping RING_LINE;        /* the reader asleep (it writes it then; the writer reads it at every entry) */
    int idle;                      /* the reader out of work (waiting, spinning or asleep): set and cleared by it */
    int waiters RING_LINE;         /* the writer waiting for room (the same the other way round) */
} RING_LINE Ring;

/* a position in a ring: its sizes are powers of two (a mask, not a division: the Vita's cores have no divide
   instruction, and a library division at every 32 bytes the draw thread wrote, prefetching, was ~1/5 of its time) */
#define RPOS(r, x) ((x) & ((r)->size - 1u))
static void ring_init(Ring *r, uint32_t size) {
    memset(r, 0, sizeof *r);
    r->buf = plat_alloc_ram(size);
    r->size = size;
    r->m = plat_mutex_create();
    r->data = plat_cond_create();
    r->space = plat_cond_create();
}
/* (writer or anyone else) until the reader got to `upto` bytes in, or for frames: until fewer than `frames` of
   the frame ends written are not done */
volatile uint64_t g_gs_wait_us;   /* time the game's thread waited for room in the draw / GS queues */
volatile uint64_t g_gs_wait_room_us, g_gs_wait_frames_us, g_gs_drain_us;   /* (the perf report's waits line) */
volatile uint64_t g_draw_wait_gs_us;   /* the draw thread waiting for the GS thread (its queue's room or frames) */
static struct Ring s_gq;
volatile uint32_t g_gs_readbacks;
uint64_t gGsReadPendUs, gGsReadUs;   /* (gs_core.c's reads back: time writing deferred uploads, reading) */
static void ring_publish(Ring *r, uint32_t head);
static inline void ring_flush_lazy(Ring *r) {   /* (the writer: what it wrote and has not published, to the reader) */
    if (r->lazy)
        ring_publish(r, r->whead);
}
static Ring s_dq, s_gq;   /* (the draw queue and the GS queue: below) */
static void ring_wait_tail(Ring *r, uint32_t upto) {
    /* (the tail's cache line is the reader's: reading it at every reservation, thousands a frame, cost a miss each) */
    if (upto - r->tail_seen <= r->size)
        return;
    r->tail_seen = __atomic_load_n(&r->tail, __ATOMIC_ACQUIRE);
    if (upto - r->tail_seen <= r->size)
        return;
    ring_flush_lazy(r);   /* (the reader cannot make room out of entries it has not been given) */
    uint8_t eew_save_ = g_ee_where;
    if (r->game_writes) g_ee_where = EEW_QWAIT;
    uint64_t t0 = rt_now_us();
    uint8_t rid = r == &s_dq ? 0 : r == &s_gq ? 1 : 2;
    tr_ev('Q', rid, upto - r->tail_seen - r->size);   /* (the timeline: a writer waiting for room, how much it lacks) */
    while (upto - __atomic_load_n(&r->tail, __ATOMIC_ACQUIRE) > r->size) {
        plat_mutex_lock(r->m);
        __atomic_fetch_add(&r->waiters, 1, __ATOMIC_SEQ_CST);
        if (upto - __atomic_load_n(&r->tail, __ATOMIC_SEQ_CST) > r->size)
            plat_cond_timedwait_us(r->space, r->m, 2000);
        __atomic_fetch_sub(&r->waiters, 1, __ATOMIC_SEQ_CST);
        plat_mutex_unlock(r->m);
    }
    tr_ev('q', rid, 0);
    if (r->game_writes) {
        uint64_t dt = rt_now_us() - t0;
        __atomic_fetch_add(&g_gs_wait_us, dt, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_gs_wait_room_us, dt, __ATOMIC_RELAXED);
        g_ee_where = eew_save_;
    } else if (r == &s_gq)
        g_draw_wait_gs_us += rt_now_us() - t0;
}
static void ring_wait_frames(Ring *r, uint32_t frames) {
    if (r->frames_in - __atomic_load_n(&r->frames_out, __ATOMIC_ACQUIRE) < frames)
        return;
    ring_flush_lazy(r);
    uint64_t t0 = rt_now_us();
    uint8_t rid = r == &s_dq ? 8 : r == &s_gq ? 9 : 10;
    tr_ev('Q', rid, frames);   /* (the timeline: a writer waiting for frames to go: 8 + the ring) */
    while (r->frames_in - __atomic_load_n(&r->frames_out, __ATOMIC_ACQUIRE) >= frames) {
        plat_mutex_lock(r->m);
        __atomic_fetch_add(&r->waiters, 1, __ATOMIC_SEQ_CST);
        if (r->frames_in - __atomic_load_n(&r->frames_out, __ATOMIC_SEQ_CST) >= frames)
            plat_cond_timedwait_us(r->space, r->m, 2000);
        __atomic_fetch_sub(&r->waiters, 1, __ATOMIC_SEQ_CST);
        plat_mutex_unlock(r->m);
    }
    tr_ev('q', rid, 0);
    if (r->game_writes) {
        uint64_t dt = rt_now_us() - t0;
        __atomic_fetch_add(&g_gs_wait_us, dt, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_gs_wait_frames_us, dt, __ATOMIC_RELAXED);
    } else if (r == &s_gq)
        g_draw_wait_gs_us += rt_now_us() - t0;
}
static void ring_drain(Ring *r) {
    ring_flush_lazy(r);
    uint32_t h = __atomic_load_n(&r->head, __ATOMIC_ACQUIRE);
    ring_wait_tail(r, h + r->size);   /* (tail == head) */
}
volatile uint32_t g_ring_wakes[4];   /* readers woken: the draw thread (by the game), the GS thread (by the draw
                                        thread); writers woken: the game, the draw thread (the where report) */
static void ring_publish(Ring *r, uint32_t head) {
    r->whead = head;
    r->lazy = 0;
    __atomic_store_n(&r->head, head, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&r->sleeping, __ATOMIC_SEQ_CST)) {
        g_ring_wakes[r->game_writes ? 0 : 1]++;
        uint8_t eew_save_ = g_ee_where;
        if (r->game_writes) g_ee_where = EEW_PUBLISH;
        plat_mutex_lock(r->m);
        plat_cond_signal(r->data);
        plat_mutex_unlock(r->m);
        if (r->game_writes) g_ee_where = eew_save_;
    }
}
/* the writer: room for an entry of `bytes`, filled by the caller, then ring_commit */
static uint8_t *ring_reserve(Ring *r, uint32_t kind, uint32_t bytes) {
    uint32_t need = 16 + ((bytes + 15) & ~15u);
    uint32_t head = r->whead, pos = RPOS(r, head);
    if (pos + need > r->size) {   /* not enough room before the end: skip to the start */
        ring_wait_tail(r, head + (r->size - pos));
        QHead *w = (QHead *)(r->buf + pos);
        w->kind = Q_WRAP;
        w->bytes = 0;
        head += r->size - pos;
        ring_publish(r, head);
        pos = 0;
    }
    ring_wait_tail(r, head + need);
    QHead *h = (QHead *)(r->buf + pos);
    h->kind = kind;
    h->bytes = bytes;
    h->pad = 0;
    r->pos = head;
    r->need = need;
    return (uint8_t *)(h + 1);
}
static void ring_commit(Ring *r) { ring_publish(r, r->pos + r->need); }
/* the same, published with the next ones (every 8, or at the next ring_commit, wait or flush): a publish is a
   barrier and a look at whether the reader sleeps, and a fight's transfers are ~55 references each */
static void ring_commit_lazy(Ring *r) {
    r->whead = r->pos + r->need;
    if (++r->lazy >= 8)
        ring_publish(r, r->whead);
}
/* the reader: the next entry (waiting for one) */
static Ring s_dq;
static int s_dq_tr_wait;   /* (the timeline: the draw thread's wait for the game marked once) */
/* the reader, nothing there: looked at again for a while before it sleeps; 1: something came (the Vita; on the PC it
   sleeps at once. A helper, so that ring_next has the same shape on both: pc_debug.h) */
#ifdef PLATFORM_VITA
static int ring_spin(Ring *r, uint32_t t) {
    /* (the draw thread has core 1 to itself: it looks on 2 ms (IW_DQ_SPIN_US) before it sleeps,
       as Grarak's MH3 port's draw thread spins up to 20 ms (a parked thread's wake took 0.1-1.9 ms there);
       character select woke it ~400 times a second, each a system call or three on the game's side too.
       The GS thread shares core 3 with the sound: 3000 turns, as before) */
    static int dq_spin_us = -1;
    if (dq_spin_us < 0) dq_spin_us = getenv("IW_DQ_SPIN_US") ? atoi(getenv("IW_DQ_SPIN_US")) : 2000;
    int spin;
    if (r == &s_dq && dq_spin_us > 0) {
        uint64_t until = rt_now_us() + (uint64_t)dq_spin_us;
        for (spin = 0;; spin++) {
            if (__atomic_load_n(&r->head, __ATOMIC_RELAXED) != t) return 1;
            __asm__ volatile("yield");
            if ((spin & 1023) == 1023 && rt_now_us() >= until) return 0;
        }
    }
    for (spin = 0; spin < 3000 && __atomic_load_n(&r->head, __ATOMIC_ACQUIRE) == t; spin++)
        __asm__ volatile("yield");
    return spin < 3000;
}
#elif defined(IW_DQPLAY_BUILD)
/* (build 222, the ARM model's replay: the GS queue's reader looks again for a while before it sleeps, as the Vita's GS
   thread mostly does (r216a: 141 wakes a second, it is busy or looking); the replay's reader, throwing its queue away,
   slept at every entry, and the draw thread's model counted a condition's signal and its mutex at nearly every
   publish: ~1 ms a picture the Vita does not have) */
static int ring_spin(Ring *r, uint32_t t) {
    if (r != &s_gq)
        return 0;
    for (int k = 0; k < 2000; k++) {
        if (__atomic_load_n(&r->head, __ATOMIC_ACQUIRE) != t)
            return 1;
        plat_sleep_us(20);
    }
    return 0;
}
#else
static inline int ring_spin(Ring *r, uint32_t t) { (void)r; (void)t; return 0; }
#endif
static const QHead *ring_next(Ring *r) {
    for (;;) {
        uint32_t t = r->tail;
        if (__atomic_load_n(&r->head, __ATOMIC_ACQUIRE) == t) {
            if (!r->idle)
                __atomic_store_n(&r->idle, 1, __ATOMIC_RELAXED);
            if (g_tr_on && r == &s_dq && !s_dq_tr_wait) {
                s_dq_tr_wait = 1;
                tr_ev('w', 0, 0);
            }
            if (ring_spin(r, t))
                continue;   /* (the acquire load at the loop's top) */
            plat_mutex_lock(r->m);
            __atomic_store_n(&r->sleeping, 1, __ATOMIC_SEQ_CST);
            if (r == &s_dq) tr_ev('S', 0, 0);
            if (__atomic_load_n(&r->head, __ATOMIC_SEQ_CST) == t)
                plat_cond_timedwait_us(r->data, r->m, 5000);
            __atomic_store_n(&r->sleeping, 0, __ATOMIC_SEQ_CST);
            if (r == &s_dq) tr_ev('A', 0, 0);
            plat_mutex_unlock(r->m);
            continue;
        }
        if (r->idle)
            __atomic_store_n(&r->idle, 0, __ATOMIC_RELAXED);
        if (r == &s_dq)
            s_dq_tr_wait = 0;
        const QHead *h = (const QHead *)(r->buf + RPOS(r, t));
        if (h->kind == Q_WRAP) {
            __atomic_store_n(&r->tail, t + (r->size - RPOS(r, t)), __ATOMIC_SEQ_CST);
            continue;
        }
        return h;
    }
}
/* the reader: done with the entry ring_next gave (frame: it was a frame end) */
static void ring_done(Ring *r, const QHead *h, int frame) {
    if (frame)
        __atomic_fetch_add(&r->frames_out, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&r->tail, r->tail + 16 + ((h->bytes + 15) & ~15u), __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&r->waiters, __ATOMIC_SEQ_CST)) {
        g_ring_wakes[r->game_writes ? 2 : 3]++;
        plat_mutex_lock(r->m);
        plat_cond_broadcast(r->space);
        plat_mutex_unlock(r->m);
    }
}

/* ---- the draw thread: the game's thread queues the GS work (copies of the VIF1 / GIF data, frame ends) and
   goes on; the draw thread runs the VIF and the VU1 programs, and hands the GS's packets to the GS thread.
   Cores (plat_vita.c, after Grarak's MH3 port): render 0, draw 1, the game 2, the GS and the rest 3. ---- */
enum { Q_VIF1 = 1, Q_GIF, Q_FRAME, Q_VIF1REF, Q_GIFREF, Q_DMADONE, Q_VIF1POOL, Q_VIF1MIX, Q_SKINWAIT, Q_DEFER };
/* (Q_SKINWAIT, build 217: the skinning's groups below its number done before what follows: hle_skin.c's asynchronous calls) */
/* (Q_VIF1MIX: a DMA chain's VIF1 data in one entry, piece by piece as the tags give it (gs_vif1_mix_tag): MixSeg
   headers, each followed by its data when copied (MIX_DATA) or naming where it lies (MIX_REF), 16-byte aligned) */
enum { MIX_DATA = 1, MIX_REF = 2 };
typedef struct MixSeg { uint32_t type, bytes, off, flags; uint32_t tte[2], sum, pad; } MixSeg;   /* (flags 1: tte) */
#define MIXSEG_DATA_HDR 16u   /* (a MIX_DATA's header: the first 16 bytes of a MixSeg) */
/* (Q_VIF1POOL: VIF1 data the copier copied into its pool, the copy's place and end: IW_DMA_COPY=6) */
typedef struct CqPool { const uint8_t *p; uint32_t bytes, end; } CqPool;
static volatile uint32_t s_cpool_tail;   /* the copier's pool: bytes the draw thread is done with, counting on */
static Ring s_dq;
volatile uint64_t g_perf_queued_bytes;
#define FRAMES_AHEAD 2                     /* frames the game may queue ahead of the draw thread */

static void gs_stage_frame(int skipped);
static void frame_skip_decide(void);
extern int gsSkipFrame, gVuSkipFrame;
/* ---- DMA without copies: the VIF1 / GIF channels' data in main memory is handed to the draw thread by where it
   is, and the channel stays busy (STR) until the draw thread has had all of it, as on the PS2 where the game may
   not touch a transfer's data before it ends. Off by default (IW_DMA_COPY=0 turns it on): the game waits for each
   of its transfers (eight or so a frame), so the game's thread would wait for the draw thread's VU1 work chain by
   chain instead of running a frame ahead. IW_DMA_CHECK=1 (PC): each reference also carries a checksum of the
   data, checked when the draw thread gets to it (with IW_DMA_EARLY=1, transfers that end at once as with copies:
   the game rewrites a tenth of its packets right after, so references need the real ends). ---- */
static int s_dma_zc = -1, s_dma_check, s_dma_early, s_dma_ch = -1, s_dma_refs;
static int s_dma_gif_refs, s_dma_mode;
/* the perf report: VIF1 data by reference in the period that ended; IW_DMA_COPY=3: the other way in the next one */
static int s_dma_hyb;   /* IW_DMA_COPY=4 (or 5's turn): the REF tags' data by reference, the rest copied, ends at once */
int gs_dma_report_toggle(int toggle) {
    if (s_dma_zc < 0)
        return 0;   /* (not set up yet: no transfer so far) */
    int was = s_dma_hyb ? 2 : s_dma_zc > 0;
    if (s_dma_mode == 3 && toggle)
        s_dma_zc = !was;
    if (s_dma_mode == 5 && toggle)   /* (5: 2 and 4 by turns, each perf report period) */
        s_dma_hyb = !s_dma_hyb;
    if (s_dma_mode == 7) {           /* (7: 2 and 6 by turns: the game's thread changes over at its next frame's end) */
        extern volatile int g_cq_want, g_cq_was;
        was = g_cq_was ? 3 : was;
        if (toggle)
            g_cq_want = !g_cq_want;
    }
    return was;
}   /* GIF (PATH3) data by reference too (IW_DMA_COPY=0); IW_DMA_COPY=2: VIF1 only (the
                                vertical blank handler's sceGsPutDrawEnv polls the GIF channel: it must end at once) */
static uint32_t s_dma_outstanding[3];
volatile uint64_t g_dma_zc_bytes;
void dma_end_signal(int ch, int str_off);
/* (pad: the tag's id, and bit 8: tte holds the two VIF codes of the DMA tag before the data (TTE), worked first) */
typedef struct DmaRef { uint32_t off, bytes, sum, pad; uint32_t tte[2], x[2]; } DmaRef;
static uint32_t s_tte[2];
static int s_tte_pend;                    /* (the game's thread) a tag's VIF codes waiting for its data's reference */
int g_dma_tag_id = -1;
static uint64_t s_chk_bytes[8][2];   /* IW_DMA_CHECK: bytes by tag id, unchanged / changed */
static uint32_t dma_sum(const uint8_t *p, uint32_t n) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; i += 4) {
        uint32_t w;
        memcpy(&w, p + i, 4);
        h = (h ^ w) * 16777619u;
    }
    return h;
}
/* ---- the decimation's two pictures in flight (IW_DEC_SHADOW=1, the default; tasks.c): a drawn step's draw tasks
   rewrite what the last drawn picture's references point at (the skinned vertices, the blocks the draw tasks
   write). When the draw thread is not done with that picture yet, what it has still to read of it is copied into a
   mirror of main memory first (gs_dq_shadow), and the references in that stretch of the draw queue read the mirror,
   so the game need not wait for the draw thread: it draws while the draw thread finishes the picture before. ---- */
static uint8_t *s_shadow;                  /* the mirror (32 MB, made when first wanted) */
static uint32_t s_mix_pk_lo, s_mix_pk_hi;  /* (the game's packet buffer: gs_vif1_mix_on below) */
/* (build 210, gs_vif1_mix_tag's comment: the game's packets in its buffer and a second one by turns) */
static uint32_t s_pk_lo0, s_pk_hi0;  /* the game's buffer as last seen (main memory offsets) */
#define PK_B_LO 0x1000u              /* the second: main memory below the executable */
#define PK_B_HI 0x100000u
static inline int pk_within(uint32_t off, uint32_t bytes) {   /* (a piece wholly in one of the two) */
    return (off >= s_pk_lo0 && off + bytes <= s_pk_hi0) || (off >= PK_B_LO && off + bytes <= PK_B_HI);
}
uint32_t g_elf_lo, g_elf_hi;                /* (main.c) the executable's image in main memory */
/* ---- (the mirror's) stretches of main memory the draw thread found to be pictures' bytes alone (GIF IMAGE data and
   their tags), 4 KB or more, as a whole reference: the game's textures, uploaded again every picture from where
   they lie. The mirror does not copy such a reference (it marks it to be read from main memory): a picture's bytes
   the game changes meanwhile (a movie's next frame, another character's picture loaded) only come a picture early,
   and they are not something the draw thread's walk depends on. Character select's mirror copied ~1.5 MB a time,
   stage select's 2.9 MB (its 600x450 pictures). IW_SH_IMG=0: copied as before; 2: counted only. ---- */
#define IMGSET_N 2048
static volatile uint64_t s_imgset[IMGSET_N];   /* (off << 32 | bytes, 0 empty; written by the draw thread) */
static int s_sh_img = -1;
volatile uint64_t g_sh_img_bytes;              /* (the frame line) bytes the mirror left to main memory */
static inline uint32_t imgset_slot(uint32_t off, uint32_t bytes) {
    return (uint32_t)(((uint64_t)off * 0x9E3779B97F4A7C15ull ^ bytes) >> 21) & (IMGSET_N - 1);
}
static void imgset_put(uint32_t off, uint32_t bytes) {
    uint64_t key = (uint64_t)off << 32 | bytes;
    uint32_t k = imgset_slot(off, bytes);
    for (int j = 0; j < 4; j++, k = (k + 1) & (IMGSET_N - 1)) {
        uint64_t v = __atomic_load_n(&s_imgset[k], __ATOMIC_RELAXED);
        if (v == key) return;
        if (!v || j == 3) { __atomic_store_n(&s_imgset[k], key, __ATOMIC_RELAXED); return; }
    }
}
static int imgset_has1(uint32_t off, uint32_t bytes) {
    uint64_t key = (uint64_t)off << 32 | bytes;
    uint32_t k = imgset_slot(off, bytes);
    for (int j = 0; j < 4; j++, k = (k + 1) & (IMGSET_N - 1))
        if (__atomic_load_n(&s_imgset[k], __ATOMIC_RELAXED) == key) return 1;
    return 0;
}
/* (the reference as a whole, or after its first quadword: the game's texture packets begin with the VIF codes that
   send the rest DIRECT, as the picture's bytes do with their GIF tag, all of it lying in its file's data) */
static int imgset_has(uint32_t off, uint32_t bytes) {
    return imgset_has1(off, bytes) || (bytes > 16 && imgset_has1(off + 16, bytes - 16));
}
/* ---- (the mirror's) still references: a fight's copies were ~70% bytes the same as the last time that place and
   length was copied (host IW_SH_HIST=2: the stage's and models' own data, loaded once). A reference of 2 KB or more
   outside the pages the skinning writes (hle_skin.c g_skin_pages), whose sample (every 8th 32-byte block and the last
   32 bytes) came out the same the last IW_SH_STILL_N (3) times the mirror met it, is left to main memory too, as
   pictures' bytes are. Should the game change such bytes while the draw thread is still to read them, that picture
   gets some of the next one's. IW_SH_STILL=0: copied; 2: counted only; IW_AB=shstill: copied every other period. ---- */
static int s_sh_still = -1, s_sh_still_n = 3;
volatile uint64_t g_sh_still_bytes;
#define STILL_N 4096
static struct { uint32_t off, len, fp, n; } s_still[STILL_N];
static uint32_t still_fp(const uint8_t *p, uint32_t n) {
    uint32_t a = 2166136261u ^ n;
    for (uint32_t k = 0; k + 32 <= n; k += 256) {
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
static int still_ref(uint32_t off, uint32_t bytes) {
    extern uint8_t g_skin_pages[];
    extern volatile uint32_t g_ab_mask2;
    if (s_sh_still <= 0 || bytes < 2048 || (g_ab_mask2 & 8192u))
        return 0;
    for (uint32_t pg = off >> 12; pg <= (off + bytes - 1) >> 12; pg++)
        if (g_skin_pages[pg]) return 0;
    uint32_t fp = still_fp(g_ram + off, bytes), k = ((off >> 5) * 2654435761u ^ bytes) & (STILL_N - 1);
    int still = 0;
    if (s_still[k].off == off && s_still[k].len == bytes) {
        if (s_still[k].fp == fp) {
            still = s_still[k].n >= (uint32_t)s_sh_still_n;
            s_still[k].n++;
        } else {
            s_still[k].fp = fp;
            s_still[k].n = 0;
        }
    } else {
        s_still[k].off = off; s_still[k].len = bytes; s_still[k].fp = fp; s_still[k].n = 0;
    }
    if (still) g_sh_still_bytes += bytes;
    return still && s_sh_still == 1;
}
/* ---- New bytes read into main memory while the draw thread may still have to read what was there (build 206). The
   draw queue's references point into main memory, and a transfer's end does not wait for the draw thread where the
   decimation runs ahead of it (its undrawn steps go on while the draw thread finishes the picture before; the hybrid
   transfers end at once): the game's logic in those steps may load a scene's data from the disc over what the queued
   picture still refers to. The draw thread then read the new bytes as the old VIF codes: Vita3K (206c idle at the
   title, IW_DMA_CHECK=1): as the attract fight loaded, 6 references of 1-268 KB changed under the draw thread
   (0x8f4990-0xa232e0), it called a program at 0 never uploaded, uploaded garbage as programs, the GS thread stuck
   in garbage textures: nothing drawn again. So every reference notes the 64 KB blocks it reads in (the transfer
   that made it, s_rblk_xfer), each transfer's end the draw queue's position after it (s_xfer_mark); a read into
   main memory (cdimage.c, iop.c's file reads: any thread) first waits for the draw thread to be past the last
   transfer that referred to those blocks (at most IW_RAMW_MAX_MS, 1000: Vita3K's draw thread can be 700 ms behind; the
   Vita's a picture, ~35 ms). IW_RAMW=0: not. ---- */
#define RB_SHIFT 16
static volatile uint32_t s_rblk_xfer[IW_RAM_SIZE >> RB_SHIFT];
static volatile uint32_t s_xfer_no, s_xfer_done;
static volatile uint32_t s_xfer_mark[1024];
static int s_ramw_on = -1, s_ramw_max_ms = 1000;
static int s_cq_on;   /* (below: the copier, IW_DMA_COPY=6/7: the game's thread writes another queue; not guarded) */
volatile uint32_t g_ramw_waits, g_ramw_late;   /* (the perf report) reads that waited, waits given up */
volatile uint64_t g_ramw_us;
static inline void rblk_note(uint32_t off, uint32_t bytes) {   /* (the game's thread, a reference made) */
    uint32_t x = s_xfer_no;
    for (uint32_t b = off >> RB_SHIFT, e = (off + bytes - 1) >> RB_SHIFT; b <= e; b++)
        s_rblk_xfer[b] = x;
}
void gs_ram_will_write(uint32_t off, uint32_t bytes);
static void dj_walks_done(void);
/* (a stretch of main memory the game reads new bytes into: not pictures' bytes any more as far as the mirror knows) */
void gs_imgset_forget(uint32_t off, uint32_t bytes) {
    for (uint32_t k = 0; k < IMGSET_N; k++) {
        uint64_t v = __atomic_load_n(&s_imgset[k], __ATOMIC_RELAXED);
        uint32_t o = (uint32_t)(v >> 32), b = (uint32_t)v;
        if (v && o < off + bytes && off < o + b)
            __atomic_store_n(&s_imgset[k], 0, __ATOMIC_RELAXED);
    }
}
void hle_skin_sync(void);
void gs_ram_will_write(uint32_t off, uint32_t bytes) {
    if (off >= IW_RAM_SIZE || !bytes)
        return;
    {   /* (build 217: the skinning's groups still to do write main memory too: done first) */
        hle_skin_sync();
    }
    dj_walks_done();   /* (build 219: the models' chains walked beside the game: their references noted first) */
    if (bytes > IW_RAM_SIZE - off)
        bytes = IW_RAM_SIZE - off;
    gs_imgset_forget(off, bytes);
    if (s_ramw_on < 0) {
        s_ramw_on = !(getenv("IW_RAMW") && atoi(getenv("IW_RAMW")) == 0);
        if (getenv("IW_RAMW_MAX_MS")) s_ramw_max_ms = atoi(getenv("IW_RAMW_MAX_MS"));
        rt_log("DMA: reads into main memory %s", s_ramw_on ? "wait for the draw thread to be done with what is there (IW_RAMW=0: not)" :
               "do not wait for the draw thread (IW_RAMW=0)");
    }
    if (s_ramw_on <= 0 || !s_ref || !g_gs_threaded || s_cq_on)
        return;
    uint32_t done = __atomic_load_n(&s_xfer_done, __ATOMIC_ACQUIRE), need = 0;
    int any = 0;
    for (uint32_t b = off >> RB_SHIFT, e = (off + bytes - 1) >> RB_SHIFT; b <= e; b++) {
        uint32_t x = s_rblk_xfer[b];
        if (!x || (int32_t)(x - done) > 0 || done - x >= 1024)
            continue;   /* (none; a transfer not ended yet: the game's own; long done) */
        uint32_t mk = __atomic_load_n(&s_xfer_mark[x & 1023], __ATOMIC_ACQUIRE);
        if ((int32_t)(__atomic_load_n(&s_dq.tail, __ATOMIC_ACQUIRE) - mk) >= 0)
            continue;
        if (!any || (int32_t)(mk - need) > 0)
            need = mk;
        any = 1;
    }
    if (!any)
        return;
    uint64_t t0 = rt_now_us(), lim = (uint64_t)s_ramw_max_ms * 1000u;
    while ((int32_t)(__atomic_load_n(&s_dq.tail, __ATOMIC_ACQUIRE) - need) < 0) {
        if (rt_now_us() - t0 > lim) {
            g_ramw_late++;
            rt_log_once("ramw_late", "DMA: a read into main memory at %08x (%u bytes) waited %d ms for the draw thread, went on",
                        off, bytes, s_ramw_max_ms);
            break;
        }
        plat_sleep_us(200);
    }
    g_ramw_waits++;
    g_ramw_us += rt_now_us() - t0;
}
static volatile uint32_t s_sh_lo, s_sh_hi; /* the draw queue's stretch whose references read the mirror */
static uint32_t s_cur_pos;                 /* (the draw thread) the position of the entry being worked */
volatile uint64_t g_sh_bytes;
volatile uint32_t g_sh_count;
/* (gs_vu1.c's program-upload memos) where p lies in main memory, read there or from the mirror: 1 and its offset */
int gs_ram_offset(const void *p, uint32_t n, uint32_t *off) {
    uintptr_t a = (uintptr_t)p, r = (uintptr_t)g_ram, m = (uintptr_t)s_shadow;
    if (a >= r && a + n <= r + IW_RAM_SIZE) { *off = (uint32_t)(a - r); return 1; }
    if (m && a >= m && a + n <= m + IW_RAM_SIZE) { *off = (uint32_t)(a - m); return 1; }
    return 0;
}
static inline const uint8_t *ref_base(void) {
    if (__builtin_expect(s_shadow != NULL, 0)) {
        /* (relaxed, the fence only for an entry in the stretch: the mirror's bytes, copied before the stretch was
           published, are read then; outside it the queue's own acquire covers what is read. On the A9 an acquire
           load is a load and a barrier, two of them for every entry the draw thread works, after Grarak's MH3
           port: barriers counted off the per-call paths) */
        uint32_t lo = __atomic_load_n(&s_sh_lo, __ATOMIC_RELAXED), hi = __atomic_load_n(&s_sh_hi, __ATOMIC_RELAXED);
        if ((int32_t)(s_cur_pos - lo) >= 0 && (int32_t)(hi - s_cur_pos) > 0) {
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            return s_shadow;
        }
    }
    return g_ram;
}
#ifndef PLATFORM_VITA
static const char *dma_check_skin_note(uint32_t off) {
    extern uint16_t *g_skin_mark;
    return g_skin_mark && g_skin_mark[off >> 8] ? " (skinning wrote there)" : "";
}
#else
static inline const char *dma_check_skin_note(uint32_t off) { (void)off; return ""; }
#endif
static void ref_dma_data(uint32_t kind, const DmaRef *r) {
    const uint8_t *p = ((r->pad & 0x200u) ? (const uint8_t *)g_ram : ref_base()) + r->off;
    if (s_dma_check) {
        int changed = dma_sum(p, r->bytes) != r->sum;
        s_chk_bytes[r->pad & 7][changed] += r->bytes;
        {   /* (the references by size, KB: under 1 KB, 1-4, 4-16, 16 and over) */
            static uint64_t sz[4];
            static unsigned m;
            sz[r->bytes < 1024 ? 0 : r->bytes < 4096 ? 1 : r->bytes < 16384 ? 2 : 3] += r->bytes;
            if (m++ % 20000 == 0)
                rt_log("DMA check: referenced by size: <1K %llu KB, 1-4K %llu KB, 4-16K %llu KB, 16K+ %llu KB", (unsigned long long)(sz[0] >> 10),
                       (unsigned long long)(sz[1] >> 10), (unsigned long long)(sz[2] >> 10), (unsigned long long)(sz[3] >> 10));
        }
        if (changed) {   /* (where: the first few of each 64 KB of memory) */
            static uint8_t seen[512];
            uint32_t b = (r->off >> 16) & 511;
            if (seen[b] < 3) {
                seen[b]++;
                const char *sk = dma_check_skin_note(r->off);
                rt_log("DMA check: changed: %08x, %u bytes, tag %u%s", r->off, r->bytes, r->pad & 7, sk);
            }
        }
        static unsigned n;
        if (n++ % 20000 == 0) {
            static const char *nm[8] = {"refe", "cnt", "next", "ref", "refs", "call", "ret", "end"};
            char b[512];
            int k = 0;
            for (int i = 0; i < 8; i++)
                k += snprintf(b + k, sizeof b - k, " %s %llu/%llu KB", nm[i], (unsigned long long)(s_chk_bytes[i][1] >> 10),
                              (unsigned long long)((s_chk_bytes[i][0] + s_chk_bytes[i][1]) >> 10));
            rt_log("DMA check: changed / all by tag:%s", b);
        }
    }
    if (kind == Q_VIF1REF) {
        if ((r->pad & 0x100) && ((r->tte[0] | r->tte[1]) || !GsRef_Vif1Idle()))
            GsRef_Vif1(r->tte, 2);
        {   /* (build 210: the piece's place for the still strips, gs_vu1.c) */
            extern const uint8_t *g_nvs_base;
            extern uint32_t g_nvs_off, g_nvs_len;
            extern int g_nvs_state;
            g_nvs_base = p - r->off;
            g_nvs_off = r->off;
            g_nvs_len = r->bytes;
            g_nvs_state = 0;
            GsRef_Vif1((const uint32_t *)p, r->bytes / 4);
            g_nvs_len = 0;
        }
    } else
        GsRef_Gif(p, r->bytes / 16);
}

/* (the draw thread: a mixed entry's referenced pieces read ahead, IW_MIX_PF segments on (3; 0 off), their first
   IW_MIX_PF_BYTES (256): each batch's data came from main memory as its first VIF code was read, a stall per batch,
   ~3000 a picture; the VIF commands and the unpacks ~30% of the draw thread. IW_AB=mixpf: not every other period) */
static int s_mix_pf = -1, s_mix_pf_bytes;
extern volatile uint32_t g_ab_mask;
static inline const uint8_t *mix_seg_next(const uint8_t *q) {
    const MixSeg *sg = (const MixSeg *)q;
    return sg->type == MIX_DATA ? q + MIXSEG_DATA_HDR + ((sg->bytes + 15) & ~15u) : q + sizeof(MixSeg);
}
static inline const uint8_t *mix_pf_step(const uint8_t *la, const uint8_t *end, const uint8_t *base) {
    if (la + MIXSEG_DATA_HDR > end)
        return la;
    /* (build 230: the entry's own buffer asked for further on: the read of the segment's head here, a line the game
       thread wrote on its core, was 1.9% of the draw thread's samples on the Vita (r228j mapped by line);
       IW_AB=mixseq: not, by turns) */
    extern volatile uint32_t g_ab_mask3;
    if (!(g_ab_mask3 & (1u << 22))) {
        if (la + 256 < end) __builtin_prefetch(la + 256);
        if (la + 512 < end) __builtin_prefetch(la + 512);
    }
    const MixSeg *sg = (const MixSeg *)la;
    if (sg->type != MIX_DATA) {
        const uint8_t *d = base + sg->off;
        uint32_t n = sg->bytes < (uint32_t)s_mix_pf_bytes ? sg->bytes : (uint32_t)s_mix_pf_bytes;
        for (uint32_t o = 0; o < n; o += 32)
            __builtin_prefetch(d + o);
    }
    return mix_seg_next(la);
}
/* (build 230, IW_PIECE_STAT=1: how much of a picture's VU1 work lies in the referenced pieces (the models' data) the
   picture before had too, the same address and size: what a mesh's record could give without the walk. Per picture
   two tables of (address, size) by turns; the VU1 calls each piece's walk made counted by whether the last picture had
   it; the copied entries' (the game's packet buffer: the headers) apart. The "pieces:" line in kernel.c's report) */
static int s_pst = -1;
#define PST_N 8192u
static uint64_t s_pst_tab[2][PST_N];
static int s_pst_cur;
volatile uint64_t g_pst_calls[3], g_pst_pieces[3];   /* (0 seen the picture before, 1 new, 2 copied) */
static inline uint32_t pst_h(uint64_t k) { k *= 0x9E3779B97F4A7C15ull; return (uint32_t)(k >> 51) & (PST_N - 1); }
static int pst_seen_put(uint32_t off, uint32_t bytes) {
    const uint64_t key = ((uint64_t)off << 32 | bytes) | 1;
    const uint64_t *old = s_pst_tab[s_pst_cur ^ 1];
    uint64_t *cur = s_pst_tab[s_pst_cur];
    int seen = 0;
    for (uint32_t h = pst_h(key), n = 0; n < 16; h = (h + 1) & (PST_N - 1), n++) {
        if (!old[h]) break;
        if (old[h] == key) { seen = 1; break; }
    }
    for (uint32_t h = pst_h(key), n = 0; n < 16; h = (h + 1) & (PST_N - 1), n++)
        if (!cur[h] || cur[h] == key) { cur[h] = key; break; }
    return seen;
}
void gs_piece_stat_frame(void) {
    if (s_pst <= 0) return;
    s_pst_cur ^= 1;
    memset(s_pst_tab[s_pst_cur], 0, sizeof s_pst_tab[0]);
}
static void mix_process(const uint8_t *p, uint32_t bytes) {
    const uint8_t *q = p, *end = p + bytes;
    const uint8_t *base = ref_base();
    if (s_pst < 0)
        s_pst = getenv("IW_PIECE_STAT") && atoi(getenv("IW_PIECE_STAT"));
    if (s_mix_pf < 0) {
        s_mix_pf = getenv("IW_MIX_PF") ? atoi(getenv("IW_MIX_PF")) : 3;
        s_mix_pf_bytes = getenv("IW_MIX_PF_BYTES") ? atoi(getenv("IW_MIX_PF_BYTES")) : 256;
    }
    const uint8_t *la = q;
    int pf = s_mix_pf > 0 && !(g_ab_mask & (1u << 31));
    if (pf)
        for (int k = 0; k < s_mix_pf; k++)
            la = mix_pf_step(la, end, base);
#ifdef IW_PC_DEBUG
    static int mlog = -1;
    if (mlog < 0) mlog = getenv("IW_MIX_LOG") ? atoi(getenv("IW_MIX_LOG")) : 0;
    extern int g_in_fight;
    static unsigned mseen;
    int mdump = mlog > 0 && g_in_fight && ++mseen > 3000 && mlog-- > 0;
#endif
    while (q + MIXSEG_DATA_HDR <= end) {
        const MixSeg *sg = (const MixSeg *)q;
#ifdef IW_PC_DEBUG
        if (mdump) {
            if (sg->type == MIX_DATA) {
                const uint32_t *dw = (const uint32_t *)(q + MIXSEG_DATA_HDR);
                fprintf(stderr, "MIX data %u bytes flags %x:", sg->bytes, sg->flags);
                for (uint32_t k = 0; k < sg->bytes / 4 && k < 12; k++) fprintf(stderr, " %08x", dw[k]);
                if (sg->bytes / 4 > 12) fprintf(stderr, " ... last %08x %08x", dw[sg->bytes / 4 - 2], dw[sg->bytes / 4 - 1]);
                fprintf(stderr, "\n");
            } else
                fprintf(stderr, "MIX ref %u bytes off %08x flags %x tte %08x %08x\n", sg->bytes, sg->off, sg->flags, sg->tte[0], sg->tte[1]);
        }
#endif
        if (pf)
            la = mix_pf_step(la, end, base);
        if (sg->type == MIX_DATA) {
            q += MIXSEG_DATA_HDR;
            if (sg->bytes == 8 && !sg->flags && !(((const uint32_t *)q)[0] | ((const uint32_t *)q)[1]) && GsRef_Vif1Idle()) {
                q += 16;   /* (a tag without data whose codes are two NOPs, ~4 an object: nothing for the VIF to do) */
                continue;
            }
            const uint32_t vc0 = g_perf_vu1_calls;
            if (sg->flags & 2)   /* (a tag's two VIF codes in the first quadword's upper half, its data after) */
                GsRef_Vif1((const uint32_t *)(q + 8), (sg->bytes - 8) / 4);
            else
                GsRef_Vif1((const uint32_t *)q, sg->bytes / 4);
            if (s_pst > 0) { g_pst_calls[2] += g_perf_vu1_calls - vc0; g_pst_pieces[2]++; }
            q += (sg->bytes + 15) & ~15u;
        } else {
            q += sizeof(MixSeg);
            const uint8_t *d = ((sg->flags & 4u) ? (const uint8_t *)g_ram : base) + sg->off;
            if ((sg->flags & 1) && ((sg->tte[0] | sg->tte[1]) || !GsRef_Vif1Idle()))
                GsRef_Vif1(sg->tte, 2);
            if (s_dma_check) {
                int changed = dma_sum(d, sg->bytes) != sg->sum;
                s_chk_bytes[3][changed] += sg->bytes;
                if (changed) {
                    static unsigned nb, npk, nother;
                    int inpk = sg->off < s_mix_pk_hi && sg->off + sg->bytes > s_mix_pk_lo;
                    if (inpk) npk++; else nother++;
                    if (nb++ < 20 || (nb & 1023) == 0) {
                        rt_log("DMA check: changed (mixed entry): %08x, %u bytes%s (so far %u in the packet buffer, %u elsewhere)", sg->off, sg->bytes,
                               inpk ? ", the game's packet buffer" : "", npk, nother);
                        char b[400];
                        int o = 0;
                        for (uint32_t k = 0; k < sg->bytes && k < 96 && o < 380; k += 4) {
                            uint32_t w;
                            memcpy(&w, d + k, 4);
                            o += snprintf(b + o, sizeof b - o, "%08x%s", w, (k & 15) == 12 ? " | " : " ");
                        }
                        rt_log("DMA check:   now: %s", b);
                    }
                }
            }
            {   /* (build 210: the piece's place for the still strips, gs_vu1.c) */
                extern const uint8_t *g_nvs_base;
                extern uint32_t g_nvs_off, g_nvs_len;
                extern int g_nvs_state;
                g_nvs_base = d - sg->off;
                g_nvs_off = sg->off;
                g_nvs_len = sg->bytes;
                g_nvs_state = 0;
                const uint32_t vc0 = g_perf_vu1_calls;
                GsRef_Vif1((const uint32_t *)d, sg->bytes / 4);
                g_nvs_len = 0;
                if (s_pst > 0) {
                    const int k = pst_seen_put(sg->off, sg->bytes) ? 0 : 1;
                    g_pst_calls[k] += g_perf_vu1_calls - vc0;
                    g_pst_pieces[k]++;
                }
            }
        }
    }
}
#ifndef PLATFORM_VITA
/* (tests) IW_TEST_DRAW_MS=n with IW_TEST_DRAW_SPREAD=1: the n ms spread over a drawn picture's entries (by the last
   picture's count, slept in pieces of 250 us or more), not all at its end: the mirror's wait for the entry being
   worked (gs_dq_shadow) is then as short as the Vita's */
static int s_tdr_spread = -1, s_tdr_ms;
static uint32_t s_tdr_n, s_tdr_last_n = 1000;
static uint64_t s_tdr_debt_ns;
static void test_draw_spread(void) {
    if (s_tdr_spread < 0) {
        s_tdr_spread = getenv("IW_TEST_DRAW_SPREAD") != NULL;
        s_tdr_ms = getenv("IW_TEST_DRAW_MS") ? atoi(getenv("IW_TEST_DRAW_MS")) : 0;
    }
    if (!s_tdr_spread || !s_tdr_ms) return;
    s_tdr_n++;
    s_tdr_debt_ns += (uint64_t)s_tdr_ms * 1000000u / s_tdr_last_n;
    if (s_tdr_debt_ns >= 250000u) {
        struct timespec ts = {0, (long)s_tdr_debt_ns};
        uint64_t t0 = rt_now_us();
        nanosleep(&ts, NULL);
        uint64_t slept = (rt_now_us() - t0) * 1000u;
        s_tdr_debt_ns = slept >= s_tdr_debt_ns ? 0 : s_tdr_debt_ns - slept;
    }
}
#endif
#ifndef PLATFORM_VITA
static void test_draw_entry(uint32_t kind) {
    if (s_tdr_spread != 0 && kind != Q_FRAME && !gVuSkipFrame) test_draw_spread();
}
static void test_draw_frame(void) {
    /* (tests) IW_TEST_DRAW_MS=n: a fight's frame that ran VU1 programs (a drawn one) takes n ms more on the draw
       thread, as slow as the Vita's */
    static int dms = -1, dall;
    static uint32_t vc0;
    if (dms < 0) {
        dms = getenv("IW_TEST_DRAW_MS") ? atoi(getenv("IW_TEST_DRAW_MS")) : 0;
        dall = getenv("IW_TEST_DRAW_ALL") != NULL;   /* (outside fights too: character select) */
    }
    extern int g_in_fight;
    if (dms > 0 && (g_in_fight || dall) && g_perf_vu1_calls - vc0 > 200) {
        if (s_tdr_spread > 0) {
            s_tdr_last_n = s_tdr_n > 50 ? s_tdr_n : 50;
            s_tdr_n = 0;
        } else {
            struct timespec ts = {0, (long)dms * 1000000L};
            nanosleep(&ts, NULL);
        }
    } else if (s_tdr_spread > 0)
        s_tdr_n = 0;
    vc0 = g_perf_vu1_calls;
}
#else
static inline void test_draw_entry(uint32_t kind) { (void)kind; }
static inline void test_draw_frame(void) {}
#endif
/* (no PLATFORM_VITA blocks inside: the PGO profile taken on the PC applies to it; see pc_debug.h) */
void gs_defer_process_(uint32_t k);
void hle_skin_wait(uint32_t target, int who);
void GsVu1_SkaFence(uint32_t p);
static void ref_process(uint32_t kind, const uint8_t *p, uint32_t bytes) {
    tr_ev('r', (uint8_t)kind, kind == Q_VIF1REF || kind == Q_GIFREF ? ((const DmaRef *)p)->bytes : bytes);
    test_draw_entry(kind);
    if (kind == Q_VIF1REF) tr_ev('R', 0, ((const DmaRef *)p)->off);
    switch (kind) {
    case Q_VIF1: GsRef_Vif1((const uint32_t *)p, bytes / 4); break;
    case Q_GIF: GsRef_Gif(p, bytes / 16); break;
    case Q_VIF1REF: case Q_GIFREF: ref_dma_data(kind, (const DmaRef *)p); break;
    case Q_VIF1MIX: mix_process(p, bytes); break;
    case Q_VIF1POOL: {
        CqPool q;
        memcpy(&q, p, sizeof q);
        GsRef_Vif1((const uint32_t *)q.p, q.bytes / 4);
        __atomic_store_n(&s_cpool_tail, q.end, __ATOMIC_RELEASE);   /* (its room back to the copier) */
        break;
    }
    case Q_DMADONE: {
        /* each transfer's end is signalled (D_STAT, the interrupts); STR goes off when none is left */
        uint32_t ch = *(const uint32_t *)p;
        int last = __atomic_sub_fetch(&s_dma_outstanding[ch], 1, __ATOMIC_SEQ_CST) == 0;
        tr_ev('D', (uint8_t)ch, last);
        dma_end_signal((int)ch, last);
        break;
    }
    case Q_DEFER: {   /* (build 219: a model's chain walked beside the game) */
        uint32_t k;
        memcpy(&k, p, 4);
        gs_defer_process_(k);
        break;
    }
    case Q_SKINWAIT: {
        uint32_t t[2];
        memcpy(t, p, 8);
        hle_skin_wait(t[0], 1);
        GsVu1_SkaFence(t[1]);   /* (build 218: the skinned strips' arena's copy from here on) */
        break;
    }
    case Q_FRAME:
        test_draw_frame();
        tr_ev('F', (uint8_t)gVuSkipFrame, 0); memcpy(s_disp, p, sizeof s_disp); GsRef_FrameEnd(); gs_stage_frame(gVuSkipFrame); frame_skip_decide(); break;
    }
}

static void gq_flush(void);
extern volatile uint8_t g_gs_where, g_draw_where;
enum { GSW_IDLE_, GSW_GIF_ };          /* (gs_internal.h's GSW_IDLE, GSW_GIF) */
enum { DRW_IDLE_, DRW_VIF_, DRW_UNPACK_, DRW_VU_, DRW_PROG_, DRW_STAGE_, DRW_WAIT_, DRW_HFP_, DRW_VUFN_, DRW_MATCH_, DRW_KICK_, DRW_PARSE_, DRW_DTAIL_, DRW_GQF_, DRW_HFPSET_, DRW_HFPPOST_ };   /* (and its DRW_*) */
/* ---- a VIF1 transfer's end signalled before its last bytes are worked (IW_DMA_TAIL_KB, 16; 0: off; IW_AB=dtail:
   off every other perf period). The game's DMA queue runs its transfers one after another from its DMA handler, so at
   each transfer's end the draw thread waited for the game's side: the end reaching the handler, the handler kicking
   the next transfer, ~110 us, ~55 times a picture (r73a's timeline: 6-7 ms of a fight's picture). The transfer's last
   references (up to IW_DMA_TAIL_KB) are copied first, so the game may have their memory back, and their end goes out
   then: the next transfer comes while the draw thread works the copies. ---- */
static int s_cq_on;
extern volatile uint32_t g_ab_mask;
static int s_dtail_kb = -1;
static uint8_t *s_dtail_buf;
static int s_dtail_state;                 /* 0 nothing known, 1 the tail known, 2 its end signalled, 3 worked as it is */
static uint32_t s_dtail_split, s_dtail_done;   /* (ring positions, counting on) the tail's first reference; the end */
#define DTAIL_N 512
static uint32_t s_dtail_rpos[DTAIL_N], s_dtail_roff[DTAIL_N];
static int s_dtail_n, s_dtail_i;
volatile uint32_t g_dtail_early, g_dtail_plain;
static int s_dtail_kb2;   /* (IW_DMA_TAIL_KB2: the size in the periods IW_AB=tailkb turns it on, 32 by default) */
static int dtail_on(void) {
    if (s_dtail_kb < 0) {
        const char *e = getenv("IW_DMA_TAIL_KB");
        s_dtail_kb = e ? atoi(e) : 16;
        if (s_dtail_kb > 256) s_dtail_kb = 256;
        e = getenv("IW_DMA_TAIL_KB2");
        s_dtail_kb2 = e ? atoi(e) : 32;
        if (s_dtail_kb2 > 256) s_dtail_kb2 = 256;
        if (s_dtail_kb > 0)
            s_dtail_buf = plat_alloc_ram(((uint32_t)(s_dtail_kb > s_dtail_kb2 ? s_dtail_kb : s_dtail_kb2) << 10) + 64);
        if (!s_dtail_buf)
            s_dtail_kb = 0;
        rt_log("DMA: a VIF1 transfer's end signalled %s", s_dtail_kb ? "once its last references are copied (IW_DMA_TAIL_KB)" : "when the draw thread is done with it");
    }
    /* (not in a picture being skipped: its unpacks are left out, so the draw thread is through a transfer at once, and
       copying its tail first only cost a copy) */
    extern int g_vu_skip_unpack;
    return s_dtail_kb > 0 && !s_cq_on && !(g_ab_mask & 64) && !g_vu_skip_unpack;
}
static uint32_t s_dtail_scan;           /* (the plan: entries looked at so far, from where, and their references) */
static int s_dtail_scanning, s_dtail_nref;
static uint32_t s_dtail_refpos[DTAIL_N * 8], s_dtail_refbytes[DTAIL_N * 8];
static void dtail_plan(uint32_t t) {   /* (the draw thread at a reference: the transfer's end published yet?) */
    if (!s_dtail_scanning) {   /* (a new transfer: from here; else on from where the last look stopped) */
        s_dtail_scanning = 1;
        s_dtail_scan = t;
        s_dtail_nref = 0;
    }
    uint32_t head = __atomic_load_n(&s_dq.head, __ATOMIC_ACQUIRE);
    int n = s_dtail_nref;
    uint32_t pos = s_dtail_scan;
    while (pos != head) {
        const QHead *h = (const QHead *)(s_dq.buf + RPOS(&s_dq, pos));
        if (h->kind == Q_WRAP) {
            pos += s_dq.size - RPOS(&s_dq, pos);
            continue;
        }
        if (h->kind == Q_DMADONE) {
            s_dtail_scanning = 0;
            if (*(const uint32_t *)(h + 1) != 1)
                return;
            uint32_t lim = (uint32_t)((g_ab_mask & 4096u) && s_dtail_kb2 > 0 ? s_dtail_kb2 : s_dtail_kb) << 10, sum = 0;
            int k = n;
            while (k > 0 && n - k < DTAIL_N && sum + ((s_dtail_refbytes[k - 1] + 15) & ~15u) <= lim) {
                sum += (s_dtail_refbytes[k - 1] + 15) & ~15u;
                k--;
            }
            s_dtail_done = pos;
            if (k == n) {   /* (its last reference alone is too big) */
                s_dtail_state = 3;
                g_dtail_plain++;
                return;
            }
            /* (the tail's first reference not before the one at hand: the draw thread is there already) */
            s_dtail_split = (int32_t)(s_dtail_refpos[k] - t) >= 0 ? s_dtail_refpos[k] : t;
            s_dtail_state = 1;
            return;
        }
        if (h->kind == Q_VIF1REF) {
            if (n >= DTAIL_N * 8) {
                s_dtail_scanning = 0;   /* (too many: looked at again from the next reference) */
                return;
            }
            s_dtail_refpos[n] = pos;
            s_dtail_refbytes[n] = ((const DmaRef *)(h + 1))->bytes;
            n++;
        }
        pos += 16 + ((h->bytes + 15) & ~15u);
    }
    s_dtail_scan = pos;
    s_dtail_nref = n;
}
static void dtail_copy_and_end(uint32_t t) {   /* (at the tail's first reference) */
    uint32_t off = 0;
    s_dtail_n = s_dtail_i = 0;
    for (uint32_t pos = t; pos != s_dtail_done;) {
        const QHead *h = (const QHead *)(s_dq.buf + RPOS(&s_dq, pos));
        if (h->kind == Q_WRAP) {
            pos += s_dq.size - RPOS(&s_dq, pos);
            continue;
        }
        if (h->kind == Q_VIF1REF && s_dtail_n < DTAIL_N) {
            const DmaRef *r = (const DmaRef *)(h + 1);
            qcopy_ahead(s_dtail_buf + off, g_ram + r->off, r->bytes);
            s_dtail_rpos[s_dtail_n] = pos;
            s_dtail_roff[s_dtail_n] = off;
            s_dtail_n++;
            off += (r->bytes + 15) & ~15u;
        }
        pos += 16 + ((h->bytes + 15) & ~15u);
    }
    int last = __atomic_sub_fetch(&s_dma_outstanding[1], 1, __ATOMIC_SEQ_CST) == 0;
    tr_ev('D', 1, (uint32_t)last | 2u);
    dma_end_signal(1, last);
    s_dtail_state = 2;
    g_dtail_early++;
}
/* the entry at ring position t: worked here (1) or by ref_process (0) */
static int dtail_entry_(const QHead *h, uint32_t t);
static int dtail_entry(const QHead *h, uint32_t t) {
    if (s_dtail_state == 0 && h->kind != Q_VIF1REF && h->kind != Q_DMADONE)
        return 0;   /* (nothing to plan) */
    uint8_t w = g_draw_where;
    g_draw_where = DRW_DTAIL_;
    int r = dtail_entry_(h, t);
    g_draw_where = w;
    return r;
}
static int dtail_entry_(const QHead *h, uint32_t t) {
    if (s_dtail_state == 0) {
        if (h->kind == Q_DMADONE || (s_dtail_scanning && (int32_t)(s_dtail_scan - t) < 0))
            s_dtail_scanning = 0;   /* (a transfer ended unplanned, or the look fell behind: start again) */
        if (h->kind != Q_VIF1REF || !dtail_on())
            return 0;
        dtail_plan(t);
    }
    if (s_dtail_state == 1 && h->kind == Q_VIF1REF && (int32_t)(t - s_dtail_split) >= 0)
        dtail_copy_and_end(t);
    if (s_dtail_state == 2) {
        if (h->kind == Q_VIF1REF && s_dtail_i < s_dtail_n && s_dtail_rpos[s_dtail_i] == t) {
            const DmaRef *r = (const DmaRef *)(h + 1);
            tr_ev('r', (uint8_t)Q_VIF1REF, r->bytes);
            tr_ev('R', 1, r->off);
            if (r->pad & 0x100)
                GsRef_Vif1(r->tte, 2);
            GsRef_Vif1((const uint32_t *)(s_dtail_buf + s_dtail_roff[s_dtail_i]), r->bytes / 4);
            s_dtail_i++;
            return 1;
        }
        if (h->kind == Q_DMADONE && t == s_dtail_done) {   /* (signalled already) */
            s_dtail_state = 0;
            return 1;
        }
    }
    if (s_dtail_state == 3 && h->kind == Q_DMADONE && t == s_dtail_done)
        s_dtail_state = 0;   /* (and ref_process signals it) */
    return 0;
}

/* (the next entry's data, when it is queued already: its first lines asked for while this one is worked; the
   unpacks read ahead within a reference, but each reference's first lines came from memory a line at a time.
   IW_AB=upld: not) */
static inline void dq_peek_prefetch(const QHead *h) {
    if (g_ab_mask & 512u)
        return;
    uint32_t nx = s_dq.tail + 16 + ((h->bytes + 15) & ~15u);
    if ((int32_t)(__atomic_load_n(&s_dq.head, __ATOMIC_ACQUIRE) - nx) <= 0 || RPOS(&s_dq, nx) + 16 + sizeof(DmaRef) > s_dq.size)
        return;
    const QHead *n = (const QHead *)(s_dq.buf + RPOS(&s_dq, nx));
    if (n->kind == Q_VIF1REF) {
        DmaRef r;
        memcpy(&r, n + 1, sizeof r);
        if (r.off < IW_RAM_SIZE - 256) {
            const uint8_t *p = g_ram + r.off;
            __builtin_prefetch(p);
            __builtin_prefetch(p + 32);
            __builtin_prefetch(p + 64);
            __builtin_prefetch(p + 96);
        }
    }
}
/* (tasks.c's character select pace) the draw thread's time a drawn picture (a frame that ran VU1 programs), its
   waits for work left out, averaged over the last ~8: us */
volatile uint32_t g_draw_pic_us;
volatile uint64_t g_draw_pic_start_us;   /* (tasks.c) when the draw thread began the picture it is on */
/* (build 229, kernel.c's "draw:" line) the drawn pictures' draw times (its waits for work left out; a skipped picture's
   work counted in the next drawn one's) and count; with IW_AB_PIC=1, each A/B half's (0 on, 1 off) */
volatile uint64_t g_draw_pic_sum_us, g_draw_ab_us[2];
volatile uint32_t g_draw_pic_n, g_draw_ab_n[2];
volatile uint32_t g_dq_wake_mark;   /* (build 247, kernel.c's timer: wake it once past this mark, while g_dq_wake_on) */
volatile int g_dq_wake_on;
void kernel_timer_kick(void);
static void draw_thread(void *arg) {
    (void)arg;
    plat_pmon_thread(0);   /* (IW_PMON) */
    uint64_t pic_t0 = rt_now_us(), pic_idle = 0;
    uint32_t pic_vc0 = 0;
    int pic_new = 1;
    for (;;) {
        g_draw_where = DRW_IDLE_;
        int empty = __atomic_load_n(&s_dq.head, __ATOMIC_ACQUIRE) == s_dq.tail;
        uint64_t ti = empty ? rt_now_us() : 0;
        const QHead *h = ring_next(&s_dq);
        uint64_t t1 = empty ? rt_now_us() : 0;
        if (empty) pic_idle += t1 - ti;
        if (pic_new) {
            g_draw_pic_start_us = empty ? t1 : rt_now_us();
            pic_new = 0;
        }
        g_draw_where = DRW_VIF_;
        dq_peek_prefetch(h);
        static unsigned n;
        int timed = (n++ & 63) == 0;   /* (one entry in 64 timed: thousands a frame, and the clock is a system call) */
        uint64_t t0 = timed ? rt_now_us() : 0;
        s_cur_pos = s_dq.tail;
        if (!dtail_entry(h, s_dq.tail))
            ref_process(h->kind, (const uint8_t *)(h + 1), h->bytes);
        if (timed)
            g_perf_draw_us += (rt_now_us() - t0) * 64;
        /* nothing more to do after this: the GS thread gets the packets gathered so far (before this entry is
           marked done, which is when a game draining the queues goes on to the GS thread's) */
        if (__atomic_load_n(&s_dq.head, __ATOMIC_ACQUIRE) == s_dq.tail + 16 + ((h->bytes + 15) & ~15u))
            gq_flush();
        if (h->kind == Q_FRAME) {
            pic_new = 1;
            plat_pmon_tick(0);
        }
        if (h->kind == Q_FRAME && g_perf_vu1_calls - pic_vc0 > 200) {
            uint64_t now = rt_now_us(), d = now - pic_t0 - (pic_idle < now - pic_t0 ? pic_idle : now - pic_t0);
            uint32_t e = g_draw_pic_us;
            if (d > 200000u) d = 200000u;
            g_draw_pic_us = e ? (uint32_t)((e * 7u + d) / 8u) : (uint32_t)d;
            g_draw_pic_sum_us += d;   /* (build 229: the report's exact draw time a drawn picture, not the 1-in-64 sample) */
            g_draw_pic_n++;
            gs_piece_stat_frame();
            extern volatile uint32_t g_ab_pic_bit3, g_ab_pic_bit1, g_ab_mask3, g_ab_mask;
            const uint32_t abp = g_ab_pic_bit3, abp1 = g_ab_pic_bit1;
            if (abp | abp1) {   /* (IW_AB_PIC=1: the third or first mask's A/B flipped each drawn picture, each half's time kept) */
                const int off = (g_ab_mask3 & abp) != 0 || (g_ab_mask & abp1) != 0;
                g_draw_ab_us[off] += d;
                g_draw_ab_n[off]++;
                g_ab_mask3 ^= abp;
                g_ab_mask ^= abp1;
            }
            pic_t0 = now;
            pic_idle = 0;
            pic_vc0 = g_perf_vu1_calls;
        }
        ring_done(&s_dq, h, h->kind == Q_FRAME);
        /* (build 247: the timer thread waiting for this thread to pass a mark (kernel.c, a decimated game waiting for its
           flip): woken as it does, not by polling) */
        if (__atomic_load_n(&g_dq_wake_on, __ATOMIC_ACQUIRE) &&
            (int32_t)(__atomic_load_n(&s_dq.tail, __ATOMIC_ACQUIRE) - __atomic_load_n(&g_dq_wake_mark, __ATOMIC_ACQUIRE)) >= 0) {
            __atomic_store_n(&g_dq_wake_on, 0, __ATOMIC_RELEASE);
            kernel_timer_kick();
        }
    }
}

/* queue work for the draw thread: a copy of the data, so the game may reuse its memory at once */
/* VIF1 data runs are gathered into one entry (up to 64 KB) until something else is queued or the game's DMA
   transfer ends: one entry per transfer instead of one per DMA tag (thousands a frame, each costing both sides
   their atomics) */
#if defined(__arm__)
#define PREFETCH_W(p) __asm__ volatile("pldw [%0]" ::"r"(p))
#else
#define PREFETCH_W(p) __builtin_prefetch((p), 1)
#endif
extern volatile uint32_t g_ab_mask;
static QHead *s_open;          /* the entry being filled (not yet published) */
static uint32_t s_dq_alloc;    /* (the draw queue's buffer as allocated: its size may be set smaller) */
#define OPEN_MAX (64u << 10)
/* ---- IW_DMA_COPY=6: the game's thread queues VIF1 data by reference, as with 2, but to a copier thread (core 0,
   which the render thread leaves mostly idle) instead of the draw thread: it copies the data into the draw queue and
   ends the transfer then, so the game waits for a copy at most, never for the VU1 work; nor does it copy anything
   itself (with copies, 1, a fifth of its time in a fight). A reference of 32 KB or more (a picture uploaded from where
   it lies) goes on by reference, its transfer ended by the draw thread as with 2 (the upload tokens need it). ---- */
static Ring s_cq;
static int s_cq_on;
volatile int g_cq_want = 1, g_cq_was;   /* (IW_DMA_COPY=7: the copier wanted this period / was on the last one) */
#define WQ (s_cq_on ? &s_cq : &s_dq)   /* (the ring the game's thread writes) */
/* (the game's thread writes the mixed entries' records and copies a line at a time into the draw queue, in the L2
   but not the L1: each new line a read for ownership first (host fight: the stores 60% of gs_vif1_mix_tag's
   time). The lines ahead asked for, for writing, IW_DQ_PF bytes on (512; 0: not); IW_AB=dqpf: not every other
   period) */
static uint32_t s_dq_pf, s_dq_pfb = ~0u;
static inline void dq_prefetch(Ring *r, uint32_t at) {   /* at: the writer's position (bytes, counting on) */
    if (s_dq_pfb == ~0u)
        s_dq_pfb = getenv("IW_DQ_PF") ? (uint32_t)atoi(getenv("IW_DQ_PF")) & ~31u : 512u;
    if (!s_dq_pfb || (g_ab_mask & 131072u))
        return;
    uint32_t want = at + s_dq_pfb;
    if ((int32_t)(s_dq_pf - at) < 0 || (int32_t)(s_dq_pf - want) > 4096)
        s_dq_pf = at & ~31u;
    for (; (int32_t)(want - s_dq_pf) > 0; s_dq_pf += 32)
        PREFETCH_W(r->buf + RPOS(r, s_dq_pf));
}
#define CQ_REF_MAX (32u << 10)
static uint32_t s_cq_fwd[3];         /* the copier: refs passed on by reference in the transfer being copied, by channel */
volatile uint64_t g_cq_bytes;        /* (copied by the copier) */
volatile uint64_t g_cq_fwd_bytes;    /* (passed on by reference: those transfers end when the draw thread has them) */
volatile uint32_t g_cq_fwd_n, g_cq_ends, g_cq_fwd_ends;
/* The copier's pool: a reference of 32 KB or more (models' data, pictures uploaded from where they lie) copied here
   rather than into the draw queue, which would cost the draw thread's VIF its copies of them and the GS thread its
   upload tokens (a picture's bytes must lie still for those). Passing them on by reference instead made the game wait
   for the draw thread at every such transfer, a fifth of a fight's (2 of 9 a picture). A ring the draw thread hands
   back as it goes: the copier writes where the draw thread finished long before (IW_CQ_POOL_KB, 0: by reference). */
uint8_t *g_cpool;                      /* (gs_stage_gif: pictures in it lie still, as in the game's memory) */
uint32_t g_cpool_size;
static uint32_t s_cpool_head;          /* the copier's: bytes handed out, counting on */
volatile uint64_t g_cq_pool_bytes;
volatile uint64_t g_cq_pool_wait_us;
static int cpool_init(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("IW_CQ_POOL_KB");
        uint32_t kb = e ? (uint32_t)atoi(e) : 4096;
        while (kb & (kb - 1)) kb &= kb - 1;
        on = 0;
        if (kb >= 256) {
            g_cpool = plat_alloc_ram(kb << 10);
            if (g_cpool) {
                g_cpool_size = kb << 10;
                on = 1;
            }
        }
        rt_log("DMA: the copier's references of %u KB or more %s", CQ_REF_MAX >> 10,
               on ? "copied into a pool of its own (IW_CQ_POOL_KB)" : "passed on by reference (IW_CQ_POOL_KB=0)");
    }
    return on;
}
/* room for `bytes` in the pool (waiting for the draw thread if need be); *end: the count after it */
static uint8_t *cpool_reserve(uint32_t bytes, uint32_t *end) {
    uint32_t need = (bytes + 63) & ~63u, pos = s_cpool_head & (g_cpool_size - 1);
    if (pos + need > g_cpool_size) {   /* (not enough before the end: from the start, the rest left unused) */
        s_cpool_head += g_cpool_size - pos;
        pos = 0;
    }
    if (s_cpool_head + need - __atomic_load_n(&s_cpool_tail, __ATOMIC_ACQUIRE) > g_cpool_size) {
        uint64_t t0 = rt_now_us();
        while (s_cpool_head + need - __atomic_load_n(&s_cpool_tail, __ATOMIC_ACQUIRE) > g_cpool_size)
            plat_sleep_us(50);
        g_cq_pool_wait_us += rt_now_us() - t0;
    }
    s_cpool_head += need;
    *end = s_cpool_head;
    return g_cpool + pos;
}
static void cq_write(uint32_t kind, const void *data, uint32_t bytes, uint32_t frame) {
    uint8_t *d = ring_reserve(&s_dq, kind, bytes);
    ((QHead *)d - 1)->frame = frame;
    plat_copy(d, data, bytes);
    ring_commit(&s_dq);
}
void dma_end_signal(int ch, int str_off);
static void copier_thread(void *arg) {
    (void)arg;
    for (;;) {
        const QHead *h = ring_next(&s_cq);
        const uint8_t *p = (const uint8_t *)(h + 1);
        if (h->kind == Q_VIF1REF || h->kind == Q_GIFREF) {
            DmaRef r;
            memcpy(&r, p, sizeof r);
            uint32_t ch = h->kind == Q_VIF1REF ? 1 : 2;
            if (r.bytes >= CQ_REF_MAX && h->kind == Q_VIF1REF && cpool_init() && r.bytes <= g_cpool_size / 4) {
                CqPool q;
                uint8_t *d = cpool_reserve(r.bytes, &q.end);
                plat_copy(d, g_ram + r.off, r.bytes);
                q.p = d;
                q.bytes = r.bytes;
                cq_write(Q_VIF1POOL, &q, sizeof q, h->frame);
                g_cq_pool_bytes += r.bytes;
            } else if (r.bytes >= CQ_REF_MAX) {
                cq_write(h->kind, &r, sizeof r, h->frame);
                s_cq_fwd[ch]++;
                g_cq_fwd_n++;
                g_cq_fwd_bytes += r.bytes;
                {   /* (what they are, now and then: the VIF commands' data by kind) */
                    static unsigned nlog;
                    if (ch == 1 && nlog < 12 && (g_cq_fwd_n % 97) == 1) {
                        nlog++;
                        const uint32_t *w = (const uint32_t *)(g_ram + r.off);
                        uint32_t nw = r.bytes / 4, i = 0, dir = 0, unp = 0, mpg = 0, other = 0, ncmd = 0;
                        while (i < nw) {
                            uint32_t c = w[i], cmd = (c >> 24) & 0x7F, num = (c >> 16) & 0xFF, imm = c & 0xFFFF;
                            i++;
                            ncmd++;
                            if (cmd == 0x50 || cmd == 0x51) { uint32_t q = (imm ? imm : 65536) * 4; dir += q * 4; i += q; }
                            else if (cmd == 0x4A) { uint32_t q = (num ? num : 256) * 2; mpg += q * 4; i += q; }
                            else if (cmd >= 0x60) {
                                uint32_t vn = (cmd >> 2) & 3, vl = cmd & 3, n = num ? num : 256;
                                uint32_t q = (((32u >> vl) * (vn + 1)) * n + 31) / 32;
                                unp += q * 4; i += q;
                            } else if (cmd == 0x20) { i += 1; other += 4; }
                            else if (cmd == 0x30 || cmd == 0x31) { i += 4; other += 16; }
                        }
                        rt_log("copier: a reference of %u bytes at %08x by reference (tag %u): %u commands, DIRECT %u bytes, UNPACK %u, MPG %u, other %u",
                               r.bytes, r.off, r.pad & 7, ncmd, dir, unp, mpg, other);
                    }
                }
            } else {
                cq_write(h->kind == Q_VIF1REF ? Q_VIF1 : Q_GIF, g_ram + r.off, r.bytes, h->frame);
                g_cq_bytes += r.bytes;
            }
        } else if (h->kind == Q_DMADONE) {
            uint32_t ch = *(const uint32_t *)p & 3;
            if (s_cq_fwd[ch]) {   /* (something of it by reference: the draw thread ends it) */
                s_cq_fwd[ch] = 0;
                cq_write(Q_DMADONE, p, 4, h->frame);
                g_cq_fwd_ends++;
            } else {
                g_cq_ends++;
                int last = __atomic_sub_fetch(&s_dma_outstanding[ch], 1, __ATOMIC_SEQ_CST) == 0;
                dma_end_signal((int)ch, last);
            }
        } else
            cq_write(h->kind, p, h->bytes, h->frame);
        ring_done(&s_cq, h, 0);
    }
}
/* (gs_vu1.c's batches read where their unpack has them: can `bytes` from p be read? The game's memory, its mirror, or the
   draw queue's buffer (its entries' data, copied there): a loop reads up to 12 quadwords past its batch's) */
/* (gs_vu1.c's native strips) whether VIF data at p stays where it is for the picture: the game's memory or its
   mirror, not the draw queue (used again as it goes) */
int gs_src_stable(const void *p, uint32_t bytes) {
    const uint8_t *a = (const uint8_t *)p;
    return (a >= g_ram && a + bytes <= g_ram + IW_RAM_SIZE) || (s_shadow && a >= s_shadow && a + bytes <= s_shadow + IW_RAM_SIZE);
}
int gs_vif_src_ok(const void *p, uint32_t bytes) {
    const uint8_t *a = (const uint8_t *)p;
    if (a >= g_ram && a + bytes <= g_ram + IW_RAM_SIZE)
        return 1;
    if (s_shadow && a >= s_shadow && a + bytes <= s_shadow + IW_RAM_SIZE)   /* (the mirror) */
        return 1;
    return s_dq.buf && a >= s_dq.buf && a + bytes <= s_dq.buf + s_dq_alloc;
}
static void dq_flush(void) {
    if (!s_open)
        return;
    Ring *w = WQ;
    w->need = 16 + ((s_open->bytes + 15) & ~15u);
    s_open = NULL;
    ring_commit(w);
}
/* The draw queue's size (the game's thread writes it, the draw thread reads it): the whole 16 MB, or IW_DQ_KB (a
   power of two): the draw thread is the slower one, so the queue stays full and it reads what the game wrote a
   queue's length before; under the 2 MB second-level cache that is still there (16 MB: it comes back from main
   memory, the Vita's narrowest path). IW_DQ_AB=1 (the Vita's default for now, with 512): the one and the other by
   turns, each perf report period. */
static uint32_t s_dq_full, s_dq_small;
static int s_dq_ab = -1;
volatile int g_dq_small_turn;
int gs_dq_report_toggle(void) {   /* the size in the period that ended (KB); the other one next if by turns */
    int was = (int)(s_dq.size >> 10);
    if (s_dq_ab > 0)
        g_dq_small_turn = !g_dq_small_turn;
    return was;
}
static int s_dq_big_left;   /* (frames the whole queue is kept for after a big entry) */
volatile uint32_t g_dq_grows, g_dq_resizes;   /* (the perf report: the small queue grown for a big entry; resizes, each a drain) */
static void dq_resize(uint32_t want) {   /* (the game's thread, nothing open: the queue emptied first) */
    if (want == s_dq.size)
        return;
    int was = g_perf_where;
    g_perf_where = PERF_GPUWAIT;
    ring_drain(&s_dq);
    g_perf_where = was;
    __atomic_store_n(&s_dq.size, want, __ATOMIC_SEQ_CST);   /* (the reader is waiting: it reads it after the next head) */
    tr_ev('Z', 0, want >> 10);
    g_dq_resizes++;
}
static void dq_size_frame(void) {
    if (s_dq_ab < 0) {
        s_dq_full = s_dq.size;
        const char *e = getenv("IW_DQ_KB"), *ab = getenv("IW_DQ_AB");
#ifdef PLATFORM_VITA
        uint32_t kb = e ? (uint32_t)atoi(e) : 512;
        s_dq_ab = ab ? atoi(ab) : 0;   /* (r66a: 512 KB and 16 MB the same in a fight; by turns it confounded every other A/B) */
#else
        uint32_t kb = e ? (uint32_t)atoi(e) : 0;
        s_dq_ab = ab ? atoi(ab) : 0;
#endif
        while (kb & (kb - 1)) kb &= kb - 1;   /* (a power of two) */
        s_dq_small = kb >= 256 && (kb << 10) < s_dq_full ? kb << 10 : 0;
        {   /* IW_DQ_KB2: the other size by turns with IW_DQ_AB=1 (16 MB, the whole queue, by default) */
            const char *e2 = getenv("IW_DQ_KB2");
            uint32_t k2 = e2 ? (uint32_t)atoi(e2) : 0;
            while (k2 & (k2 - 1)) k2 &= k2 - 1;
            if (k2 >= 256 && (k2 << 10) < s_dq_full)
                s_dq_full = k2 << 10;
        }
        if (!s_dq_small)
            s_dq_ab = 0;
        g_dq_small_turn = s_dq_small != 0;
        if (s_dq_ab)
            rt_log("draw queue: %u KB, and %u KB by turns (IW_DQ_AB=1, IW_DQ_KB2)", s_dq_small >> 10, s_dq_full >> 10);
        else
            rt_log("draw queue: %u KB", (s_dq_small ? s_dq_small : s_dq_full) >> 10);
    }
    /* (a big entry in the last 300 frames: the whole queue kept. Back to the small one at each frame, a scene that
       sends one every frame (a fight's finish) drained the queue twice a frame, the game and the draw thread taking
       turns: 28 steps a second, r108a) */
    if (s_dq_big_left > 0) {
        s_dq_big_left--;
        dq_resize(s_dq_full);
        return;
    }
    dq_resize(g_dq_small_turn && s_dq_small ? s_dq_small : s_dq_full);
}
static void enqueue(uint32_t kind, const void *data, uint32_t bytes) {
    if (s_tte_pend) {   /* (a tag's VIF codes no reference took: before anything else, as they came) */
        s_tte_pend = 0;
        enqueue(Q_VIF1, s_tte, 8);
    }
    int was = g_perf_where;
    Ring *wq = WQ;
    if (s_open) {
        uint32_t pos = RPOS(wq, wq->pos), have = s_open->bytes;
        if (kind == Q_VIF1 && s_open->kind == Q_VIF1 && have + bytes <= OPEN_MAX && pos + 16 + have + bytes <= wq->size) {
            g_perf_where = PERF_GPUWAIT;
            ring_wait_tail(wq, wq->pos + 16 + have + bytes + 16);
            g_perf_where = PERF_GS;
            plat_copy((uint8_t *)(s_open + 1) + have, data, bytes);
            s_open->bytes = have + bytes;
            g_perf_queued_bytes += bytes;
            g_perf_where = was;
            return;
        }
        dq_flush();
    }
    g_perf_where = PERF_GPUWAIT;
    if (kind == Q_FRAME) {
        static int ahead = -1;   /* IW_DQ_AHEAD: frames the game may queue ahead of the draw thread */
        if (ahead < 0)
            ahead = getenv("IW_DQ_AHEAD") ? atoi(getenv("IW_DQ_AHEAD")) : FRAMES_AHEAD;
        {
            /* (with the copier the draw queue is not the game's to write, so ring_wait_frames does not count this
               wait as the game's: counted here, for the picture skip, which would not see the game held back) */
            uint64_t fw0 = s_cq_on ? rt_now_us() : 0;
            ring_wait_frames(&s_dq, ahead < 1 ? 1 : (uint32_t)ahead);
            if (s_cq_on) {
                uint64_t dt = rt_now_us() - fw0;
                if (dt) {
                    __atomic_fetch_add(&g_gs_wait_us, dt, __ATOMIC_RELAXED);
                    __atomic_fetch_add(&g_gs_wait_frames_us, dt, __ATOMIC_RELAXED);
                }
            }
        }
        s_dq.frames_in++;
        if (s_dma_mode == 7 && s_cq.buf && g_cq_want != s_cq_on) {   /* (7: the copier on or off from here) */
            if (s_open) {
                dq_flush();
                wq = WQ;
            }
            if (s_cq_on) {
                ring_drain(&s_cq);   /* (all of it in the draw queue first, then the game writes there itself) */
                s_dq.game_writes = 1;
            } else
                s_dq.game_writes = 0;
            s_cq_on = g_cq_want;
            wq = WQ;
        }
        g_cq_was = s_cq_on;
        if (!s_cq_on && s_dma_mode != 7)
            dq_size_frame();
    }
    if (!s_cq_on && 16 + bytes + 32 > s_dq.size) {
        s_dq_big_left = 300;
        if (s_dq.size != s_dq_full) {
            g_dq_grows++;
            rt_log_once(kind == Q_GIF ? "dqgrow_gif" : kind == Q_VIF1 ? "dqgrow_vif" : "dqgrow_other",
                        "draw queue: an entry of %u KB (kind %u) bigger than its %u KB: the whole queue till the frame ends (draining it first)",
                        bytes >> 10, kind, s_dq.size >> 10);
        }
        dq_resize(s_dq_full);   /* (an entry bigger than the small ring: the whole ring until the next frame) */
    }
    uint8_t *d = ring_reserve(wq, kind, bytes);
    g_perf_where = PERF_GS;
    g_perf_queued_bytes += bytes;
    ((QHead *)d - 1)->frame = g_frame_count;
    plat_copy(d, data, bytes);
    if (kind == Q_VIF1)
        s_open = (QHead *)d - 1;   /* kept open for the runs that follow */
    else if (kind == Q_VIF1REF || kind == Q_GIFREF)
        ring_commit_lazy(wq);
    else
        ring_commit(wq);
    g_perf_where = was;
}

/* (hle_skin.c, build 217) the skinning's groups below target done before the draw thread reads on: a fence in the draw
   queue, where the game's thread writes it itself and a draw thread works it */
int gs_skin_fence_ok(void) { return g_gs_threaded && !s_cq_on; }
void gs_skin_fence(uint32_t target, uint32_t step) {
    uint32_t t[2] = {target, step};
    if (g_gs_threaded)
        enqueue(Q_SKINWAIT, t, 8);
}
/* wait until the draw thread has done everything queued (before reading what the GS made) */
static void gs_drain(void) {
    if (!g_gs_threaded)
        return;
    dq_flush();
    if (s_cq_on) {   /* (the copier's queue first: then the draw queue has everything) */
        int was = g_perf_where;
        g_perf_where = PERF_GPUWAIT;
        ring_drain(&s_cq);
        g_perf_where = was;
    }
    int was = g_perf_where;
    g_perf_where = PERF_GPUWAIT;
    ring_drain(&s_dq);
    g_perf_where = was;
}

static void ref_submit(uint32_t kind, const void *data, uint32_t bytes) {
    if (g_gs_threaded) {
        enqueue(kind, data, bytes);
        return;
    }
    int was = g_perf_where;
    g_perf_where = PERF_GS;
    ref_process(kind, (const uint8_t *)data, bytes);
    g_perf_where = was;
}

/* a frame ends at the first transfer after a vertical blank (in the game's order of things); while a fight is
   decimated, at the start of the step after a drawn one instead (gs_dec_frame_end): the decimation's blanks come
   in the middle of a drawn step's transfers too, and each cut made the picture two or three lists, each waiting for
   the render thread's turn */
extern int g_dec_active;
static void ref_frame_check(void) {
    if (s_ref_frame != g_frame_count && !g_dec_active) {
        s_ref_frame = g_frame_count;
        if (s_ref_drawn)
            ref_submit(Q_FRAME, s_priv, sizeof s_disp);
        s_ref_drawn = 0;
    }
}
uint32_t kernel_main_gp(void);
/* ---- the render decimation (tasks.c). A drawn step's picture ends with the step (gs_dec_frame_end, at the next
   step's start: the undrawn steps after it make no transfers, so the frame end the first transfer after a blank
   would queue would wait for the next drawn step). Async (IW_DECIMATE_ASYNC=1): while a fight is decimated the
   DMA ends at once with the packets copied, the REF tags' blocks of 1 KB and more (the models' and the skinned
   vertices) by reference (gs_dec_hybrid: as IW_DMA_COPY=4), so the game goes on with its undrawn steps while the
   draw thread draws; the game's packet buffer is one, rewritten from its start every step. A drawn step's draw
   tasks wait for the draw thread to have read all it was given (gs_draw_wait_idle) before they rewrite the
   vertices it points at. ---- */
void gs_dec_frame_end(void) {
    if (!s_ref || !g_gs_threaded || !s_ref_drawn)
        return;
    s_ref_frame = g_frame_count;
    ref_submit(Q_FRAME, s_priv, sizeof s_disp);
    s_ref_drawn = 0;
    dq_flush();
}
void gs_dec_hybrid(int on) {
    if (!s_ref || !g_gs_threaded || s_dma_zc <= 0 || s_dma_mode != 2 || s_cq_on || s_dma_ch >= 0)
        return;
    on = on != 0;
    if (on != s_dma_hyb) {
        if (s_tte_pend) {
            s_tte_pend = 0;
            enqueue(Q_VIF1, s_tte, 8);
        }
        s_dma_hyb = on;
    }
}
/* a mark in the draw queue (all queued so far), whether the draw thread is past it, and the wait for that */
uint32_t gs_dq_mark(void) {
    if (!s_ref || !g_gs_threaded)
        return 0;
    dq_flush();
    ring_flush_lazy(&s_dq);
    return s_dq.whead;
}
int gs_dq_reached(uint32_t mark) {
    if (!s_ref || !g_gs_threaded)
        return 1;
    return (int32_t)(__atomic_load_n(&s_dq.tail, __ATOMIC_ACQUIRE) - mark) >= 0;
}
/* (tasks.c, a drawn step's first draw task, the draw thread not past the last picture's mark yet) what it has
   still to read up to the mark copied into the mirror, those references read there: 1; 0 (no mirror: wait) */
void gs_dq_wait(uint32_t mark);
/* (PC, IW_SH_HIST=1: the mirror's copies by megabyte of main memory, logged every 600 copies: what it protects) */
#ifdef IW_PC_DEBUG
static uint64_t s_sh_hist[32];
static int s_sh_hist_on = -1;
/* (and IW_SH_HIST=2: whether each copied reference's bytes are the same as the last time that place and length was
   copied: what a mirror that left still references alone would save) */
static uint64_t s_sh_same, s_sh_diff, s_sh_new;
static struct { uint32_t off, len; uint64_t h; } s_sh_seen[8192];
static void sh_same_note(uint32_t off, uint32_t n) {
    uint64_t h = 1469598103934665603ull;
    const uint8_t *p = g_ram + off;
    for (uint32_t i = 0; i + 8 <= n; i += 8) { uint64_t w; memcpy(&w, p + i, 8); h = (h ^ w) * 1099511628211ull; }
    uint32_t k = ((off >> 4) * 2654435761u ^ n) & 8191;
    if (s_sh_seen[k].off == off && s_sh_seen[k].len == n) {
        if (s_sh_seen[k].h == h) s_sh_same += n; else s_sh_diff += n;
    } else s_sh_new += n;
    s_sh_seen[k].off = off; s_sh_seen[k].len = n; s_sh_seen[k].h = h;
}
#define SH_HIST(off, n) do { if (s_sh_hist_on > 0) { s_sh_hist[((off) >> 20) & 31] += (n); if (s_sh_hist_on == 2) sh_same_note((off), (n)); } } while (0)
#else
#define SH_HIST(off, n) ((void)0)
#endif
static int gs_dq_shadow_body(uint32_t mark);
int gs_dq_shadow(uint32_t mark) {
    EEW_PUSH(EEW_MIRROR);
    int r = gs_dq_shadow_body(mark);
    EEW_POP();
    return r;
}
/* (gs_dq_shadow) a mixed entry's references (or a deferred chain's, build 219) copied into the mirror, or marked to be read
   from main memory; the bytes copied */
static void dj_shadow(uint32_t k);
static uint32_t shadow_segs(const uint8_t *m, const uint8_t *e) {
    uint32_t copied = 0;
    while (m + MIXSEG_DATA_HDR <= e) {
        const MixSeg *sg = (const MixSeg *)m;
        if (sg->type == MIX_DATA) {
            m += MIXSEG_DATA_HDR + ((sg->bytes + 15) & ~15u);
            continue;
        }
        if (sg->off < IW_RAM_SIZE && sg->bytes <= IW_RAM_SIZE - sg->off) {
            if ((sg->flags & 12u) == 12u) {   /* (the game's packets read from main memory: IW_PK_MIRROR=0, build 211) */
                m += sizeof(MixSeg);
                continue;
            } else if (sg->flags & 8u)
                ;   /* (the game's packets, build 210: copied, their buffer written again soon) */
            else if (s_sh_img > 0 && sg->bytes >= 4096 && imgset_has(sg->off, sg->bytes)) {
                g_sh_img_bytes += sg->bytes;
                if (s_sh_img == 1) {
                    ((MixSeg *)sg)->flags |= 4u;   /* (read from main memory) */
                    m += sizeof(MixSeg);
                    continue;
                }
            } else if (still_ref(sg->off, sg->bytes)) {
                ((MixSeg *)sg)->flags |= 4u;
                m += sizeof(MixSeg);
                continue;
            }
    #ifdef IW_PC_DEBUG
            if (s_sh_img == 3 && sg->bytes >= 4096) {   /* (PC: what the image set holds near it) */
                static unsigned nlog;
                if (nlog++ < 40) {
                    char b[300]; int o = snprintf(b, sizeof b, "mirror seg %08x %u:", sg->off, sg->bytes);
                    for (uint32_t k = 0; k < IMGSET_N && o < 280; k++) {
                        uint64_t v = s_imgset[k]; uint32_t vo = (uint32_t)(v >> 32), vb = (uint32_t)v;
                        if (v && vo < sg->off + sg->bytes + 64 && sg->off < vo + vb + 64) o += snprintf(b + o, sizeof b - o, " %08x+%u", vo, vb);
                    }
                    rt_log("%s", b);
                }
            }
#endif
            qcopy_ahead(s_shadow + sg->off, g_ram + sg->off, sg->bytes);
            copied += sg->bytes;
            SH_HIST(sg->off, sg->bytes);
        }
        m += sizeof(MixSeg);
    }
    return copied;
}
static int gs_dq_shadow_body(uint32_t mark) {
    if (!s_ref || !g_gs_threaded || gs_dq_reached(mark))
        return 1;
    static int on = -1;
    if (on < 0) {
        on = !(getenv("IW_DEC_SHADOW") && atoi(getenv("IW_DEC_SHADOW")) == 0);
        if (on) {
            uint32_t t0 = __atomic_load_n(&s_dq.tail, __ATOMIC_ACQUIRE);
            s_sh_lo = s_sh_hi = t0;   /* (an empty stretch, before the mirror is seen) */
            s_shadow = plat_alloc_ram(IW_RAM_SIZE);
            if (!s_shadow) on = 0;
        }
        rt_log("DMA: the decimation's two pictures in flight %s", on ? "on (a mirror of main memory for the one being finished)" :
               "off (IW_DEC_SHADOW=0, or no memory for the mirror)");
    }
    if (!on)
        return 0;
    if (s_sh_img < 0)
        s_sh_img = getenv("IW_SH_IMG") ? atoi(getenv("IW_SH_IMG")) : 1;
    if (s_sh_still < 0) {
        s_sh_still = getenv("IW_SH_STILL") ? atoi(getenv("IW_SH_STILL")) : 1;
        if (getenv("IW_SH_STILL_N")) s_sh_still_n = atoi(getenv("IW_SH_STILL_N"));
    }
    /* (one stretch at a time: the mirror is by address, and the last stretch's picture and this one's point at the
       same places; the draw thread past the last stretch first) */
    gs_dq_wait(__atomic_load_n(&s_sh_hi, __ATOMIC_ACQUIRE));
    if (gs_dq_reached(mark))
        return 1;
    int was = g_perf_where;
    g_perf_where = PERF_GS;
    tr_ev('M', 0, 0);
    uint32_t pos = __atomic_load_n(&s_dq.tail, __ATOMIC_ACQUIRE), copied = 0;
    for (uint32_t q = pos; (int32_t)(mark - q) > 0;) {
        const QHead *h = (const QHead *)(s_dq.buf + RPOS(&s_dq, q));
        if (h->kind == Q_WRAP) {
            q += s_dq.size - RPOS(&s_dq, q);
            continue;
        }
        if (h->kind == Q_VIF1REF || h->kind == Q_GIFREF) {
            DmaRef r;
            memcpy(&r, h + 1, sizeof r);
            if (r.off < IW_RAM_SIZE && r.bytes <= IW_RAM_SIZE - r.off) {
                if (s_sh_img > 0 && r.bytes >= 4096 && imgset_has(r.off, r.bytes)) {
                    g_sh_img_bytes += r.bytes;
                    if (s_sh_img == 1) {
                        ((DmaRef *)(h + 1))->pad |= 0x200u;   /* (read from main memory) */
                        q += 16 + ((h->bytes + 15) & ~15u);
                        continue;
                    }
                } else if (still_ref(r.off, r.bytes)) {
                    ((DmaRef *)(h + 1))->pad |= 0x200u;
                    q += 16 + ((h->bytes + 15) & ~15u);
                    continue;
                }
#ifdef IW_PC_DEBUG
                if (s_sh_img == 3 && r.bytes >= 4096) {
                    static unsigned nlog;
                    if (nlog++ < 40) {
                        char b[300]; int o = snprintf(b, sizeof b, "mirror ref %08x %u:", r.off, r.bytes);
                        for (uint32_t k = 0; k < IMGSET_N && o < 280; k++) {
                            uint64_t v = s_imgset[k]; uint32_t vo = (uint32_t)(v >> 32), vb = (uint32_t)v;
                            if (v && vo < r.off + r.bytes + 64 && r.off < vo + vb + 64) o += snprintf(b + o, sizeof b - o, " %08x+%u", vo, vb);
                        }
                        rt_log("%s", b);
                    }
                }
#endif
                qcopy_ahead(s_shadow + r.off, g_ram + r.off, r.bytes);
                copied += r.bytes;
                SH_HIST(r.off, r.bytes);
            }
        } else if (h->kind == Q_VIF1MIX) {
            const uint8_t *m = (const uint8_t *)(h + 1);
            copied += shadow_segs(m, m + h->bytes);
        } else if (h->kind == Q_DEFER) {   /* (build 219: a model's chain walked beside the game: walked first) */
            uint32_t k;
            memcpy(&k, h + 1, 4);
            dj_shadow(k);
        }
        q += 16 + ((h->bytes + 15) & ~15u);
    }
    /* (the stretch's end first, then its start: a draw thread reading the two between the stores sees the old start,
       whose entries it has done) */
    __atomic_store_n(&s_sh_hi, mark, __ATOMIC_RELEASE);
    __atomic_store_n(&s_sh_lo, pos, __ATOMIC_RELEASE);
    /* the entry it may have begun from main memory before the stretch was there: finished before the draw tasks write */
    uint32_t t = __atomic_load_n(&s_dq.tail, __ATOMIC_ACQUIRE);
    if ((int32_t)(mark - t) > 0) {
        g_perf_where = PERF_GPUWAIT;
        for (int spin = 0; __atomic_load_n(&s_dq.tail, __ATOMIC_ACQUIRE) == t; spin++) {
            if (spin < 2000) {
#if defined(__arm__)
                __asm__ volatile("yield");
#endif
            } else
                plat_sleep_us(50);
        }
    }
    g_perf_where = was;
    tr_ev('m', 0, copied >> 10);
    g_sh_bytes += copied;
    g_sh_count++;
#ifdef IW_PC_DEBUG
    if (s_sh_hist_on < 0) s_sh_hist_on = getenv("IW_SH_HIST") ? atoi(getenv("IW_SH_HIST")) : 0;
    if (s_sh_hist_on > 0 && g_sh_count % 600 == 0) {
        char b[700];
        int o = snprintf(b, sizeof b, "mirror copies by MB (KB a copy):");
        for (int i = 0; i < 32; i++)
            if (s_sh_hist[i]) o += snprintf(b + o, sizeof b - o, " %02x:%.0f", i, s_sh_hist[i] / 1024.0 / 600);
        rt_log("%s", b);
        memset(s_sh_hist, 0, sizeof s_sh_hist);
        if (s_sh_hist_on == 2) {
            rt_log("mirror copies: %.0f KB a copy the same as the last time, %.0f KB changed, %.0f KB not seen before",
                   s_sh_same / 1024.0 / 600, s_sh_diff / 1024.0 / 600, s_sh_new / 1024.0 / 600);
            s_sh_same = s_sh_diff = s_sh_new = 0;
        }
    }
#endif
    return 1;
}
/* how far the draw thread is from start to mark, in thousandths */
int gs_dq_progress(uint32_t start, uint32_t mark) {
    if (!s_ref || !g_gs_threaded)
        return 1000;
    uint32_t t = __atomic_load_n(&s_dq.tail, __ATOMIC_ACQUIRE);
    int32_t done = (int32_t)(t - start), all = (int32_t)(mark - start);
    if (all <= 0 || done >= all)
        return 1000;
    if (done <= 0)
        return 0;
    return (int)((uint64_t)done * 1000u / (uint32_t)all);
}
void gs_dq_wait(uint32_t mark) {
    if (!s_ref || !g_gs_threaded || gs_dq_reached(mark))
        return;
    int was = g_perf_where;
    g_perf_where = PERF_GPUWAIT;
    ring_wait_tail(&s_dq, mark + s_dq.size);   /* (tail at the mark or past it) */
    g_perf_where = was;
}
/* data of the channel being kicked, in main memory and big enough to be worth it: a reference (1), else 0 */
static int dma_ref(uint32_t kind, const void *data, uint32_t bytes) {
    const uint8_t *p = (const uint8_t *)data;
    if (!g_gs_threaded || s_dma_zc <= 0 || bytes < 64 || p < g_ram || p + bytes > g_ram + IW_RAM_SIZE)
        return 0;
    /* IW_DMA_COPY=4: the data the chain's REF tags point at (the models' vertices, kept where they are) by reference,
       the packets' own data (CNT, NEXT, ...: rewritten every frame) copied, and the transfer ends at once */
    if (s_dma_hyb) {
        /* (small blocks copied too: the game keeps per-object blocks it rewrites every frame, 480 bytes, behind REF
           tags; the models' vertices, kilobytes, stay where they are. IW_DMA_HYB_MIN: the size referenced from) */
        static int hmin = -1, dmin = -1;
        if (hmin < 0) {
            hmin = getenv("IW_DMA_HYB_MIN") ? atoi(getenv("IW_DMA_HYB_MIN")) : 1024;
            /* (the decimation's: its REF tags' blocks of any size by reference; the per-object blocks too, which the
               draw tasks write, and the next drawn step's draw tasks wait for the draw thread to have read) */
            dmin = getenv("IW_DEC_HYB_MIN") ? atoi(getenv("IW_DEC_HYB_MIN")) : 64;
        }
        extern int g_dec_active, g_menu_async;
        if (g_dec_active || g_menu_async) {
            /* (the decimation's (and character select's, tasks.c): what lies in the game's packet buffer (gp-0x77d0 to gp-0x77cc), which every step
               rewrites from its start, the undrawn ones too (their overlays, the drawing environment), copied;
               the rest (the skinned vertices, the models, the blocks the draw tasks write) by reference: nothing
               else writes it before the next drawn step's draw tasks, which wait for the draw thread) */
            static uint32_t pk_lo, pk_hi, pk_gp;
            uint32_t gp = kernel_main_gp();
            if (gp != pk_gp || !pk_hi) {
                pk_gp = gp;
                uint32_t g = gp & (IW_RAM_SIZE - 1u);
                uint32_t lo, hi;
                memcpy(&lo, g_ram + g - 0x77d0, 4);
                memcpy(&hi, g_ram + g - 0x77cc, 4);
                pk_lo = lo & (IW_RAM_SIZE - 1u);
                pk_hi = hi & (IW_RAM_SIZE - 1u);
                if (pk_hi <= pk_lo) pk_hi = pk_lo = 0;
                rt_log("DMA: the decimation copies what lies in the game's packet buffer, %08x-%08x; the rest by reference", pk_lo, pk_hi);
            }
            uint32_t off = (uint32_t)(p - g_ram);
            if ((off < pk_hi && off + bytes > pk_lo) || bytes < (uint32_t)dmin || (bytes <= 1024 && off >= g_elf_lo && off < g_elf_hi) ||
                (off < PK_B_HI && off + bytes > PK_B_LO))   /* (build 210: the second packet buffer's, copied as the first's) */
                return 0;   /* (build 207: the executable's own small packets copied too: gs_vif1_mix_tag's comment) */
        } else if (!(g_dma_tag_id == 0 || g_dma_tag_id == 3 || g_dma_tag_id == 4) || bytes < (uint32_t)hmin)
            return 0;
    }
    DmaRef r = {(uint32_t)(p - g_ram), bytes, s_dma_check ? dma_sum(p, bytes) : 0, (uint32_t)g_dma_tag_id & 7, {0, 0}, {0, 0}};
    rblk_note(r.off, bytes);
    if (s_tte_pend && kind == Q_VIF1REF) {
        r.pad |= 0x100;
        r.tte[0] = s_tte[0];
        r.tte[1] = s_tte[1];
        s_tte_pend = 0;
    }
    enqueue(kind, &r, sizeof r);
    s_dma_refs++;
    g_dma_zc_bytes += bytes;
    return 1;
}
/* ---- a decimated fight's VIF1 chains in mixed entries (IW_DMA_MIX=1, the default): hw.c's chain walk hands each
   tag here (gs_vif1_mix_tag) instead of through vif1_transfer / gs_ref_vif1 / dma_ref / enqueue one entry a tag
   (~10000 a picture: a third of the drawn step's [PLY] DRAW and SHDW DRAW on the game's thread, and as many entries
   for the draw thread): the tag's VIF codes and its data, copied (the packet buffer's) or by where it lies, go
   into one open entry of up to 64 KB. Only while the transfers end at once (gs_dec_hybrid). ---- */
static int s_mix = -1;
volatile uint32_t g_mix_entries, g_mix_segs;
static uint32_t s_mix_pk_lo, s_mix_pk_hi, s_mix_pk_gp;
int gs_vif1_mix_on(void) {   /* (hw.c, at a VIF1 chain's kick) */
    if (s_mix < 0) {
        s_mix = !(getenv("IW_DMA_MIX") && atoi(getenv("IW_DMA_MIX")) == 0);
        rt_log("DMA: a decimated fight's VIF1 chains %s", s_mix ? "in mixed queue entries (IW_DMA_MIX=0: one a tag)" : "one queue entry a tag (IW_DMA_MIX=0)");
    }
    extern int g_dec_active;
    if (!(s_mix && s_ref && g_gs_threaded && s_dma_hyb && g_dec_active && s_dma_ch == 1 && !s_cq_on && !(g_ab_mask & 65536u)))
        return 0;
    uint32_t gp = kernel_main_gp();
    if (gp != s_mix_pk_gp || !s_mix_pk_hi) {   /* (the game's packet buffer, rewritten every step: copied. Once a chain,
                                                  not at each of its pieces) */
        s_mix_pk_gp = gp;
        uint32_t g = gp & (IW_RAM_SIZE - 1u), lo, hi;
        memcpy(&lo, g_ram + g - 0x77d0, 4);
        memcpy(&hi, g_ram + g - 0x77cc, 4);
        s_mix_pk_lo = lo & (IW_RAM_SIZE - 1u);
        s_mix_pk_hi = hi & (IW_RAM_SIZE - 1u);
        if (s_mix_pk_hi <= s_mix_pk_lo) s_mix_pk_hi = s_mix_pk_lo = 0;
    }
#ifdef IW_PC_DEBUG
    {   /* (IW_PK_LOG=n, PC: the game's packet buffer at the first n chains: is it one, or two in turn?) */
        static int pl = -1;
        if (pl < 0) pl = getenv("IW_PK_LOG") ? atoi(getenv("IW_PK_LOG")) : 0;
        static uint32_t last_lo;
        if (pl > 0 && s_mix_pk_lo != last_lo) {
            pl--;
            last_lo = s_mix_pk_lo;
            extern volatile uint32_t g_task_steps;
            rt_log("pk: step %u: the packet buffer %08x-%08x (gp %08x)", g_task_steps, s_mix_pk_lo, s_mix_pk_hi, gp);
        }
    }
#endif
    return 1;
}
/* ---- build 210: the game's packet buffer and a second one by turns (IW_PK_DUAL=1, the default; =0 not; IW_AB=pkdual:
   not every other period, the third mask's bit 4). The game builds its DMA packets in one 1 MB buffer (F_00128030:
   its start, end and two cursors at gp-0x77d0 / -0x77cc / -0x77c8 / -0x77c4, the first going up from the start, the
   second down from the end), both cursors put back at each step's start (F_001281a0 -> F_001280b0). The decimated
   fight's mixed entries copied what lies there into the draw queue (the game thread's memcpy: ~1.7 ms of a drawn
   step's 14.9 in the ARM model), as the next step writes there from its start before the draw thread is done with
   it (build 207's IW_MIX_PK_REF test). Now the cursors are put back into one of two buffers: the game's, or main
   memory below the executable (0x1000-0x100000: the PS2's kernel's, nothing of the port's or the game's; seen all
   zero through a fight, IW_PK_USE=1): the same one until a step has queued references into it (a drawn one), the
   other from the step after. (Halves of the game's would not do: a fight's step used up to ~360 KB of it.) So the
   steps after a drawn step D write the other buffer, and D's packets stay where they are until the step after the
   next drawn step D'; D''s first draw task copies what the draw thread has not read yet of D into the mirror
   (tasks.c, gs_dq_shadow, the packets with the rest: flag 8, never left to main memory), so the buffer is free again
   once D' is over. The mixed entries refer to the packets where they lie. Checked at each change of buffer: the
   draw thread past the last reference into the buffer it goes to, or that in the mirror; otherwise a wait (the
   report's "packets" line). The second buffer not all zero when first wanted, or a step that used more than 15/16
   of it: not used, for good (logged). ---- */
static int s_pk_dual = -1;           /* (on, off) */
static int s_pk_now;                 /* this step's cursors in one of the two: the mixed entries may refer to its packets */
static uint32_t s_pk_half, s_pk_used;  /* which (0 the game's, 1 the second); the buffers references were queued into since
                                          (bit 0 the game's, bit 1 the second) */
static uint32_t s_pk_mark[2], s_pk_marked[2];   /* the draw queue's end after the last reference into each */
volatile uint32_t g_pk_swaps, g_pk_waits, g_pk_max_kb;   /* (the perf report) */
volatile uint64_t g_pk_wait_us, g_pk_ref_bytes;
/* (build 211) IW_PK_MIRROR=1, the default: the packets copied into the mirror with the rest of what the draw thread has
   still to read at a drawn step's first draw task (210's way); 0: never (MixSeg flags 8 | 4, read from main memory),
   the change of buffer waiting for the draw thread instead: the PC with the draw thread made 30 ms slower a picture
   waited at nearly every change, 170-420 ms a second (a drawn step begins once the draw thread is half through the
   picture before, and the next step's start came before it was through) */
static int s_pk_mirror = -1;
static void pk_free(int x) {   /* the draw thread past the references into buffer x, or those in the mirror */
    if (!s_pk_marked[x])
        return;
    uint32_t mk = s_pk_mark[x];
    s_pk_marked[x] = 0;
    if (gs_dq_reached(mk))
        return;
    if (s_pk_mirror > 0 && s_shadow && (int32_t)(__atomic_load_n(&s_sh_hi, __ATOMIC_ACQUIRE) - mk) >= 0)
        return;   /* (the mirror holds what the draw thread has still to read of them) */
    uint64_t t0 = rt_now_us();
    int was = g_perf_where;
    g_perf_where = PERF_GPUWAIT;
    gs_dq_wait(mk);
    g_perf_where = was;
    g_pk_waits++;
    g_pk_wait_us += rt_now_us() - t0;
}
void __real_F_001281a0(CPU *restrict c, uint8_t *restrict m);
void __wrap_F_001281a0(CPU *restrict c, uint8_t *restrict m) {
    const uint32_t M = IW_RAM_SIZE - 1u;
    uint32_t gp = c->r[28].w[0] & M, w[4];
    if (gp < 0x8000u) {
        __real_F_001281a0(c, m);
        return;
    }
    memcpy(w, g_ram + gp - 0x77d0, 16);   /* (the start, the end, the cursor up, the cursor down) */
    if (s_pk_now && s_pk_half == 1) {   /* (the steps since: what they used of the second buffer) */
        uint32_t used = ((w[2] & M) - PK_B_LO) + (PK_B_HI - (w[3] & M));
        if (used >> 10 > g_pk_max_kb)
            g_pk_max_kb = used >> 10;
        if (used > (PK_B_HI - PK_B_LO) / 16u * 15u) {
            rt_log("DMA: the game's packets: a step used %u KB of the second buffer's %u KB: the game's alone again, copied (IW_PK_DUAL)",
                   used >> 10, (PK_B_HI - PK_B_LO) >> 10);
            s_pk_dual = 0;
        }
    }
#ifdef IW_PC_DEBUG
    {   /* (IW_PK_USE=1, PC: what the steps use of the buffer, logged every 600; and whether anything wrote below the
           executable) */
        static int pu = -1;
        static uint32_t n, mx, mxlo, mxhi;
        static uint64_t sum;
        if (pu < 0) pu = getenv("IW_PK_USE") ? atoi(getenv("IW_PK_USE")) : 0;
        if (pu > 0 && (w[1] & M) > (w[0] & M)) {
            uint32_t b0 = s_pk_now && s_pk_half ? PK_B_LO : (w[0] & M), b1 = s_pk_now && s_pk_half ? PK_B_HI : (w[1] & M);
            uint32_t lo = (w[2] & M) - b0, hi = b1 - (w[3] & M);
            if (lo + hi > mx) mx = lo + hi;
            if (lo > mxlo) mxlo = lo;
            if (hi > mxhi) mxhi = hi;
            sum += lo + hi;
            if (++n == 600) {
                extern volatile uint32_t g_task_steps;
                uint32_t pages = 0, first = ~0u, last = 0;
                for (uint32_t a = 0; a < PK_B_HI; a += 4096u) {
                    if (s_pk_dual > 0 && a >= PK_B_LO) break;
                    const uint64_t *q = (const uint64_t *)(g_ram + a);
                    uint64_t o = 0;
                    for (int i = 0; i < 512; i++) o |= q[i];
                    if (o) { pages++; if (first == ~0u) first = a; last = a; }
                }
                if (pages && first == 0) {   /* (page 0: which words are not zero, once) */
                    static int said;
                    if (!said++) {
                        char b[600];
                        int o = 0;
                        for (uint32_t a = 0; a < 4096 && o < 560; a += 4) {
                            uint32_t v;
                            memcpy(&v, g_ram + a, 4);
                            if (v) o += snprintf(b + o, sizeof b - o, " %03x:%08x", a, v);
                        }
                        rt_log("pk: page 0's words not zero:%s", b);
                    }
                }
                rt_log("pk: step %u: the packet buffer %08x-%08x: a step used %.0f KB on average, at most %u (%u from the start, %u from the end)%s; below the executable %u pages of 4 KB not zero (%08x-%08x)",
                       g_task_steps, w[0], w[1], sum / 1024.0 / n, mx >> 10, mxlo >> 10, mxhi >> 10, s_pk_now ? ", two buffers" : "",
                       pages, first, last);
                n = 0; mx = mxlo = mxhi = 0; sum = 0;
            }
        }
    }
#endif
    __real_F_001281a0(c, m);
    if (s_pk_dual < 0) {
        s_pk_mirror = !(getenv("IW_PK_MIRROR") && atoi(getenv("IW_PK_MIRROR")) == 0);
        s_pk_dual = !(getenv("IW_PK_DUAL") && atoi(getenv("IW_PK_DUAL")) == 0) && g_elf_lo >= PK_B_HI;
        rt_log("DMA: the game's packets %s", s_pk_dual ? "in its buffer and a second one by turns, referred to where they lie (IW_PK_DUAL=0: copied)" :
               "copied into the draw queue (IW_PK_DUAL=0)");
    }
    extern int g_dec_active;
    extern volatile uint32_t g_ab_mask3;
    uint32_t lo = w[0] & M, hi = w[1] & M;
    int want = s_pk_dual > 0 && g_dec_active && s_ref && g_gs_threaded && !(g_ab_mask3 & 16u) && hi > lo && lo >= PK_B_HI;
    if (want && !s_pk_now && !s_pk_marked[1]) {   /* (the second buffer about to be used again: still all zero, or not ours) */
        static int seen;
        if (!seen) {
            seen = 1;
            const uint64_t *q = (const uint64_t *)(g_ram + PK_B_LO);
            uint64_t o = 0;
            for (uint32_t i = 0; i < (PK_B_HI - PK_B_LO) / 8u; i++) o |= q[i];
            if (o) {
                rt_log("DMA: the game's packets: main memory below the executable not all zero: copied (IW_PK_DUAL)");
                s_pk_dual = 0;
                want = 0;
            }
        }
    }
    if (s_pk_now && s_pk_used) {   /* (the buffers' references: the draw queue's end after them; the other one next when
                                      this one has some) */
        uint32_t mk = gs_dq_mark();
        for (uint32_t b = 0; b < 2; b++)
            if (s_pk_used & (1u << b)) {
                s_pk_mark[b] = mk;
                s_pk_marked[b] = 1;
            }
        if (s_pk_used & (1u << s_pk_half)) {
            s_pk_half ^= 1u;
            g_pk_swaps++;
        }
        s_pk_used = 0;
    }
    if (want && (lo != s_pk_lo0 || hi != s_pk_hi0)) {   /* (another buffer of the game's) */
        pk_free(0);
        s_pk_lo0 = lo;
        s_pk_hi0 = hi;
    }
    if (want) {
        pk_free((int)s_pk_half);
        if (s_pk_half) {   /* (the game's start and end stay: only the two cursors go to the second buffer) */
            uint32_t up = (w[0] & ~M) | PK_B_LO, down = (w[0] & ~M) | PK_B_HI;
            memcpy(g_ram + gp - 0x77c8, &up, 4);
            memcpy(g_ram + gp - 0x77c4, &down, 4);
        }
        s_pk_now = 1;
    } else {
        if (s_pk_now) {   /* (the game's buffer alone again: both free first) */
            pk_free(0);
            pk_free(1);
        }
        s_pk_now = 0;
        s_pk_half = 0;
    }
}
static uint32_t s_mix_lim;   /* (IW_DMA_MIX_KB, 8: a mixed entry handed on once this big, so the draw thread is fed
                                as the game goes instead of a whole chain at its end) */
static QHead *mix_open_body(uint32_t need);
/* (the open mixed entry's room known s_mix_ok bytes in: the queue's room and the lines ahead were seen to that far
   on, MIX_AHEAD past what was asked. A fight's chains are ~10000 pieces a picture, most of 32 bytes, and each asked
   the queue again: ~135 instructions a piece on the host, 3% of the game's thread, for an answer that had not
   changed) */
#define MIX_AHEAD 256u
static QHead *s_mix_h;
static uint32_t s_mix_ok;
static inline QHead *mix_open(uint32_t need) {   /* the open mixed entry with room for need more bytes */
    QHead *h = s_open;
    if (__builtin_expect(h != NULL && h == s_mix_h && h->kind == Q_VIF1MIX && h->bytes + need <= s_mix_ok, 1))
        return h;
    EEW_PUSH(EEW_MIXOPEN);
    h = mix_open_body(need);
    EEW_POP();
    return h;
}
static inline void mix_room(Ring *wq, QHead *h, uint32_t upto) {   /* (upto: the entry's bytes with what was asked for) */
    uint32_t pos = RPOS(wq, wq->pos), cap = wq->size - pos - 16u, want = upto + MIX_AHEAD;
    if (cap > s_mix_lim) cap = s_mix_lim;
    if (want > cap) want = cap;
    if (want < upto) want = upto;
    int was = g_perf_where;
    g_perf_where = PERF_GPUWAIT;
    ring_wait_tail(wq, wq->pos + 16 + want + 16);
    g_perf_where = was;
    dq_prefetch(wq, wq->pos + 16 + want);
    s_mix_h = h;
    s_mix_ok = want;
}
static QHead *mix_open_body(uint32_t need) {
    Ring *wq = WQ;
    if (!s_mix_lim) {
        const char *e = getenv("IW_DMA_MIX_KB");
        uint32_t kb = e ? (uint32_t)atoi(e) : 8;
        s_mix_lim = kb >= 1 && kb <= 64 ? kb << 10 : OPEN_MAX;
    }
    if (s_open && s_open->kind == Q_VIF1MIX) {
        uint32_t pos = RPOS(wq, wq->pos), have = s_open->bytes;
        if (have + need <= s_mix_lim && pos + 16 + have + need <= wq->size) {
            mix_room(wq, s_open, have + need);
            return s_open;
        }
    }
    dq_flush();
    int was = g_perf_where;
    g_perf_where = PERF_GPUWAIT;
    if (!s_cq_on && 16 + need + 32 > s_dq.size) {
        s_dq_big_left = 300;
        if (s_dq.size != s_dq_full) {
            g_dq_grows++;
            rt_log_once("dqgrow_mix", "draw queue: a mixed entry's piece of %u KB bigger than its %u KB: the whole queue till the frame ends (draining it first)",
                        need >> 10, s_dq.size >> 10);
        }
        dq_resize(s_dq_full);   /* (as enqueue: an entry bigger than the small ring) */
    }
    uint8_t *d = ring_reserve(wq, Q_VIF1MIX, need);   /* (room for this piece, contiguous; the entry grows from 0) */
    g_perf_where = was;
    QHead *h = (QHead *)d - 1;
    h->bytes = 0;
    h->frame = g_frame_count;
    s_open = h;
    g_mix_entries++;
    if (need <= s_mix_lim && RPOS(wq, wq->pos) + 16 + need <= wq->size)
        mix_room(wq, h, need);
    else {   /* (a piece bigger than an entry is let grow: its room is what was reserved) */
        dq_prefetch(wq, wq->pos + 16 + need);
        s_mix_h = h;
        s_mix_ok = need;
    }
    return h;
}
#ifdef IW_PC_DEBUG
extern void hw_chain_put(uint32_t step, uint32_t tadr, uint64_t tag, const uint8_t *tp, const uint8_t *dp, uint32_t chcr, int ch, int drop, int mix);   /* (hw.c, build 260: the tags' ring) */
#endif
void gs_vif1_mix_tag(const uint32_t *tte, const uint8_t *p, uint32_t bytes) {
    s_ref_drawn = 1;
#ifdef IW_PC_DEBUG
    {   /* (build 260, PC: every piece in the tags' ring too, tag address fffffff0, its place in t1) */
        extern volatile uint32_t g_task_steps;
        hw_chain_put(g_task_steps, 0xfffffff0u, ((uint64_t)(uint32_t)(p ? p - g_ram : 0) << 32) | (bytes / 16u), tte ? (const uint8_t *)tte - 8 : NULL,
                     bytes ? p : NULL, 0, 1, 0, 1);
    }
#endif
    if (!bytes) {   /* (a tag without data: its VIF codes alone) */
        if (tte) {
            QHead *h = mix_open(MIXSEG_DATA_HDR + 16);
            uint8_t *q = (uint8_t *)(h + 1) + h->bytes;
            MixSeg sg = {MIX_DATA, 8, 0, 0, {0, 0}, 0, 0};
            memcpy(q, &sg, MIXSEG_DATA_HDR);
            memcpy(q + MIXSEG_DATA_HDR, tte, 8);
            memset(q + MIXSEG_DATA_HDR + 8, 0, 8);
            h->bytes += MIXSEG_DATA_HDR + 16;
        }
        return;
    }
    uint32_t off = (uint32_t)(p - g_ram);
    int in_ram = p >= g_ram && p + bytes <= g_ram + IW_RAM_SIZE;
    static int pk_ref = -1;   /* (IW_MIX_PK_REF=1, a test: the packet buffer's pieces by reference too, IW_DMA_CHECK to see them change) */
    if (pk_ref < 0) pk_ref = getenv("IW_MIX_PK_REF") && atoi(getenv("IW_MIX_PK_REF")) != 0;
    /* (build 207: and the executable's own small packets, its templates, which it writes again for the next use as soon as
       a transfer is kicked: a fight's picture read back, 0x486460, 80 bytes, BITBLTBUF / TRXPOS / TRXREG / TRXDIR, had
       its source buffer changed from 070 to 000 before the draw thread got to it, IW_DMA_CHECK=1 on the PC) */
    int inpk = (off < s_mix_pk_hi && off + bytes > s_mix_pk_lo) || (off < PK_B_HI && off + bytes > PK_B_LO);
    /* (build 210: the packets of a step whose cursors were in one of the two buffers, by reference: flag 8) */
    int pkref = inpk && s_pk_now && in_ram && pk_within(off, bytes);
    int copy = !in_ram || bytes < 64 || (inpk && !pk_ref && !pkref) ||
               (bytes <= 1024 && off >= g_elf_lo && off < g_elf_hi);
    g_mix_segs++;
    if (copy) {
        uint32_t pad = (bytes + 15) & ~15u, lead = tte ? 16u : 0u;
        /* (a tag's codes in the same piece, in a quadword before its data as the DMA has them: flags 2) */
        QHead *h = mix_open(MIXSEG_DATA_HDR + lead + pad);
        uint8_t *q = (uint8_t *)(h + 1) + h->bytes;
        MixSeg sg = {MIX_DATA, lead + bytes, 0, tte ? 2u : 0u, {0, 0}, 0, 0};
        memcpy(q, &sg, MIXSEG_DATA_HDR);
        if (tte) {
            memset(q + MIXSEG_DATA_HDR, 0, 8);
            memcpy(q + MIXSEG_DATA_HDR + 8, tte, 8);
        }
        {
            EEW_PUSH(EEW_COPY);
            plat_copy(q + MIXSEG_DATA_HDR + lead, p, bytes);
            EEW_POP();
        }
        if (pad > bytes) memset(q + MIXSEG_DATA_HDR + lead + bytes, 0, pad - bytes);
        h->bytes += MIXSEG_DATA_HDR + lead + pad;
        g_perf_queued_bytes += bytes;
    } else {
        QHead *h = mix_open(sizeof(MixSeg));
        MixSeg sg = {MIX_REF, bytes, off, (tte ? 1u : 0u) | (pkref ? (s_pk_mirror ? 8u : 12u) : 0u), {tte ? tte[0] : 0, tte ? tte[1] : 0},
                     s_dma_check ? dma_sum(p, bytes) : 0, 0};
        if (pkref) {
            s_pk_used |= off >= PK_B_LO && off + bytes <= PK_B_HI ? 2u : 1u;
            g_pk_ref_bytes += bytes;
        }
#ifdef IW_PC_DEBUG
        if (s_dma_check && off == 0x486460u) {   /* (the reference that changes: what it was when queued, and who) */
            static unsigned nq;
            if (nq++ < 6) {
                char b[400];
                int o = 0;
                for (uint32_t k = 0; k < bytes && k < 96 && o < 380; k += 4) {
                    uint32_t w;
                    memcpy(&w, p + k, 4);
                    o += snprintf(b + o, sizeof b - o, "%08x%s", w, (k & 15) == 12 ? " | " : " ");
                }
                extern uint32_t g_cur_task;
                rt_log("DMA check: queued %08x (%u bytes, task %08x, tte %08x %08x): %s", off, bytes, g_cur_task, tte ? tte[0] : 0, tte ? tte[1] : 0, b);
            }
        }
#endif
        rblk_note(off, bytes);
        memcpy((uint8_t *)(h + 1) + h->bytes, &sg, sizeof sg);
        h->bytes += sizeof(MixSeg);
        g_dma_zc_bytes += bytes;
        s_dma_refs++;
    }
}
/* ---- (build 219) The models' chains walked beside the game (IW_DMA_DEFER=1, the default; IW_AB=defer, the third mask's
   bit 13, by turns). A model's whole chain is kicked by one call of the game's queue send (FUN_0013b760, from
   FUN_00138900 at 0x138a14 or FUN_00138830 at 0x1388e8: kernel.c's native send marks the kick), and hw.c walked it
   tag by tag on the game's thread into the mixed entry (~2800 tags a fight's step, 8% of the game's thread on the
   Vita with the queue's entries opened). Its tags and data lie in the game's packet buffer (still till the mirror's
   point: build 210) and the models' data (still), so the walk can wait: the kick now queues Q_DEFER and a job (the
   walk's state as the kick found it: the packet buffers' bounds, the transfer's number), and the skinning's helper
   (core 0) walks it into the job's own buffer of mixed segments, as gs_vif1_mix_tag makes them; the draw thread at
   Q_DEFER works them (walking the chain itself if the helper has not begun it), as does the mirror. A read into main
   memory first waits for the walks (their references noted for it). The transfer ends as one with references.
   IW_DEFER_CHECK=1 (PC): each job also walked on the game's thread at the kick, the helper's segments compared. ---- */
typedef struct DeferJob {
    volatile uint32_t state;   /* 0 free, 1 queued, 2 being walked, 3 walked */
    uint32_t tadr, tte, xfer, pk_lo, pk_hi, pk_lo0, pk_hi0;
    int pk_now, pk_mirror;
    uint8_t *buf, *chk;
    uint32_t bytes, cap, chk_bytes, chk_cap;
} DeferJob;
#define DJ_N 32u
static DeferJob s_dj[DJ_N];
static uint32_t s_dj_head;   /* (the game's thread: jobs handed out) */
static int s_defer_on = -1, s_defer_chk;
volatile uint32_t g_defer_jobs, g_defer_by_draw, g_defer_by_game, g_defer_busy, g_defer_chk_bad;
volatile uint32_t g_defer_freed_waits;   /* (build 231: the mirror's waits that ended on a job freed meanwhile) */
volatile uint64_t g_defer_draw_wait_us;
static uint8_t *dj_room(DeferJob *j, uint8_t **buf, uint32_t *cap, uint32_t have, uint32_t need) {
    if (have + need > *cap) {
        uint32_t c = *cap ? *cap : 65536u;
        while (have + need > c) c *= 2;
        uint8_t *b = (uint8_t *)realloc(*buf, c);
        if (!b) return NULL;
        *buf = b;
        *cap = c;
    }
    (void)j;
    return *buf + have;
}
/* one tag's codes and data into the job's segments, as gs_vif1_mix_tag decides (the kick's state) */
static void dj_put(DeferJob *j, uint8_t **buf, uint32_t *cap, uint32_t *have, const uint32_t *tte, const uint8_t *p, uint32_t bytes, int note) {
    if (!bytes) {
        if (tte) {
            uint8_t *q = dj_room(j, buf, cap, *have, MIXSEG_DATA_HDR + 16);
            if (!q) return;
            MixSeg sg = {MIX_DATA, 8, 0, 0, {0, 0}, 0, 0};
            memcpy(q, &sg, MIXSEG_DATA_HDR);
            memcpy(q + MIXSEG_DATA_HDR, tte, 8);
            memset(q + MIXSEG_DATA_HDR + 8, 0, 8);
            *have += MIXSEG_DATA_HDR + 16;
        }
        return;
    }
    uint32_t off = (uint32_t)(p - g_ram);
    int in_ram = p >= g_ram && p + bytes <= g_ram + IW_RAM_SIZE;
    int inpk = (off < j->pk_hi && off + bytes > j->pk_lo) || (off < PK_B_HI && off + bytes > PK_B_LO);
    int within = (off >= j->pk_lo0 && off + bytes <= j->pk_hi0) || (off >= PK_B_LO && off + bytes <= PK_B_HI);
    int pkref = inpk && j->pk_now && in_ram && within;
    int copy = !in_ram || bytes < 64 || (inpk && !pkref) || (bytes <= 1024 && off >= g_elf_lo && off < g_elf_hi);
    if (copy) {
        uint32_t pad = (bytes + 15) & ~15u, lead = tte ? 16u : 0u;
        uint8_t *q = dj_room(j, buf, cap, *have, MIXSEG_DATA_HDR + lead + pad);
        if (!q) return;
        MixSeg sg = {MIX_DATA, lead + bytes, 0, tte ? 2u : 0u, {0, 0}, 0, 0};
        memcpy(q, &sg, MIXSEG_DATA_HDR);
        if (tte) {
            memset(q + MIXSEG_DATA_HDR, 0, 8);
            memcpy(q + MIXSEG_DATA_HDR + 8, tte, 8);
        }
        memcpy(q + MIXSEG_DATA_HDR + lead, p, bytes);
        if (pad > bytes) memset(q + MIXSEG_DATA_HDR + lead + bytes, 0, pad - bytes);
        *have += MIXSEG_DATA_HDR + lead + pad;
    } else {
        uint8_t *q = dj_room(j, buf, cap, *have, sizeof(MixSeg));
        if (!q) return;
        MixSeg sg = {MIX_REF, bytes, off, (tte ? 1u : 0u) | (pkref ? (j->pk_mirror ? 8u : 12u) : 0u), {tte ? tte[0] : 0, tte ? tte[1] : 0}, 0, 0};
        memcpy(q, &sg, sizeof sg);
        *have += sizeof(MixSeg);
        if (note) {   /* (gs_ram_will_write's notes, with the kick's transfer number) */
            for (uint32_t b = off >> RB_SHIFT, e = (off + bytes - 1) >> RB_SHIFT; b <= e; b++)
                s_rblk_xfer[b] = j->xfer;
        }
    }
}
/* the chain from j->tadr, as hw.c's dma_kick_body walks a VIF1 source chain (the models' chains: main memory only) */
static void dj_walk(DeferJob *j, uint8_t **buf, uint32_t *cap, uint32_t *have, int note) {
    uint32_t tadr = j->tadr, asr[2] = {0, 0};
    int sp = 0;
    *have = 0;
    for (int guard = 0; guard < 100000; guard++) {
        uint32_t ta = tadr & 0x01FFFFF0u;
        if ((tadr & 0x80000000u) || ta + 16u > IW_RAM_SIZE)
            break;
        const uint8_t *tp = g_ram + ta;
        uint64_t tag;
        memcpy(&tag, tp, 8);
        uint32_t tqwc = (uint32_t)(tag & 0xFFFF), id = (uint32_t)(tag >> 28) & 7, addr = (uint32_t)(tag >> 32);
        uint32_t mtte[2];
        int has = 0;
        if (j->tte) {
            memcpy(mtte, tp + 8, 8);
            has = 1;
        }
        uint32_t data = 0, next = tadr;
        int end = 0;
        switch (id) {
        case 0: data = addr; end = 1; break;
        case 1: data = tadr + 16; next = tadr + 16 + tqwc * 16; break;
        case 2: data = tadr + 16; next = addr; break;
        case 3: case 4: data = addr; next = tadr + 16; break;
        case 5: data = tadr + 16; if (sp < 2) asr[sp++] = tadr + 16 + tqwc * 16; next = addr; break;
        case 6: data = tadr + 16; if (sp > 0) next = asr[--sp]; else end = 1; break;
        case 7: data = tadr + 16; end = 1; break;
        }
        if (tqwc) {
            uint32_t da = data & 0x01FFFFF0u;
            if (!(data & 0x80000000u) && da + tqwc * 16u <= IW_RAM_SIZE) {
                dj_put(j, buf, cap, have, has ? mtte : NULL, g_ram + da, tqwc * 16, note);
                has = 0;
            }
        }
        if (has)
            dj_put(j, buf, cap, have, mtte, NULL, 0, note);
        tadr = next;
        if (end || ((tag >> 31) & 1))   /* (an IRQ tag ends a chain whose TIE is on: the models' chains' never have) */
            break;
    }
}
/* the job walked, here if no one has begun it (1: walked here) */
/* 1: walked here; 0: walked by another thread; -1: done and freed by the draw thread while this waited (build 231: the
   game thread's dj_shadow waited for 3 only, and a draw thread that walked the job itself set 3, worked it and set 0
   while the game slept between its spins: the game then spun forever on a free slot, the draw thread out of work: the
   Vita's r229g froze at a fight's end so, "the mirror" 100%, where 1) */
static int dj_finish(DeferJob *j) {
    uint32_t one = 1;
    if (__atomic_compare_exchange_n(&j->state, &one, 2u, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        dj_walk(j, &j->buf, &j->cap, &j->bytes, 1);
        __atomic_store_n(&j->state, 3u, __ATOMIC_RELEASE);
        return 1;
    }
    for (int spin = 0;; spin++) {
        const uint32_t st = __atomic_load_n(&j->state, __ATOMIC_ACQUIRE);
        if (st == 3u)
            break;
        if (st == 0u) {
            g_defer_freed_waits++;
            return -1;
        }
#if defined(__arm__)
        __asm__ volatile("yield");
#endif
        if (spin > 20000) { plat_sleep_us(20); spin = 0; }
    }
    return 0;
}
/* (hle_skin.c's helper, between its turns) the jobs queued, walked */
void gs_defer_help(void) {
    for (uint32_t k = 0; k < DJ_N; k++)
        if (__atomic_load_n(&s_dj[k].state, __ATOMIC_ACQUIRE) == 1u) {
            DeferJob *j = &s_dj[k];
            uint32_t one = 1;
            if (!__atomic_compare_exchange_n(&j->state, &one, 2u, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                continue;
            dj_walk(j, &j->buf, &j->cap, &j->bytes, 1);
#ifndef PLATFORM_VITA
            if (s_defer_chk && (j->chk_bytes != j->bytes || memcmp(j->chk, j->buf, j->bytes))) {
                g_defer_chk_bad++;
                rt_log_once("deferchk", "DMA: a model's chain walked beside the game differs from its walk at the kick (%u / %u bytes, chain %08x)",
                            j->bytes, j->chk_bytes, j->tadr);
            }
#endif
            __atomic_store_n(&j->state, 3u, __ATOMIC_RELEASE);
        }
}
/* (the helper's wait: a job queued and not begun; one the draw thread walks is not the helper's to wait for: the
   helper looped without sleeping meanwhile, ahead of the render thread on core 0 on the Vita) */
int gs_defer_pending(void) {
    for (uint32_t k = 0; k < DJ_N; k++)
        if (__atomic_load_n(&s_dj[k].state, __ATOMIC_ACQUIRE) == 1u)
            return 1;
    return 0;
}
/* (gs_ram_will_write) every queued walk done: their references noted */
static void dj_walks_done(void) {
    for (uint32_t k = 0; k < DJ_N; k++) {
        uint32_t st = __atomic_load_n(&s_dj[k].state, __ATOMIC_ACQUIRE);
        if (st == 1u || st == 2u)
            dj_finish(&s_dj[k]);
    }
}
/* (hw.c, a model's VIF1 chain kicked with the mixed entries on) 1: queued to be walked beside the game */
int skin_helper_on(void);
void skin_helper_kick(void);
int gs_vif1_defer(uint32_t tadr, int tte) {
    if (s_defer_on < 0) {
        const char *e = getenv("IW_DMA_DEFER");
        s_defer_on = !(e && atoi(e) == 0);
#ifndef PLATFORM_VITA
        s_defer_chk = getenv("IW_DEFER_CHECK") && atoi(getenv("IW_DEFER_CHECK"));
#endif
        rt_log("DMA: the models' chains %s", s_defer_on ? "walked beside the game (IW_DMA_DEFER=0: at the kick)" : "walked at the kick (IW_DMA_DEFER=0)");
    }
    extern volatile uint32_t g_ab_mask3;
    if (!s_defer_on || (g_ab_mask3 & 8192u) || !g_gs_threaded || s_cq_on || s_dma_ch != 1 || !skin_helper_on())
        return 0;
    DeferJob *j = &s_dj[s_dj_head % DJ_N];
    if (__atomic_load_n(&j->state, __ATOMIC_ACQUIRE) != 0u) {   /* (the draw thread not yet through it: walked at the kick) */
        g_defer_busy++;
        return 0;
    }
    j->tadr = tadr;
    j->tte = (uint32_t)tte;
    j->xfer = s_xfer_no;
    j->pk_lo = s_mix_pk_lo;
    j->pk_hi = s_mix_pk_hi;
    j->pk_lo0 = s_pk_lo0;
    j->pk_hi0 = s_pk_hi0;
    j->pk_now = s_pk_now;
    j->pk_mirror = s_pk_mirror > 0;
    j->bytes = 0;
#ifndef PLATFORM_VITA
    if (s_defer_chk)
        dj_walk(j, &j->chk, &j->chk_cap, &j->chk_bytes, 0);
#endif
    uint32_t k = s_dj_head % DJ_N;
    s_dj_head++;
    s_ref_drawn = 1;
    if (s_pk_now)   /* (its packets lie in this step's buffer, by reference as the walk would have noted) */
        s_pk_used |= 1u << s_pk_half;
    s_dma_refs++;   /* (the transfer ends as one with references: when the draw thread is through it) */
    __atomic_store_n(&j->state, 1u, __ATOMIC_RELEASE);
    enqueue(Q_DEFER, &k, 4);
    skin_helper_kick();
    g_defer_jobs++;
    return 1;
}
/* (the draw thread, Q_DEFER) the job's segments worked, the job free again */
static void defer_process(uint32_t k) {
    DeferJob *j = &s_dj[k % DJ_N];
    uint64_t t0 = 0;
    if (__atomic_load_n(&j->state, __ATOMIC_ACQUIRE) != 3u) {
        t0 = rt_now_us();
        if (dj_finish(j) > 0)
            g_defer_by_draw++;
        g_defer_draw_wait_us += rt_now_us() - t0;
    }
    mix_process(j->buf, j->bytes);
    __atomic_store_n(&j->state, 0u, __ATOMIC_RELEASE);
}
void gs_defer_process_(uint32_t k) { defer_process(k); }
/* (gs_dq_shadow, the game's thread) a deferred chain's references into the mirror, once it is walked */
static void dj_shadow(uint32_t k) {
    DeferJob *j = &s_dj[k % DJ_N];
    if (__atomic_load_n(&j->state, __ATOMIC_ACQUIRE) == 0u)
        return;   /* (the draw thread through it already) */
    const int r = dj_finish(j);
    if (r < 0)
        return;   /* (the draw thread through it while this waited) */
    if (r)
        g_defer_by_game++;
    g_sh_bytes += shadow_segs(j->buf, j->buf + j->bytes);
}
/* hw.c's chain walk: a tag's two VIF codes (TTE) for the draw thread: kept to go with the reference to the tag's
   data, one queue entry for both (1), or not (0: the caller hands them on as before) */
int gs_vif1_tte(const uint32_t *w) {
    if (!s_ref || !g_gs_threaded || s_dma_zc <= 0 || s_dma_ch != 1 || s_cq_on || s_dma_hyb)
        return 0;
    if (s_tte_pend) {   /* (two tags without data between: the first one's codes as they were) */
        s_tte_pend = 0;
        enqueue(Q_VIF1, s_tte, 8);
    }
    ref_frame_check();
    s_ref_drawn = 1;
    s_tte[0] = w[0];
    s_tte[1] = w[1];
    s_tte_pend = 1;
    return 1;
}
/* hw.c (build 206): an undrawn step's VU1 program uploads, gathered from its dropped transfers, to the draw thread
   as a VIF1 stream of their own, copied into the queue (the frame's bookkeeping left alone: they draw nothing).
   0: no queue (hw.c gives them to the VIF at once) */
int gs_vif1_keep(const uint32_t *w, uint32_t nwords) {
    if (!s_ref)
        return 0;
    ref_submit(Q_VIF1, w, nwords * 4);
    return 1;
}
int gs_ref_vif1(const uint32_t *w, uint32_t n) {
    if (!s_ref)
        return 0;
    ref_frame_check();
    s_ref_drawn = 1;
    if (s_dma_ch == 1 && dma_ref(Q_VIF1REF, w, n * 4))
        return 1;
    ref_submit(Q_VIF1, w, n * 4);
    return 1;
}

/* hw.c's dma_kick of channel 1 (VIF1) or 2 (GIF): before, and after (1: the draw thread will end the transfer) */
void gs_dma_begin(int ch) {
    if (s_dma_zc < 0) {
        const char *e = getenv("IW_DMA_COPY");
        /* (copies by default: the game waits for its transfers, so with references it waits for the draw
           thread, which can be a frame or two behind (it waits for the GS thread, which waits for the display).
           Worse, its vertical blank handler swaps the buffers with sceGsPutDrawEnv, which polls the GIF channel
           until it ends: run by the timer thread while the game's threads all wait, that stopped the timer
           thread, and with it the vertical blanks, for most of each frame; on the Vita the game went from 57 to
           17 pictures a second in the intro, 1-2 in the title screen) */
#ifdef PLATFORM_VITA
        s_dma_mode = e ? atoi(e) : 2;   /* (VIF1's by reference: the same pictures/s as copies in a demo fight, the
                                           game's thread a fifth busy instead of two fifths, build 43) */
#else
        s_dma_mode = e ? atoi(e) : 1;
#endif
        s_dma_zc = s_dma_mode == 0 || s_dma_mode >= 2;
        s_dma_hyb = s_dma_mode == 4;
        if ((s_dma_mode == 6 || s_dma_mode == 7) && g_gs_threaded && !s_cq_on) {
            dq_flush();
            ring_drain(&s_dq);
            ring_init(&s_cq, 4u << 20);
            s_cq.game_writes = 1;
            s_dq.game_writes = 0;
            {   /* IW_CQ_DQ_KB (a power of two, 256 or more): the draw queue's size with the copier (the whole 16 MB
                   by default; smaller keeps what the copier wrote in the L2 till the draw thread reads it) */
                const char *qk = getenv("IW_CQ_DQ_KB");
                uint32_t kb = qk ? (uint32_t)atoi(qk) : 0;
                while (kb & (kb - 1)) kb &= kb - 1;
                uint32_t full = s_dq_full ? s_dq_full : (16u << 20);
                dq_resize(kb >= 256 && (kb << 10) < full ? kb << 10 : full);
                rt_log("DMA: the draw queue %u KB with the copier (IW_CQ_DQ_KB)", s_dq.size >> 10);
            }
            s_cq_on = 1;
            plat_thread_create("copier", copier_thread, NULL, 256, 0);
            rt_log("DMA: VIF1 data copied by a thread of its own (IW_DMA_COPY=6), the transfer ended once it has");
        }
        s_dma_gif_refs = s_dma_mode == 0;
        e = getenv("IW_DMA_CHECK");
        s_dma_check = e && atoi(e) != 0;
        e = getenv("IW_DMA_EARLY");   /* (testing) references, but the transfer ends at once as with copies */
        s_dma_early = e && atoi(e) != 0;
        rt_log("DMA: the VIF1 / GIF channels' data %s", !s_dma_zc ? "copied" : s_dma_gif_refs ? "passed by reference (the channel busy until the draw thread has it)" :
               "VIF1's passed by reference (the channel busy until the draw thread has it), GIF's copied");
    }
    s_dma_ch = ch;
    s_dma_refs = 0;
    __atomic_store_n(&s_xfer_no, s_xfer_no + 1, __ATOMIC_RELAXED);   /* (gs_ram_will_write) */
    tr_ev('K', (uint8_t)ch, 0);
}
int gs_dma_end(int ch) {
    if (s_tte_pend) {
        s_tte_pend = 0;
        enqueue(Q_VIF1, s_tte, 8);
    }
    s_dma_ch = -1;
    tr_ev('E', (uint8_t)ch, (uint32_t)s_dma_refs);
    if (g_gs_threaded)
        dq_flush();   /* the transfer's data to the draw thread now */
    if (s_dma_refs && g_gs_threaded && !s_cq_on) {   /* (gs_ram_will_write: where the draw thread is done with this transfer) */
        ring_flush_lazy(&s_dq);
        __atomic_store_n(&s_xfer_mark[s_xfer_no & 1023], s_dq.whead, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&s_xfer_done, s_xfer_no, __ATOMIC_RELEASE);
    if (s_dma_refs == 0 || s_dma_early || s_dma_hyb)
        return 0;
    __atomic_add_fetch(&s_dma_outstanding[ch], 1, __ATOMIC_SEQ_CST);
    uint32_t c = (uint32_t)ch;
    enqueue(Q_DMADONE, &c, 4);
    return 1;
}

/* ---- the L2 prefetcher (IW_L2PF=1): a thread on the game's core, below the game's threads (it runs while they
   sleep: most of a fight's picture, 45 of 66 ms), walks the draw queue ahead of the draw thread and reads the VIF1
   data its references point at into the second-level cache, which the cores share. A fight's VIF data, ~3 MB a
   picture that the game's thread wrote up to tens of milliseconds before, came from main memory at the draw thread's
   pace: its VIF read-ahead and unpacks were a third of its time (r73a's timeline: the draw thread at work 47-52 ms a
   picture, the game's 22, one after the other). At most IW_L2PF_KB (256) ahead of the draw thread. IW_AB=l2pf: off
   every other perf period. ---- */
extern volatile uint32_t g_ab_mask;
static int s_l2pf = -1;
volatile uint64_t g_l2pf_bytes;           /* (the perf report) data read ahead */
volatile uint32_t g_l2pf_behind;          /* times the draw thread got there first */
volatile uint64_t g_l2pf_seq_bytes;       /* read after the last reference (IW_L2PF_SEQ_KB) */
static volatile uint32_t s_l2pf_sink;
static void l2pf_touch(const uint8_t *p, uint32_t n) {
    const uint8_t *e = p + n;
    p = (const uint8_t *)((uintptr_t)p & ~(uintptr_t)31);
    uint32_t s = 0;
    for (; p + 256 <= e; p += 256) {   /* (eight lines' loads in flight at once) */
        s += p[0] + p[32] + p[64] + p[96];
        s += p[128] + p[160] + p[192] + p[224];
    }
    for (; p < e; p += 32)
        s += p[0];
    s_l2pf_sink += s;
}
#define L2PF_N 2048
/* (the references read ahead lately, by where and how long, with the queue position they were read for: one the draw
   thread has not reached yet is still in the L2, and is not read again. A fight's picture refers to the same
   vertices once a pass (the model, its outline, its shadow): r108a's l2pf read 23-237 MB/s, 866 in the fight's
   heavy end, against the ~70 MB/s the pictures' references hold, the memory the threads share. IW_L2PF_DEDUP=0 or
   IW_AB=l2dd: not) */
static uint32_t s_l2d_key[1024], s_l2d_pos[1024];
static int s_l2d_on = -1;
volatile uint64_t g_l2pf_dedup_bytes;
static inline int l2pf_seen(uint32_t off, uint32_t bytes, uint32_t pos, uint32_t tail) {
    if (s_l2d_on < 0)
        s_l2d_on = !(getenv("IW_L2PF_DEDUP") && atoi(getenv("IW_L2PF_DEDUP")) == 0);
    if (!s_l2d_on || (g_ab_mask & 2097152u))
        return 0;
    uint32_t key = off ^ (bytes << 25) ^ (bytes >> 7), idx = (key * 2654435761u) >> 22;
    if (s_l2d_key[idx] == key && (int32_t)(s_l2d_pos[idx] - tail) > 0 && (int32_t)(pos + 1 - s_l2d_pos[idx]) >= 0) {
        g_l2pf_dedup_bytes += bytes;
        return 1;
    }
    s_l2d_key[idx] = key;
    s_l2d_pos[idx] = pos + 1;   /* (the entry's: the draw thread is past it once its tail is) */
    return 0;
}
static void l2pf_thread(void *arg) {
    (void)arg;
    static uint32_t epos[L2PF_N], ebytes[L2PF_N];
    uint32_t eh = 0, et = 0, out = 0, pos = 0;
    const char *e = getenv("IW_L2PF_KB");
    uint32_t limit = (e ? (uint32_t)atoi(e) : 256) << 10;
    /* IW_L2PF_SEQ_KB: with nothing queued, the memory after the last reference read too (the game writes its packets
       one after another: the next transfer's are likely there, before it is kicked) */
    e = getenv("IW_L2PF_SEQ_KB");
    uint32_t seq_lim = (e ? (uint32_t)atoi(e) : 0) << 10, str_end = 0, pf_to = 0;
    /* (the stream: the big references, a fight's skinned vertices the game writes one after another: their latest end,
       and how far past it was read) */
    int idle = 0;
    for (;;) {
        if (s_cq_on || (g_ab_mask & 32)) {
            plat_sleep_us(2000);
            pos = __atomic_load_n(&s_dq.tail, __ATOMIC_ACQUIRE);
            eh = et = out = 0;
            continue;
        }
        uint32_t tail = __atomic_load_n(&s_dq.tail, __ATOMIC_ACQUIRE);
        while (et != eh && (int32_t)(tail - epos[et % L2PF_N]) >= 0) {
            out -= ebytes[et % L2PF_N];
            et++;
        }
        if ((int32_t)(pos - tail) < 0) {   /* (the draw thread got there first) */
            pos = tail;
            eh = et = out = 0;
            g_l2pf_behind++;
        }
        uint32_t head = __atomic_load_n(&s_dq.head, __ATOMIC_ACQUIRE);
        if (pos == head && str_end && pf_to < str_end + seq_lim && pf_to + 4096 <= IW_RAM_SIZE && !(g_ab_mask & 128)) {
            l2pf_touch(g_ram + pf_to, 4096);
            g_l2pf_seq_bytes += 4096;
            pf_to += 4096;
            continue;
        }
        if (pos == head || out >= limit || eh - et >= L2PF_N) {
            if (++idle < 2000) {
                __asm__ volatile("" ::: "memory");
#if defined(__arm__)
                __asm__ volatile("yield");
#endif
            } else {
                plat_sleep_us(100);
                idle = 0;
            }
            continue;
        }
        idle = 0;
        const QHead *h = (const QHead *)(s_dq.buf + RPOS(&s_dq, pos));
        uint32_t kind = h->kind, bytes = h->bytes;
        if (kind == Q_WRAP) {
            pos += s_dq.size - RPOS(&s_dq, pos);
            continue;
        }
        if (bytes > s_dq.size) {   /* (overwritten under us: start again where the draw thread is) */
            pos = __atomic_load_n(&s_dq.tail, __ATOMIC_ACQUIRE);
            eh = et = out = 0;
            continue;
        }
        uint32_t next = pos + 16 + ((bytes + 15) & ~15u);
        if (kind == Q_VIF1REF) {
            DmaRef r;
            memcpy(&r, h + 1, sizeof r);
            if (r.bytes <= (1u << 20) && r.off < IW_RAM_SIZE && r.off + r.bytes <= IW_RAM_SIZE) {
                if (!l2pf_seen(r.off, r.bytes, pos, tail)) {
                    l2pf_touch(g_ram + r.off, r.bytes);
                    g_l2pf_bytes += r.bytes;
                }
                if (r.bytes >= 2048) {   /* (the stream goes on if it is within a megabyte of it; else a new one) */
                    uint32_t end = (r.off + r.bytes + 31) & ~31u;
                    if (str_end && r.off + (1u << 20) > str_end && r.off < str_end + (1u << 20)) {
                        if (end > str_end)
                            str_end = end;
                    } else
                        str_end = end;
                    if (pf_to < str_end || pf_to > str_end + seq_lim + 4096)
                        pf_to = str_end;
                }
                epos[eh % L2PF_N] = next;
                ebytes[eh % L2PF_N] = r.bytes;
                out += r.bytes;
                eh++;
            }
        } else if (kind == Q_VIF1MIX) {   /* (a mixed entry's references, all of them) */
            const uint8_t *m = (const uint8_t *)(h + 1), *me = m + (bytes <= OPEN_MAX ? bytes : 0);
            uint32_t sum = 0;
            while (m + MIXSEG_DATA_HDR <= me) {
                const MixSeg *sg = (const MixSeg *)m;
                if (sg->type == MIX_DATA) {
                    m += MIXSEG_DATA_HDR + ((sg->bytes + 15) & ~15u);
                    continue;
                }
                m += sizeof(MixSeg);
                if (sg->bytes <= (1u << 20) && sg->off < IW_RAM_SIZE && sg->off + sg->bytes <= IW_RAM_SIZE) {
                    if (!l2pf_seen(sg->off, sg->bytes, pos, tail)) {
                        l2pf_touch(g_ram + sg->off, sg->bytes);
                        sum += sg->bytes;
                    }
                }
            }
            if (sum) {
                g_l2pf_bytes += sum;
                epos[eh % L2PF_N] = next;
                ebytes[eh % L2PF_N] = sum;
                out += sum;
                eh++;
            }
        }
        pos = next;
    }
}
static void l2pf_start(void) {
    const char *e = getenv("IW_L2PF");
#ifdef PLATFORM_VITA
    s_l2pf = e ? atoi(e) != 0 : 0;   /* (r75ab: a fight's pictures drawn 11% more often with it, then; r104a (on core 0)
                                        and r115k (on the game's core, by turns): no difference, while it read 220-660 MB/s
                                        (r115i) and took 13-20% of the game's core: off) */
#else
    s_l2pf = e ? atoi(e) != 0 : 0;
#endif
    if (s_l2pf) {
        plat_thread_create("l2pf", l2pf_thread, NULL, 64, 0);
        rt_log("DMA: the VIF1 data read into the L2 ahead of the draw thread (IW_L2PF, %s KB ahead)",
               getenv("IW_L2PF_KB") ? getenv("IW_L2PF_KB") : "256");
    }
}

/* ---- the GS thread: the GIF packets the draw thread's VIF and VU1 programs send the GS, turned into the GPU's
   list ---- */
void Gs_Gif(const uint8_t *p, uint32_t qwc);
void GsRef_FrameEndGs(void);
enum { G_GIF = 1, G_FRAME, G_SKIP, G_GIFTOK, G_GIFHINT };
typedef struct GTok { uint64_t h; uint32_t len; const uint8_t *p; } GTok;   /* (an upload token, gs_stage_gif) */
void Gs_GifToken(uint64_t th, uint32_t len, const uint8_t *src);
void Gs_GifHint(uint64_t th, uint32_t len);
uint64_t Gs_TokenHash(const uint8_t *p, uint32_t n);
volatile uint64_t g_perf_gs_us;

/* The VU1 programs' packets (thousands a frame, a few hundred bytes each) are gathered into one entry, published
   when it reaches GOPEN_PUBLISH bytes, when the GS thread has nothing left to do, or before anything else goes into
   the queue: each entry costs both threads their memory barriers. (The GIF keeps its state from one run of data
   to the next, so packets back to back in one entry are the same to it as one after the other.) */
static QHead *s_gopen;               /* the entry being filled (not yet published) */
static uint32_t s_gpend;             /* bytes reserved in it by gs_stage_reserve, not yet committed */
#define GOPEN_MAX (s_gq.size >= (256u << 10) ? (64u << 10) : s_gq.size >> 2)   /* (a quarter of a small queue) */
#define GOPEN_PUBLISH (12u << 10)
extern volatile int g_hv_co_open;   /* (gs_vu1.c: a block of strips run together, not finished yet) */
void hv_co_close(void);
static void gq_flush(void) {
    if (__builtin_expect(g_hv_co_open, 0))
        hv_co_close();   /* (finished before the GS thread is given what precedes it) */
    if (!s_gopen)
        return;
    s_gq.need = 16 + ((s_gopen->bytes + 15) & ~15u);
    s_gopen = NULL;
    ring_commit(&s_gq);
}

/* The GS queue's memory is written a cache line at a time by the VU1 programs' vertices and packets: each line
   the cores do not have is read from memory first (they do not prefetch), so the lines ahead of the writer are
   asked for (for writing) a kilobyte ahead. IW_GQ_PREFETCH=0: not. */
static uint32_t s_gq_pf;   /* the queue position (bytes, counting on) the lines are asked for up to */
volatile uint32_t g_ab_mask;   /* (IW_AB, gs_vu1.c's report: features off this period) */
volatile uint32_t g_ab_mask3;  /* (build 208: names3, IW_AB=nvdir) */
volatile uint32_t g_ab_pic_bit3;   /* (build 229, IW_AB_PIC=1: the draw thread flips this bit of g_ab_mask3 each drawn picture) */
volatile uint32_t g_ab_pic_bit1;   /* (build 230: and this bit of g_ab_mask) */
volatile uint32_t g_ab_mask2;  /* (the same, the names past the first 32) */
static int s_gq_pfon = -1;
static inline void gq_prefetch(uint32_t at) {   /* at: where the writer is (counting on) */
    if (s_gq_pfon < 0)
        s_gq_pfon = getenv("IW_GQ_PREFETCH") && atoi(getenv("IW_GQ_PREFETCH")) != 0;   /* (off: r115i, the GS queue's PLDW
                                                                                      stalled the draw thread (r108a's samples sat after it); drawn 20.1
                                                                                      a period without against 19.4 with, the draw thread's waits for
                                                                                      the GS thread lower) */
    if (!s_gq_pfon || (g_ab_mask & 1))
        return;
    uint32_t want = at + 1024;
    if ((int32_t)(s_gq_pf - at) < 0 || (int32_t)(s_gq_pf - want) > 4096)
        s_gq_pf = at & ~31u;
    for (; (int32_t)(want - s_gq_pf) > 0; s_gq_pf += 32)
        PREFETCH_W(s_gq.buf + RPOS(&s_gq, s_gq_pf));
}

/* room for `bytes` of a packet (filled by the caller, then gs_stage_commit) */
uint8_t *gs_stage_reserve(uint32_t bytes) {
    if (__builtin_expect(g_hv_co_open, 0))
        hv_co_close();   /* (nothing goes into the stream after an open block of strips) */
    if (s_gopen) {
        uint32_t pos = RPOS(&s_gq, s_gq.pos), have = s_gopen->bytes;
        if (have + bytes <= GOPEN_MAX && pos + 16 + have + bytes <= s_gq.size) {
            uint8_t w = g_draw_where;
            g_draw_where = DRW_WAIT_;
            ring_wait_tail(&s_gq, s_gq.pos + 16 + have + bytes + 16);
            g_draw_where = w;
            s_gpend = bytes;
            gq_prefetch(s_gq.pos + 16 + have + bytes);
            return (uint8_t *)(s_gopen + 1) + have;
        }
        gq_flush();
    }
    uint8_t w = g_draw_where;
    g_draw_where = DRW_WAIT_;
    uint8_t *d = ring_reserve(&s_gq, G_GIF, bytes);
    g_draw_where = w;
    s_gopen = (QHead *)d - 1;
    s_gopen->bytes = 0;
    s_gpend = bytes;
    gq_prefetch(s_gq.pos + 16 + bytes);
    return d;
}

/* The GS queue's size: 8 MB, or IW_GQ_KB (a power of two) so that what the draw thread writes is still in the 2 MB
   second-level cache when the GS thread reads it; IW_GQ_AB=1 (the Vita's default for now, with 1024): the one and
   the other by turns, each perf report period (the queue emptied at a frame's end to change). */
static uint32_t s_gq_full, s_gq_small;
static int s_gq_ab = -1;
volatile int g_gq_small_turn;
int gs_gq_report_toggle(void) {   /* the size in the period that ended (KB); the other one next if by turns */
    int was = (int)(s_gq.size >> 10);
    if (s_gq_ab > 0)
        g_gq_small_turn = !g_gq_small_turn;
    return was;
}
static void gq_size_frame(void) {   /* (the draw thread, at a frame's end, nothing open) */
    if (s_gq_ab < 0) {
        s_gq_full = s_gq.size;
        const char *e = getenv("IW_GQ_KB"), *ab = getenv("IW_GQ_AB");
#ifdef PLATFORM_VITA
        uint32_t kb = e ? (uint32_t)atoi(e) : 256;   /* (r73b: 128 KB drew a fight's pictures 15% faster than 512 KB: the
                                                        draw thread's stores into the queue hit the L2; r117b: 256 against
                                                        128 by turns, drawn 20.2 against 18.9 a period, the draw thread
                                                        waiting for the GS thread 29-153 ms/s against 89-165) */
        s_gq_ab = ab ? atoi(ab) : 0;   /* (test 51: 1 MB and 8 MB the same; the small one kept) */
#else
        uint32_t kb = e ? (uint32_t)atoi(e) : 0;
        s_gq_ab = ab ? atoi(ab) : 0;
#endif
        while (kb & (kb - 1)) kb &= kb - 1;   /* (a power of two) */
        s_gq_small = kb >= 64 && (kb << 10) < s_gq_full ? kb << 10 : 0;   /* (64 KB or more: IW_GQ_KB) */
        {   /* IW_GQ_KB2: the other size by turns with IW_GQ_AB=1 (8 MB, the whole queue, by default) */
            const char *e2 = getenv("IW_GQ_KB2");
            uint32_t k2 = e2 ? (uint32_t)atoi(e2) : 0;
            while (k2 & (k2 - 1)) k2 &= k2 - 1;
            if (k2 >= 64 && (k2 << 10) < s_gq_full)
                s_gq_full = k2 << 10;
        }
        if (!s_gq_small)
            s_gq_ab = 0;
        g_gq_small_turn = s_gq_small != 0;
        if (s_gq_ab)
            rt_log("GS queue: %u KB, and %u KB by turns (IW_GQ_AB=1, IW_GQ_KB2)", s_gq_small >> 10, s_gq_full >> 10);
        else
            rt_log("GS queue: %u KB", (s_gq_small ? s_gq_small : s_gq_full) >> 10);
    }
    uint32_t want = g_gq_small_turn && s_gq_small ? s_gq_small : s_gq_full;
    if (want != s_gq.size) {
        uint8_t w = g_draw_where;
        g_draw_where = DRW_WAIT_;
        ring_drain(&s_gq);
        g_draw_where = w;
        __atomic_store_n(&s_gq.size, want, __ATOMIC_SEQ_CST);   /* (the reader is waiting: it reads it after the next head) */
        s_gq_pf = s_gq.head;
    }
}
void gs_stage_commit_bytes(uint32_t bytes);
void gs_stage_commit(void) {
    gs_stage_commit_bytes(s_gpend);
}
/* the same with fewer bytes than were reserved (the first ones) */
void gs_stage_commit_bytes(uint32_t bytes) {
    s_gopen->bytes += bytes;
    s_gpend = 0;
    /* published now if big enough, or if the GS thread has done everything published (it would wait for this) */
    static int nob = -1;
    if (nob < 0) nob = getenv("IW_NO_GBATCH") != NULL;
    /* (tail looked at only while the GS thread is out of work: its line changes at every entry the GS thread is
       done with, and reading it at every commit, thousands a frame, was a miss each time it was busy) */
    if (nob || s_gopen->bytes >= GOPEN_PUBLISH ||
        (__atomic_load_n(&s_gq.idle, __ATOMIC_RELAXED) && __atomic_load_n(&s_gq.tail, __ATOMIC_ACQUIRE) == s_gq.head))
        gq_flush();
}

/* ---- the game's pictures, as the draw thread sees them: the FRAME register (where the GS draws) set through
   PATH2/PATH3 packets (A+D). A picture ends when the game draws into the displayed buffer (its last pass copies
   its picture there) and the next begins when it draws elsewhere again. ---- */
volatile uint32_t g_frame_sets_p23, g_frame_sets_all;   /* (FRAME writes seen here, and at the GS) */
static void pic_start(void);
static uint32_t disp_fbp_draw(void) {   /* (the draw thread: the displayed buffer, from the display registers queued) */
    uint64_t pmode = s_disp[0];
    uint64_t dispfb = s_disp[((pmode & 2) ? 0x90 : 0x70) >> 3];
    return (uint32_t)(dispfb & 0x1FF);
}
static int s_pic_end;                                    /* the displayed buffer drawn into: the picture's last pass */
static struct { uint32_t left, nreg, flg, reg, total; uint64_t regs; } s_gscan;   /* the GIF tag being walked */
static uint32_t s_draw_fbp = ~0u;                        /* where the game draws now (FRAME_1's FBP) */
/* (build 211) a PACKED tag's registers: 1 all A+D, 0 none, 2 some (walked a register at a time): a fight's short runs
   are ~85% register lists (A+D only: 8-15 a tag), each quadword's register worked out and tested before */
static uint8_t s_gscan_mode = 2;
static inline __attribute__((always_inline)) uint32_t nib_not_e(uint32_t x) {   /* (bit 3 of each nibble: it is not E) */
    x ^= 0xEEEEEEEEu;
    return (((x & 0x77777777u) + 0x77777777u) | x) & 0x88888888u;
}
static inline __attribute__((always_inline)) uint32_t gscan_mode(uint64_t regs, uint32_t nreg) {
    uint32_t lo = (uint32_t)regs;
    if (nreg == 1)
        return (lo & 15u) == 0xEu;
    uint32_t ml = nreg >= 8 ? 0x88888888u : 0x88888888u >> (32 - 4 * nreg);
    uint32_t mh = nreg <= 8 ? 0u : nreg >= 16 ? 0x88888888u : 0x88888888u >> (64 - 4 * nreg);
    uint32_t nl = nib_not_e(lo) & ml, nh = mh ? nib_not_e((uint32_t)(regs >> 32)) & mh : 0u;
    return (nl | nh) == 0 ? 1u : (nl == ml && nh == mh) ? 0u : 2u;
}
static inline void gscan_ad(const uint8_t *p) {   /* (an A+D quadword: FRAME_1 / FRAME_2 looked for) */
    uint32_t addr = p[8];
    if (addr == 0x4C || addr == 0x4D) {
        uint32_t fbp;
        memcpy(&fbp, p, 4);
        fbp &= 0x1FF;
        g_frame_sets_p23++;
        if (addr == 0x4C) {
            s_draw_fbp = fbp;
            if (fbp == disp_fbp_draw())
                s_pic_end = 1;
            else if (s_pic_end) {   /* (drawing elsewhere after the copy: the next picture) */
                s_pic_end = 0;
                pic_start();
            }
        }
#ifdef IW_PC_DEBUG
        {   /* IW_FRAME_SEQ=f: from frame f on, the FRAME settings between vertical blanks (a few) */
            static int from = -2;
            if (from == -2) from = getenv("IW_FRAME_SEQ") ? atoi(getenv("IW_FRAME_SEQ")) : -1;
            if (from >= 0 && g_frame_count >= (uint32_t)from && g_frame_count < (uint32_t)from + 40) {
                uint32_t fbw = 0, psm = 0, w0, w1;
                memcpy(&w0, p, 4); memcpy(&w1, p + 4, 4);
                fbw = (w0 >> 16) & 0x3F; psm = (w0 >> 24) & 0x3F;
                rt_log("frameseq: vb %u FRAME_%d fbp %03x fbw %u psm %u mask %08x", g_frame_count, addr - 0x4B, fbp, fbw, psm, w1);
            }
        }
#endif
    }
}
static uint32_t gif_scan(const uint8_t *p, uint32_t qwc) {   /* (returns the IMAGE quadwords passed over) */
    uint32_t img = 0;
    extern volatile uint32_t g_ab_mask3;
    const int fast = !(g_ab_mask3 & 64u);   /* (IW_AB=gscan: a register at a time by turns) */
    for (uint32_t q = 0; q < qwc; q++, p += 16) {
        if (s_gscan.left && s_gscan.flg != 0) {   /* (REGLIST / IMAGE data: no A+D in it, passed over at once: character
                                                     select's pictures, 1.8 MB of them a picture, were walked a quadword
                                                     at a time) */
            uint32_t n = s_gscan.left < qwc - q ? s_gscan.left : qwc - q;
            if (s_gscan.flg == 2)
                img += n;
            s_gscan.left -= n;
            q += n - 1;
            p += (n - 1) * 16;
            continue;
        }
        if (s_gscan.left && s_gscan_mode != 2 && fast) {   /* (PACKED, its registers all A+D or none) */
            uint32_t n = s_gscan.left < qwc - q ? s_gscan.left : qwc - q;
            if (s_gscan_mode == 1) {
                uint32_t k = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
                /* (build 222: four quadwords' register bytes looked at in one; a FRAME among them, one by one: this loop
                   was ~15% of the draw thread's work on the queue's DIRECT pieces in the ARM model, d222c3) */
                for (; k + 4 <= n; k += 4) {
                    uint32x4x4_t v = vld4q_u32((const uint32_t *)(const void *)(p + 16 * k));
                    uint32x4_t m = vceqq_u32(vandq_u32(v.val[2], vdupq_n_u32(0xFEu)), vdupq_n_u32(0x4Cu));
                    uint32x2_t o = vorr_u32(vget_low_u32(m), vget_high_u32(m));
                    if (__builtin_expect(vget_lane_u32(vpmax_u32(o, o), 0) != 0, 0))
                        for (uint32_t j = k; j < k + 4; j++)
                            if ((p[16 * j + 8] & 0xFEu) == 0x4Cu)
                                gscan_ad(p + 16 * j);
                }
#endif
                for (; k < n; k++)
                    if ((p[16 * k + 8] & 0xFEu) == 0x4Cu)
                        gscan_ad(p + 16 * k);
            }
            {   /* (A+D packets: one register, no division; the others' by a reciprocal, build 224: the library's division
                   ~430 a picture; exact for t < 2^28, the register count at most 16) */
                static const uint32_t rcp[17] = {0, 0, 0x80000000u, 0x55555556u, 0x40000000u, 0x33333334u, 0x2AAAAAABu, 0x24924925u,
                                                 0x20000000u, 0x1C71C71Du, 0x1999999Au, 0x1745D175u, 0x15555556u, 0x13B13B14u,
                                                 0x12492493u, 0x11111112u, 0x10000000u};
                uint32_t d = s_gscan.nreg, t = s_gscan.reg + n;
                s_gscan.reg = d == 1 ? 0 : t - (uint32_t)(((uint64_t)t * rcp[d]) >> 32) * d;
            }
            s_gscan.left -= n;
            q += n - 1;
            p += (n - 1) * 16;
            continue;
        }
        if (!s_gscan.left) {   /* a tag */
            uint64_t lo, hi;
            memcpy(&lo, p, 8);
            memcpy(&hi, p + 8, 8);
            uint32_t nloop = (uint32_t)(lo & 0x7FFF), flg = (uint32_t)((lo >> 58) & 3), nreg = (uint32_t)((lo >> 60) & 15);
            if (!nreg) nreg = 16;
            s_gscan.flg = flg;
            s_gscan.nreg = nreg;
            s_gscan.regs = hi;
            s_gscan.reg = 0;
            s_gscan.left = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
            s_gscan.total = s_gscan.left;
            s_gscan_mode = flg == 0 ? (uint8_t)gscan_mode(hi, nreg) : 2u;
            continue;
        }
        if (s_gscan.flg == 0) {
            uint32_t r = (uint32_t)((s_gscan.regs >> (4 * s_gscan.reg)) & 15);
            if (r == 0xE)
                gscan_ad(p);
            if (++s_gscan.reg >= s_gscan.nreg)
                s_gscan.reg = 0;
        }
        s_gscan.left--;
    }
    return img;
}

/* GIF packets for the GS: to the GS thread, or straight to the GS */
static void stage_raw(const uint8_t *p, uint32_t qwc);
static void stage_small(uint32_t kind, const void *payload, uint32_t bytes) {
    gq_flush();
    uint8_t w = g_draw_where;
    g_draw_where = DRW_WAIT_;
    uint8_t *d = ring_reserve(&s_gq, kind, bytes);
    g_draw_where = w;
    memcpy(d, payload, bytes);
    ring_commit(&s_gq);
}
/* ---- Upload tokens (gs_core.c's Gs_GifToken): a picture's bytes that lie in the game's memory (VIF1 DIRECT data,
   by reference), whole in one piece, 4 KB or more, are hashed here; when the same bytes went to the GS thread
   lately (within the last few MB of pictures sent whole, so that they are still in its pool), only the hash goes.
   The start screen sends 2 MB of the same pictures every frame through this thread: copied into the GS queue (512
   KB), then copied again by the GS thread and hashed, and the draw thread waited for the room while the game waited
   for the draw thread. IW_GS_TOKENS=0: off. ---- */
#define TOKS_N 4096
#define TOK_MIN_QW 256                 /* (4 KB) */
/* (build 211) IW_TOK_MIN_QW (64, 1 KB): the smallest picture sent as a token; under TOK_MIN_QW hashed whole, never by the
   sample (a CLUT's colours changed between the sampled blocks would keep the old ones). The fight's short runs were 63 KB
   of pictures a picture, 1-4 KB each (its CLUTs and small textures, the same every picture): copied into the GS queue
   and hashed again by the GS thread */
static uint32_t s_tok_min = 0;
#define TOK_WINDOW (3u << 20)          /* pictures sent whole since: within this the GS thread's pool has them */
static struct { uint64_t h; uint32_t len; uint64_t at; } s_toks[TOKS_N];
static uint64_t s_tok_sent;            /* picture bytes sent whole, counting on */
static int s_tok_on = -1;
volatile uint32_t g_tok_n, g_tok_full;
volatile uint64_t g_tok_bytes;
/* (the token's hash without hashing every byte again: a picture uploaded from the same place with the same length
   and the same sample of its bytes (every 8th 32-byte block, and its last 32 bytes) has the hash it had then.
   Character select uploads 1.8 MB of its pictures a picture, all again (3200 uploads a second of 4-64 KB, under the
   sparse hash's 256 KB): their hashing was the draw thread's biggest part on the host (22%). A picture whose new
   bytes all miss the sample would keep its old texture: the game's changes (a character's pictures loaded in place
   of another's, a line of text drawn again) change most blocks. IW_TOK_FP=0: every byte hashed; IW_TOK_FP_CHECK=1
   (PC): hashed anyway, and a sample that missed a change logged) */
#define TFP_N 2048
static struct { uint32_t off, len, fp, same, fp32, sc; uint64_t h; } s_tfp[TFP_N];   /* (same / fp32 / sc, build 236: its
    samples the same in a row; its sparse sample; the sparse checks' count) */
volatile uint32_t g_tfp_sparse;
/* (build 236) a picture the same for 30 samples in a row (a fight's every texture, the whole fight) sampled sparsely,
   a 32-byte block every 2 KB and its last 32 bytes, in full one time in sixteen: the game's new pictures (another
   character's, a stage read in) change far more than one block in 64, and a change so sparse is seen at the next
   full sample, half a second on at most. r230e: tok_fp 3.4% of the draw thread's samples, its loads' misses.
   IW_AB=sparse: in full, by turns. Only pictures of 4 KB or more (under that the sparse sample is most of it) */
static uint32_t tok_fp_sparse(const uint8_t *p, uint32_t n) {
    uint32_t a = 0x811C9DC5u ^ (n * 31u);
    for (uint32_t k = 0; k + 32 <= n; k += 2048) {
        uint32_t w[8];
        memcpy(w, p + k, 32);
        a = (a ^ w[0] ^ w[2] ^ w[4] ^ w[6]) * 16777619u;
        a = (a ^ w[1] ^ (w[3] << 2) ^ w[5] ^ (w[7] << 5)) * 16777619u;
    }
    uint32_t w[8];
    memcpy(w, p + n - 32, 32);
    for (int j = 0; j < 8; j++) a = (a ^ w[j]) * 16777619u;
    return a;
}
static int s_tfp_on = -1, s_tfp_chk;
volatile uint32_t g_tfp_hits, g_tfp_miss;
static uint32_t tok_fp(const uint8_t *p, uint32_t n) {
    uint32_t a = 2166136261u ^ n, b = 0x9E3779B1u;
    uint32_t nb = n / 32;
    /* (build 230: the first eight samples asked for at once too, not only eight on from each: most uploads are 16-64
       samples; this function's loads 2.6% of the draw thread's samples on the Vita, r228j mapped by line) */
    extern volatile uint32_t g_ab_mask3;
    if (!(g_ab_mask3 & (1u << 23)))   /* (IW_AB=fppf: not, by turns) */
        for (uint32_t k = 0; k < nb && k < 64; k += 8)
            __builtin_prefetch(p + k * 32);
    for (uint32_t k = 0; k < nb; k += 8) {
        const uint8_t *q = p + k * 32;
        __builtin_prefetch(q + 8 * 256);
        uint32_t w[8];
        memcpy(w, q, 32);
        a = (a ^ w[0] ^ w[2] ^ w[4] ^ w[6]) * 16777619u;
        b = (b ^ w[1] ^ w[3] ^ w[5] ^ w[7]) * 0x85EBCA77u;
        a ^= (w[0] + w[1] * 3u + w[2] * 5u + w[3] * 7u) ^ (w[4] * 11u + w[5] * 13u + w[6] * 17u + w[7] * 19u);
    }
    uint32_t w[8];
    memcpy(w, p + n - 32, 32);
    for (int j = 0; j < 8; j++) a = (a ^ w[j]) * 16777619u;
    return a ^ (b * 0xC2B2AE3Du);
}
static uint64_t tok_hash(const uint8_t *img, uint32_t bytes) {
    if (s_tfp_on < 0) {
        s_tfp_on = !(getenv("IW_TOK_FP") && atoi(getenv("IW_TOK_FP")) == 0);
#ifdef IW_PC_DEBUG
        s_tfp_chk = getenv("IW_TOK_FP_CHECK") != NULL;
#endif
    }
    const uint8_t *base = NULL;
    if (img >= g_ram && img + bytes <= g_ram + IW_RAM_SIZE) base = g_ram;
    else if (s_shadow && img >= s_shadow && img + bytes <= s_shadow + IW_RAM_SIZE) base = s_shadow;
    if (!s_tfp_on || !base || bytes < 64)
        return Gs_TokenHash(img, bytes);
    uint32_t off = (uint32_t)(img - base);
    uint32_t k = ((off >> 4) * 2654435761u ^ bytes) & (TFP_N - 1);
    {
        extern volatile uint32_t g_ab_mask3;
        if (bytes >= 4096u && s_tfp[k].off == off && s_tfp[k].len == bytes && s_tfp[k].h && s_tfp[k].same >= 30u &&
            (++s_tfp[k].sc & 15u) && !(g_ab_mask3 & (1u << 25))
#ifdef IW_PC_DEBUG
            && !s_tfp_chk
#endif
        ) {
            if (tok_fp_sparse(img, bytes) == s_tfp[k].fp32) {
                g_tfp_sparse++;
                return s_tfp[k].h;
            }
            /* (changed: sampled in full below) */
        }
    }
    /* (build 235, the replay dq3: a fight picture's ~39 sampled uploads are all from different places: none the same
       picture again in a picture, so no memo of a picture's samples here as there is for the still pieces) */
    uint32_t fp = tok_fp(img, bytes);
    if (s_tfp[k].off == off && s_tfp[k].len == bytes && s_tfp[k].fp == fp && s_tfp[k].h) {
        g_tfp_hits++;
        if (s_tfp[k].same < 255u && ++s_tfp[k].same == 30u) s_tfp[k].fp32 = tok_fp_sparse(img, bytes);
#ifdef IW_PC_DEBUG
        if (s_tfp_chk) {
            uint64_t h = Gs_TokenHash(img, bytes);
            if (h != s_tfp[k].h) {
                static unsigned bad;
                if (bad++ < 50) rt_log("token sample check: the bytes at %08x (%u) changed, the sample did not", off, bytes);
                s_tfp[k].h = h;
                return h;
            }
        }
#endif
        return s_tfp[k].h;
    }
    g_tfp_miss++;
    uint64_t h = Gs_TokenHash(img, bytes);
    s_tfp[k].same = 0;
    s_tfp[k].off = off;
    s_tfp[k].len = bytes;
    s_tfp[k].fp = fp;
    s_tfp[k].h = h;
    return h;
}
#ifdef IW_PC_DEBUG
static struct { uint64_t key, bytes, n; } s_stgk[64];
void stg_kind_note(const uint8_t *p, uint32_t qwc) {
    uint64_t lo, hi;
    memcpy(&lo, p, 8);
    memcpy(&hi, p + 8, 8);
    uint32_t nloop = (uint32_t)(lo & 0x7FFF), flg = (uint32_t)((lo >> 58) & 3), nreg = (uint32_t)((lo >> 60) & 15);
    uint64_t key = (uint64_t)flg << 60 | (uint64_t)nreg << 56 | (hi & 0xFFFFFFFFFFull) << 8 | (nloop < 4 ? nloop : nloop < 16 ? 4 : nloop < 64 ? 5 : 6);
    uint32_t i;
    for (i = 0; i < 64 && s_stgk[i].n && s_stgk[i].key != key; i++)
        ;
    if (i == 64) return;
    s_stgk[i].key = key;
    s_stgk[i].bytes += qwc * 16;
    s_stgk[i].n++;
}
void stg_kind_log(void) {
    for (int k = 0; k < 12; k++) {
        int b = -1;
        for (int i = 0; i < 64; i++)
            if (s_stgk[i].n && (b < 0 || s_stgk[i].bytes > s_stgk[b].bytes)) b = i;
        if (b < 0) break;
        uint64_t key = s_stgk[b].key;
        rt_log("staged short runs: flg %u nreg %u regs %010llx nloop class %u: %llu KB in %llu runs", (unsigned)(key >> 60), (unsigned)((key >> 56) & 15),
               (unsigned long long)((key >> 8) & 0xFFFFFFFFFFull), (unsigned)(key & 255), (unsigned long long)(s_stgk[b].bytes >> 10), (unsigned long long)s_stgk[b].n);
        s_stgk[b].n = 0;
    }
}
uint64_t g_stg_b[6], g_stg_n[6];   /* (PC: bytes staged raw by why: 0 short runs, 1 not still, 2 a picture sent whole, 3 between pictures, 4 tokens' bytes not sent) */
#define STG(k, b) (g_stg_b[k] += (b), g_stg_n[k]++)
#else
#define STG(k, b) ((void)0)
#endif
extern void stg_kind_note(const uint8_t *p, uint32_t qwc);
void gs_stage_gif(const uint8_t *p, uint32_t qwc) {
    struct { uint32_t left, flg, total; } st = {s_gscan.left, s_gscan.flg, s_gscan.total};   /* (the walk before this run) */
    uint32_t img = gif_scan(p, qwc);
    if (!g_gs_split) {
        Gs_Gif(p, qwc);
        return;
    }
    if (s_tok_on < 0) {
        s_tok_on = !(getenv("IW_GS_TOKENS") && atoi(getenv("IW_GS_TOKENS")) == 0);
        rt_log("GS: repeated uploads %s", s_tok_on ? "sent as tokens (IW_GS_TOKENS=0: not)" : "sent whole (IW_GS_TOKENS=0)");
    }
    if (__builtin_expect(!s_tok_min, 0)) {
        const char *e = getenv("IW_TOK_MIN_QW");
        s_tok_min = e ? (uint32_t)atoi(e) : 64u;
        if (s_tok_min < 16u) s_tok_min = 16u;
        if (s_tok_min > TOK_MIN_QW) s_tok_min = TOK_MIN_QW;
    }
    if (qwc < s_tok_min && s_tok_on && !(g_ab_mask & 4) && !(g_ab_mask2 & (1u << 29))) {
        /* (build 197: a run too short to hold a picture of a token's size, nearly every one in a fight (the VU1's
           DIRECT packets of a few quadwords, ~1000 a picture): what the walk below would do, without it: the
           pictures' bytes counted, the run sent as it is. IW_AB=gsmall: the walk by turns) */
        extern uint8_t *g_cpool;
        extern uint32_t g_cpool_size;
        int still = (p >= g_ram && p + qwc * 16 <= g_ram + IW_RAM_SIZE) ||
                    (g_cpool && p >= g_cpool && p + qwc * 16 <= g_cpool + g_cpool_size) ||
                    (s_shadow && p >= s_shadow && p + qwc * 16 <= s_shadow + IW_RAM_SIZE);
        stage_raw(p, qwc);
        STG(0, qwc * 16);
#ifdef IW_PC_DEBUG
        {   /* (PC, IW_STG_KINDS=1: the short runs by their first GIF tag: FLG, NREG, REGS, and NLOOP's size) */
            static int on = -1;
            if (on < 0) on = getenv("IW_STG_KINDS") != NULL;
            if (on && st.left == 0 && qwc) {
                stg_kind_note(p, qwc);
            }
        }
#endif
        if (!still) {
            if (st.flg == 2 || s_gscan.flg == 2)
                s_tok_sent += qwc * 16;
        } else
            s_tok_sent += img * 16;
        return;
    }
    extern uint8_t *g_cpool;
    extern uint32_t g_cpool_size;
    int still = (p >= g_ram && p + qwc * 16 <= g_ram + IW_RAM_SIZE) ||   /* (the bytes lie still: the game's memory, */
                (g_cpool && p >= g_cpool && p + qwc * 16 <= g_cpool + g_cpool_size) ||   /* the copier's pool, */
                (s_shadow && p >= s_shadow && p + qwc * 16 <= s_shadow + IW_RAM_SIZE);   /* or the mirror) */
    if (!s_tok_on || (g_ab_mask & 4) || !still) {
        stage_raw(p, qwc);
        STG(1, qwc * 16);
        if (st.flg == 2 || s_gscan.flg == 2)
            s_tok_sent += qwc * 16;
        return;
    }
    const uint8_t *run = p;   /* the bytes not sent yet */
    uint32_t q = 0;
    int img_only = s_sh_img != 0 && qwc >= 256 && (st.left == 0 || st.flg == 2);   /* (the mirror's image set) */
    while (q < qwc) {
        if (st.left == 0) {   /* a tag */
            uint64_t lo;
            memcpy(&lo, p + q * 16, 8);
            uint32_t nloop = (uint32_t)(lo & 0x7FFF), flg = (uint32_t)((lo >> 58) & 3), nreg = (uint32_t)((lo >> 60) & 15);
            if (!nreg) nreg = 16;
            if (flg != 2) img_only = 0;
            st.flg = flg;
            st.left = st.total = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
            q++;
            continue;
        }
        uint32_t n = st.left < qwc - q ? st.left : qwc - q;
        if (st.flg == 2 && n == st.left && st.left == st.total && n >= s_tok_min) {
            /* a whole picture's bytes */
            const uint8_t *img = p + q * 16;
            uint32_t bytes = n * 16;
            uint64_t h = n >= TOK_MIN_QW ? tok_hash(img, bytes) : Gs_TokenHash(img, bytes);
            uint32_t k = (uint32_t)(h * 0x9E3779B97F4A7C15ull >> 52) & (TOKS_N - 1);
            if (img > run) {
                stage_raw(run, (uint32_t)(img - run) / 16);
                STG(3, (uint32_t)(img - run));
            }
            if (s_toks[k].h == h && s_toks[k].len == bytes && s_tok_sent - s_toks[k].at < TOK_WINDOW) {
                GTok t = {h, bytes, img};
                stage_small(G_GIFTOK, &t, sizeof t);
                STG(4, bytes);
                g_tok_n++;
                g_tok_bytes += bytes;
            } else {
                GTok t = {h, bytes, NULL};
                stage_small(G_GIFHINT, &t, sizeof t);
                stage_raw(img, n);
                STG(2, bytes);
                s_toks[k].h = h;
                s_toks[k].len = bytes;
                s_toks[k].at = s_tok_sent;
                s_tok_sent += bytes;
                g_tok_full++;
            }
            run = img + bytes;
            st.left = 0;
            q += n;
            continue;
        }
        if (st.flg == 2)
            s_tok_sent += n * 16;
        st.left -= n;
        q += n;
    }
    if (p + qwc * 16 > run) {
        stage_raw(run, (uint32_t)(p + qwc * 16 - run) / 16);
        STG(3, (uint32_t)(p + qwc * 16 - run));
    }
    if (img_only) {
        const uint8_t *b = p >= g_ram && p + qwc * 16 <= g_ram + IW_RAM_SIZE ? g_ram :
                           s_shadow && p >= s_shadow && p + qwc * 16 <= s_shadow + IW_RAM_SIZE ? s_shadow : NULL;
        if (b) imgset_put((uint32_t)(p - b), qwc * 16);
    }
}
static void stage_raw(const uint8_t *p, uint32_t qwc) {
    /* (in pieces of at most 128 KB, a quarter of the small queue: an upload up to that size is hashed where it lies by
       the GS thread; build 55 cut at 32 KB and every upload above it was copied first) */
    while (qwc) {
        uint32_t maxq = s_gq.size >> 6;   /* (a quarter of the queue, in quadwords: 8192 for 512 KB) */
        if (maxq > 8192) maxq = 8192;
        uint32_t k = qwc > maxq ? maxq : qwc;
        uint8_t *d = gs_stage_reserve(k * 16);
        uint8_t w = g_draw_where;
        g_draw_where = DRW_STAGE_;
        plat_copy(d, p, k * 16);
        g_draw_where = w;
        gs_stage_commit();
        p += k * 16;
        qwc -= k;
    }
}

/* the GS's part of a frame's end (the picture to the GPU, unless the frame was skipped), with the display
   registers as they were; the draw thread stays at most two frames ahead of the GS thread */
extern void nv_frame_reset(void);   /* (gs_vu1.c, gs_gles.c: the native strips' ids from 0 again, each picture) */
extern void nv_gs_frame(void);
extern void gpu_arena_frame(void);
static void gs_stage_frame(int skipped) {
    if (!g_gs_split) {
        if (__builtin_expect(g_hv_co_open, 0))
            hv_co_close();
        nv_frame_reset();
        nv_gs_frame();
        if (!skipped)
            GsRef_FrameEndGs();
        return;
    }
    gq_flush();
    nv_frame_reset();
    uint8_t w = g_draw_where;
    g_draw_where = DRW_WAIT_;
    ring_wait_frames(&s_gq, 2);
    g_draw_where = w;
    gq_size_frame();
    s_gq.frames_in++;
    gpu_arena_frame();
    uint8_t *d = ring_reserve(&s_gq, G_FRAME, sizeof s_disp);
    ((QHead *)d - 1)->pad = (uint32_t)skipped;
    memcpy(d, s_disp, sizeof s_disp);
    ring_commit(&s_gq);
}

/* the next frame drawn or not, for the GS thread (in order with the packets) */
static void gs_stage_skip(int skip) {
    if (!g_gs_split) {
        gsSkipFrame = skip;
        return;
    }
    gq_flush();
    uint8_t *d = ring_reserve(&s_gq, G_SKIP, 0);
    ((QHead *)d - 1)->pad = (uint32_t)skip;
    ring_commit(&s_gq);
}

/* (the game's thread, before reading what the GS made: the draw thread is drained already) */
void gs_stage_drain(void) {
    if (g_gs_split) {
        gq_flush();   /* (the draw thread is idle: drained, waiting for the game, which is here) */
        ring_drain(&s_gq);
    }
}

#if defined(IW_PC_DEBUG) || defined(IW_DQPLAY_BUILD)
static int gs_debug_entry(const QHead *h);   /* (IW_GSHASH, IW_DQPLAY: below) */
static void dqrec_setup(void);
#endif
#if defined(IW_DQPLAY_BUILD)
void armrep_gs_on(void);
void armrep_gs_off(void);
#endif
static void gs_thread(void *arg) {
    (void)arg;
    plat_pmon_thread(1);   /* (IW_PMON) */
    for (;;) {
        g_gs_where = GSW_IDLE_;
        const QHead *h = ring_next(&s_gq);
#if defined(IW_PC_DEBUG) || defined(IW_DQPLAY_BUILD)
        if (gs_debug_entry(h)) {
            ring_done(&s_gq, h, h->kind == G_FRAME);
            continue;
        }
#endif
        g_gs_where = GSW_GIF_;
#if defined(IW_DQPLAY_BUILD)
        extern volatile int g_dqp_pass;
        static int gs_from = -1;
        if (gs_from < 0)
            gs_from = getenv("IW_ARMREP_FROM") ? atoi(getenv("IW_ARMREP_FROM")) : 0;
        int gs_count = g_dqp_pass >= gs_from;   /* (IW_ARMREP_FROM: dqplay_pass) */
        if (gs_count)
            armrep_gs_on();   /* (armbench.sh GS=1: the GS thread's entries counted) */
#endif
        static unsigned n;
        int timed = (n++ & 63) == 0 || h->kind != G_GIF;   /* (packets: one in 64 timed) */
        uint64_t t0 = timed ? rt_now_us() : 0;
        if (h->kind == G_GIF) {
            Gs_Gif((const uint8_t *)(h + 1), h->bytes / 16);
        } else if (h->kind == G_GIFTOK || h->kind == G_GIFHINT) {
            GTok t;
            memcpy(&t, h + 1, sizeof t);
            if (h->kind == G_GIFTOK)
                Gs_GifToken(t.h, t.len, t.p);
            else
                Gs_GifHint(t.h, t.len);
        } else if (h->kind == G_SKIP) {
            gsSkipFrame = (int)h->pad;
        } else {
            tr_ev('G', (uint8_t)h->pad, 0);
            nv_gs_frame();
            memcpy(s_disp_gs, h + 1, sizeof s_disp_gs);
            if (!h->pad)
                GsRef_FrameEndGs();
            plat_pmon_tick(1);
        }
        if (timed)
            g_perf_gs_us += (rt_now_us() - t0) * (h->kind == G_GIF ? 64 : 1);
#if defined(IW_DQPLAY_BUILD)
        if (gs_count)
            armrep_gs_off();
#endif
        ring_done(&s_gq, h, h->kind == G_FRAME);
    }
}

/* ---- the VU worker: the homogeneous fast path's vertices on another core (render's, core 0, which the render
   thread leaves mostly idle: it waits for the GPU). The draw thread works each batch's checks, registers and closing
   stores out at once (gs_vu1.c's hfp_post, the generated vk_ functions), keeps the batch's room in the GS thread's
   stream and goes on with the VIF data; the worker fills the room (vl_) and marks the block ready, which the GS
   thread waits for when it gets there. IW_VU_WORKER=0: off (the draw thread does it all, as before); 2: on and off
   by perf report period.
   Each job carries its own copy of the batch's quadwords (j->mem: lend + 16 of them, from VU memory just after vk_,
   where the first-level cache has them), so the worker never touches VU memory and the draw thread never waits for
   it but for room: nothing that writes VU memory waits for a batch on the worker, nothing drains it (build 84;
   IW_VU_WORKER_COPY=0: the worker on VU memory itself as before, unpacks over a job's quadwords waiting for it).
   What vl_ stores into the batch's own quadwords stays in the copy: a host run that filled those stores with a
   NaN pattern after each batch (IW_VU_POISON=1) found it in no later kick and in no later batch's vertices (only in
   the four at a time loop's lanes past a batch's end, which read what lies beyond and are not drawn). ---- */
#include "vu1_state.h"
#define WK_N 64
#define WK_IN (256u << 10)                       /* the jobs' copies: a ring (a fight's batch: ~1 KB) */
static VuJob s_wk[WK_N];
static uint32_t s_wk_beg[WK_N];                  /* each job's place in the ring as it took it (counting on) */
static uint8_t *s_wk_in;
static uint32_t s_wk_in_head;                    /* the draw thread's: ring bytes handed out (counting on) */
static volatile uint32_t s_wk_head, s_wk_tail;   /* jobs posted / done, counting on */
static volatile int s_wk_sleeping;
static PlatMutex *s_wk_mx;
static PlatCond *s_wk_cv;
static int s_wk_on = -1, s_wk_copy;
static int s_wk_core, s_wk_spin = 3000, s_wk_rp = 1;   /* (IW_VU_CORE: the worker's core, 0 render's (the default), 2 the game's,
                                             3 the GS thread's; IW_VU_SPIN: yields before it sleeps) */
int g_vu_wk_mode = 1;   /* IW_VU_WORKER: 0 off, 1 on, 2 on and off by perf report period */
volatile int g_vu_wk_active = 1;
volatile uint8_t g_vu_where;                    /* the worker: 1 at work (the profiler thread samples it) */
volatile uint32_t g_wk_jobs;
volatile uint64_t g_wk_wait_us[3];               /* the draw thread waiting for the worker: ring full, an unpack
                                                    over a job's memory, other VU work (vu_wk_drain) */
volatile uint32_t g_wk_wakes;                    /* jobs posted to a sleeping worker */
volatile uint64_t g_wk_busy_us;                  /* the worker at work (one job in 16 timed) */
static inline void cpu_relax(void) {
#if defined(__arm__)
    __asm__ volatile("yield");
#elif defined(__x86_64__) || defined(__i386__)
    __asm__ volatile("pause");
#endif
}
/* a job: its vertices into its block in the GS thread's stream, or (IW_HV_DIRECT) into the GPU arena as records,
   their ADC bits into the block (what gs_vu1.c's hfp_call does on the draw thread, here off it) */
#include "hv_block.h"
void gpu_hv_from_soa(void *dst, const uint8_t *data, uint32_t n, uint32_t soff);
static void wk_run(VuJob *j) {
    if (!j->adst) {
        j->loop(j, j->out);
        return;
    }
    static uint8_t sc[(96 + 6) / 4 * 144 + 64] __attribute__((aligned(64)));
    j->loop(j, sc);
    uint32_t n = j->n, flags = hv_flags(j->hret);
    uint8_t bits[16] = {0};
    if (flags & HV_SOA) {
        uint32_t soff = (flags >> 3) & 3u;
        for (uint32_t k = 0; k < n; k++) {
            uint32_t slot = k + soff;
            if (sc[144u * (slot >> 2) + 128u + 4u * (slot & 3u) + 1u])
                bits[k >> 3] |= (uint8_t)(1u << (k & 7));
        }
        gpu_hv_from_soa(j->adst, sc, n, soff);
    } else {
        for (uint32_t k = 0; k < n; k++)
            if (sc[36u * k + 33u])
                bits[k >> 3] |= (uint8_t)(1u << (k & 7));
        memcpy(j->adst, sc, 36u * n);
    }
    memcpy(j->out, bits, 16);
}
static int wk_on(void);
int vu_wk_copies(void) { return wk_on() > 0 && s_wk_copy; }
extern int GsGpu_RenderPending(void);
static void vu_worker(void *arg) {
    (void)arg;
    for (;;) {
        uint32_t t = s_wk_tail;
        if (__atomic_load_n(&s_wk_head, __ATOMIC_ACQUIRE) == t) {
            g_vu_where = 0;
            /* (a while spinning: in a fight the next batch comes within microseconds, and waking a sleeping thread
               on another core takes longer than that; but not while the render thread, on this core and below the
               worker, has a list to draw: it gets the core between batches then) */
            for (int spin = 0; __atomic_load_n(&s_wk_head, __ATOMIC_ACQUIRE) == t;) {
                if (++spin < s_wk_spin && !(s_wk_rp && (spin & 63) == 1 && GsGpu_RenderPending())) { cpu_relax(); continue; }
                plat_mutex_lock(s_wk_mx);
                __atomic_store_n(&s_wk_sleeping, 1, __ATOMIC_SEQ_CST);
                if (__atomic_load_n(&s_wk_head, __ATOMIC_SEQ_CST) == t)
                    plat_cond_timedwait_us(s_wk_cv, s_wk_mx, 5000);
                __atomic_store_n(&s_wk_sleeping, 0, __ATOMIC_SEQ_CST);
                plat_mutex_unlock(s_wk_mx);
                spin = 0;
            }
        }
        g_vu_where = 1;
        VuJob *j = &s_wk[t % WK_N];
        if (!(t & 15)) {
            uint64_t t0 = rt_now_us();
            wk_run(j);
            g_wk_busy_us += (rt_now_us() - t0) * 16;
        } else
            wk_run(j);
        __atomic_store_n(j->ready, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&s_wk_tail, t + 1, __ATOMIC_RELEASE);
        g_wk_jobs++;
    }
}
static int wk_on(void) {
    if (s_wk_on < 0) {
        const char *e = getenv("IW_VU_WORKER");
#ifdef PLATFORM_VITA
        /* (off: r84a, with copies, by turns: a fight drew 7-8 pictures a second with it against 15-16 without: on
           core 0 above the render thread it went to sleep whenever render had a list, a third of the batches woke
           it, and the GS thread waited for each block it had not done; IW_VU_CORE / IW_VU_PRIO / IW_VU_SPIN to try
           other places. Without copies (build 47): off, fights drew 12-15 pictures a second
           without it, 8-10 with it: each batch's split cost the draw thread more than the vertices it handed over
           (14 us a batch against 8.5), the unpacks waited for the batches two before, and half the batches had to
           wake the worker, a system call each) */
        g_vu_wk_mode = e ? atoi(e) : 0;
#else
        g_vu_wk_mode = e ? atoi(e) : 1;
#endif
        e = getenv("IW_VU_WORKER_COPY");
        s_wk_copy = e ? atoi(e) != 0 : 1;
        s_wk_on = g_gs_split && g_vu_wk_mode != 0 && !getenv("IW_VU_NATIVE_CHECK");
        if (s_wk_on && s_wk_copy) {
            s_wk_in = malloc(WK_IN + 64);
            if (!s_wk_in)
                s_wk_copy = 0;
            else
                s_wk_in = (uint8_t *)(((uintptr_t)s_wk_in + 63) & ~(uintptr_t)63);
        }
        if (s_wk_on) {
            s_wk_mx = plat_mutex_create();
            s_wk_cv = plat_cond_create();
            e = getenv("IW_VU_CORE");
            s_wk_core = e ? atoi(e) & 3 : 0;
            e = getenv("IW_VU_SPIN");
            if (e) s_wk_spin = atoi(e);
            /* (below the render thread (IW_VU_PRIO over 160) render takes the core when it has a list: the worker
               need not go to sleep for it) */
            e = getenv("IW_VU_PRIO");
            s_wk_rp = !(e && atoi(e) > 160) && s_wk_core == 0;
            e = getenv("IW_VU_RP");   /* (IW_VU_RP=0: the worker keeps the core while it waits for the next batch, render
                                         or not: render gets it when the worker sleeps, after IW_VU_SPIN yields) */
            if (e) s_wk_rp = atoi(e) != 0;
            plat_thread_create("vu", vu_worker, NULL, 256, getenv("IW_VU_CORE") ? s_wk_core + 1 : 0);
        }
        rt_log("VU1: the fast path's vertices %s%s", !s_wk_on ? "on the draw thread" : g_vu_wk_mode == 2 ?
               "on a worker thread (core 0) and on the draw thread by turns (IW_VU_WORKER=2)" : "on a worker thread (core 0)",
               s_wk_on ? (s_wk_copy ? ", each batch's quadwords copied for it" : ", on VU memory itself (IW_VU_WORKER_COPY=0)") : "");
    }
    return s_wk_on;
}
static void wk_wait_tail(uint32_t upto, int why) {   /* until the jobs before `upto` are done */
    if ((int32_t)(__atomic_load_n(&s_wk_tail, __ATOMIC_ACQUIRE) - upto) >= 0)
        return;
    uint8_t w = g_draw_where;
    g_draw_where = DRW_WAIT_;
    uint64_t t0 = rt_now_us();
    while ((int32_t)(__atomic_load_n(&s_wk_tail, __ATOMIC_ACQUIRE) - upto) < 0)
        cpu_relax();
    g_wk_wait_us[why] += rt_now_us() - t0;
    g_draw_where = w;
}
/* the next job's slot (waiting for one), or NULL when the worker is off */
VuJob *vu_wk_slot(void) {
    if (!wk_on() || !g_vu_wk_active)
        return NULL;
    wk_wait_tail(s_wk_head - WK_N + 1, 0);
    return &s_wk[s_wk_head % WK_N];
}
/* (copies) room for the job in the slot just taken: bytes of the ring, once the jobs that had them are done; NULL
   without copies */
uint8_t *vu_wk_inbuf(uint32_t bytes) {
    if (!s_wk_copy)
        return NULL;
    uint32_t h = s_wk_head, beg = s_wk_in_head, pos = beg % WK_IN;
    if (pos + bytes > WK_IN) {   /* (a copy does not wrap: the rest of the ring left out) */
        s_wk_in_head += WK_IN - pos;
        pos = 0;
    }
    s_wk_beg[h % WK_N] = beg;
    /* (the oldest job not done holds the ring from its place on) */
    for (;;) {
        uint32_t t = __atomic_load_n(&s_wk_tail, __ATOMIC_ACQUIRE);
        if (t == h || s_wk_in_head + bytes - s_wk_beg[t % WK_N] <= WK_IN)
            break;
        wk_wait_tail(t + 1, 0);
    }
    s_wk_in_head += bytes;
    return s_wk_in + pos;
}
/* the slot filled: to the worker */
void vu_wk_publish(void) {
    __atomic_store_n(&s_wk_head, s_wk_head + 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&s_wk_sleeping, __ATOMIC_SEQ_CST)) {
        g_wk_wakes++;
        plat_mutex_lock(s_wk_mx);
        plat_cond_signal(s_wk_cv);
        plat_mutex_unlock(s_wk_mx);
    }
}
/* until every job is done (with copies: nothing to wait for, the jobs touch no VU memory) */
void vu_wk_drain(void) {
    if (s_wk_on > 0 && !s_wk_copy)
        wk_wait_tail(s_wk_head, 2);
}
/* VU memory [lo, lo + len) (quadwords, wrapping at 1024) about to be written: the jobs that read or write it done */
int vu_wk_active(void) { return s_wk_on > 0 && !s_wk_copy; }
void vu_wk_conflict(uint32_t lo, uint32_t len) {
    if (s_wk_on <= 0 || s_wk_copy)
        return;
    uint32_t h = s_wk_head;
    if (len >= 1024) { wk_wait_tail(h, 1); return; }
    lo &= 0x3FF;
    for (uint32_t i = __atomic_load_n(&s_wk_tail, __ATOMIC_ACQUIRE); (int32_t)(h - i) > 0; i++) {
        const VuJob *j = &s_wk[i % WK_N];
        /* (a job's range never wraps: vk_ makes sure; the written one may) */
        uint32_t a0 = lo, a1 = lo + len, b0 = j->top, b1 = j->top + j->lend;
        int hit = (a0 < b1 && b0 < a1) || (a1 > 1024 && b0 < a1 - 1024);
        if (hit) {
            wk_wait_tail(i + 1, 1);
        }
    }
}

/* ---- frame skip: when the draw or the GS thread is a whole frame behind the game, the next frame is not drawn
   (its vertex programs are not run, its primitives not drawn; uploads, registers and VU memory are kept up), so
   the game keeps its speed and the picture rate drops instead. At most IW_FRAMESKIP frames in a row (Vita: 2,
   PC: 0 = never). ---- */
volatile uint32_t g_perf_skipped;
static void frame_skip_decide(void) {
    static int max = -1, run;
    if (max < 0) {
        const char *e = getenv("IW_FRAMESKIP");
#ifdef PLATFORM_VITA
        max = e ? atoi(e) : 0;   /* (off: a skipped frame can leave a half-drawn picture up: flicker) */
#else
        max = e ? atoi(e) : 0;
#endif
        if (max > 0)
            rt_log("GS: frame skip on, at most %d frames in a row", max);
    }
    /* behind: the game had to wait for the draw / GS threads during the last frame (its queues full for longer
       than a moment). A full queue alone is not it: with the picture shown at the display's vertical blank the
       queues are often full while keeping up, and skipping then cost a frame in six (50 pictures a second) */
    static uint64_t waited0;
    uint64_t waited = __atomic_load_n(&g_gs_wait_us, __ATOMIC_RELAXED);
    static int wait_limit = -1;
    if (wait_limit < 0)
        wait_limit = getenv("IW_SKIP_WAIT_US") ? atoi(getenv("IW_SKIP_WAIT_US")) : 4000;
    /* two frames in a row: the picture is shown at the display's vertical blank, and the odd frame waits a few
       ms for it while keeping up (skipping then makes a smooth fade or scroll judder) */
    static int behind_run;
    behind_run = waited - waited0 > (uint64_t)wait_limit ? behind_run + 1 : 0;
    int behind = behind_run >= 2;
    waited0 = waited;
    if (max <= 0)
        return;   /* (off: the picture skip, below, may be at work) */
    int skip = max > 0 && g_gs_threaded && behind && run < max;
    run = skip ? run + 1 : 0;
    if (skip != gVuSkipFrame)
        gs_stage_skip(skip);
    gVuSkipFrame = skip;
    if (skip)
        g_perf_skipped++;
}

/* ---- picture skip: the game's logic runs a step per picture it draws (its demo fight lasts as many pictures on
   the Vita at 12 a second as on the PC at 32), so a picture the port is slow to draw slows the game itself. When the
   game had to wait for the draw / GS / render threads while drawing a picture, the next ones (as many as that wait
   was worth in 60ths of a second, at most IW_PICSKIP_MAX) are not drawn: their vertex programs are not run, their
   primitives not drawn, their vertex data not unpacked (IW_PICSKIP_UNPACK=0: unpacked all the same); uploads,
   registers and programs are kept up. The screen keeps the last picture drawn until the next one is. A picture is
   from the game's first draw after its copy into the displayed buffer to the next such draw (gif_scan): only a
   whole picture is skipped. IW_PICSKIP=0: off; IW_PICSKIP_FORCE=n (tests): n skipped after each drawn. ---- */
volatile uint64_t g_ee_wait_pipe_us;   /* kernel.c: the EE idle while transfers of its were still with the draw thread */
volatile uint32_t g_pic_drawn, g_pic_skipped;
int g_vu_skip_unpack;                   /* (gs_core.c's vif: a skipped picture's unpacks left out) */
static int s_pic_on = -1, s_pic_max, s_pic_force, s_pic_unpack, s_pic_left, s_pic_skipping;
static uint64_t s_pic_w0;
int gs_pipe_busy(void) {   /* (kernel.c, the EE going idle: is it waiting for the draw thread?) */
    return __atomic_load_n(&s_dma_outstanding[1], __ATOMIC_RELAXED) || __atomic_load_n(&s_dma_outstanding[2], __ATOMIC_RELAXED);
}
static void pic_start(void) {
    if (s_pic_on < 0) {
        const char *e = getenv("IW_PICSKIP");
        s_pic_on = e ? atoi(e) != 0 : 1;
        e = getenv("IW_PICSKIP_MAX");
        s_pic_max = e ? atoi(e) : 3;
        e = getenv("IW_PICSKIP_FORCE");
        s_pic_force = e ? atoi(e) : -1;
        e = getenv("IW_PICSKIP_UNPACK");
        s_pic_unpack = e ? atoi(e) != 0 : 1;
        rt_log("GS: picture skip %s (at most %d in a row%s%s)", s_pic_on ? "on" : "off (IW_PICSKIP=0)", s_pic_max,
               s_pic_unpack ? ", their unpacks left out" : "", s_pic_force >= 0 ? ", forced (IW_PICSKIP_FORCE)" : "");
    }
    extern int g_dec_active, g_menu_async;
    extern volatile int g_start_fast;
    if (!g_gs_threaded)
        return;
    static int black_shown;
    if (g_start_fast == 2 && !black_shown) {   /* (the skip's fast steps: one picture drawn, the screen black) */
        black_shown = 1;
        if (s_pic_skipping) {
            gs_stage_skip(0);
            gVuSkipFrame = 0;
            g_vu_skip_unpack = 0;
            s_pic_skipping = 0;
        }
        g_pic_drawn++;
        return;
    }
    if (g_start_fast) {   /* (tasks.c: the dark start's steps fast, their pictures, black, not drawn) */
        if (!s_pic_skipping) {
            gs_stage_skip(1);
            gVuSkipFrame = 1;
            g_vu_skip_unpack = s_pic_on < 0 || s_pic_unpack;
            s_pic_skipping = 1;
        }
        s_pic_left = 0;
        g_pic_skipped++;
        return;
    }
    if (!s_pic_on)
        return;
    /* (and not in character select's steps in step with the draw thread, tasks.c: there the game's waits are the
       mirror's, and skipping pictures traded drawn ones for steps: host, the draw thread 20 ms slower a picture
       (IW_TEST_DRAW_MS): 51 steps a second, 25.5 drawn, against 44 all drawn) */
    if ((g_ab_mask & 256) || g_dec_active || g_menu_async) {   /* (IW_AB=picskip: off every other period; the decimation in charge) */
        if (s_pic_skipping) {
            gs_stage_skip(0);
            gVuSkipFrame = 0;
            g_vu_skip_unpack = 0;
            s_pic_skipping = 0;
        }
        g_pic_drawn++;
        return;
    }
    uint64_t w = __atomic_load_n(&g_ee_wait_pipe_us, __ATOMIC_RELAXED) + __atomic_load_n(&g_gs_wait_us, __ATOMIC_RELAXED);
    uint64_t waited = w - s_pic_w0;
    s_pic_w0 = w;
    int skip;
    if (s_pic_skipping) {   /* (in a run: as many as decided after the last picture drawn) */
        skip = s_pic_left > 0;
        if (skip) s_pic_left--;
    } else {
        /* a picture drawn just ended: what its wait was worth */
        int n = s_pic_force >= 0 ? s_pic_force : (int)((waited + 8333) / 16667);
        if (n > s_pic_max) n = s_pic_max;
        s_pic_left = n;
        skip = s_pic_left > 0;
        if (skip) s_pic_left--;
    }
    if (skip != s_pic_skipping) {
        gs_stage_skip(skip);
        gVuSkipFrame = skip;
        g_vu_skip_unpack = skip && s_pic_unpack;
        s_pic_skipping = skip;
    }
    tr_ev('P', (uint8_t)skip, (uint32_t)(waited > 0xFFFFFFFFu ? 0xFFFFFFFFu : waited));
    if (skip) {
        g_pic_skipped++;
        g_perf_skipped++;
    } else
        g_pic_drawn++;
}
#else
void gs_dma_begin(int ch) { (void)ch; }
int gs_dma_end(int ch) { (void)ch; return 0; }
int gs_vif1_tte(const uint32_t *w) { (void)w; return 0; }
int gs_ref_vif1(const uint32_t *w, uint32_t n) { (void)w; (void)n; return 0; }
int gs_vif1_keep(const uint32_t *w, uint32_t nwords) { (void)w; (void)nwords; return 0; }
static void gs_drain(void) {}
void gs_stage_gif(const uint8_t *p, uint32_t qwc) { (void)p; (void)qwc; }
void gs_imgset_forget(uint32_t off, uint32_t bytes) { (void)off; (void)bytes; }
void gs_ram_will_write(uint32_t off, uint32_t bytes) { (void)off; (void)bytes; }
#endif

int GsRef_GpuMode(void);
extern void hw_rb_scan_budget(uint32_t bytes);
void gs_init(void) {
#if defined(IW_PC_DEBUG) || defined(IW_DQPLAY_BUILD)
    dqrec_setup();
#endif
#ifdef IW_GSREF
    s_ref = GsRef_On();
    {
        const char *e = getenv("IW_RB_FAST");
        g_rb_fast = e ? atoi(e) : (s_ref && GsRef_GpuMode());
        if (getenv("IW_RB_SCAN")) hw_rb_scan_budget((uint32_t)atoi(getenv("IW_RB_SCAN")));
        rt_log("GS: reads back of pages the GPU's drawing alone holds %s", g_rb_fast > 0 ?
               "answered at once (zeros), FINISH signalled at the transfer's kick (IW_RB_FAST=0: not)" : "wait for the GS");
    }
    if (s_ref) {
        const char *t = getenv("IW_GS_THREAD");
        g_gs_threaded = !(t && atoi(t) == 0);
        rt_log("GS: reference renderer on%s", g_gs_threaded ? ", on the draw thread" : "");
        if (g_gs_threaded) {
            ring_init(&s_dq, 16u << 20);
            s_dq_alloc = 16u << 20;
            s_dq.game_writes = 1;
            plat_thread_create("draw", draw_thread, NULL, 512, 0);
            l2pf_start();
            const char *sp = getenv("IW_GS_SPLIT");
            g_gs_split = !(sp && atoi(sp) == 0);
            if (g_gs_split) {
                ring_init(&s_gq, 8u << 20);
                plat_thread_create("gs", gs_thread, NULL, 512, 0);
                rt_log("GS: the GS on a thread of its own, after the VU1's (draw) thread");
            }
        }
    }
#endif
}

void gs_gif_packet(const uint8_t *data, uint32_t qwc, int path) {
    (void)path;
    s_gif_qw += qwc;
#ifdef IW_GSREF
    if (s_ref) {
        ref_frame_check();
        s_ref_drawn = 1;
        if (!(s_dma_ch == 2 && path == 3 && s_dma_gif_refs && dma_ref(Q_GIFREF, data, qwc * 16)))
            ref_submit(Q_GIF, data, qwc * 16);
    }
#endif
    uint32_t i = 0;
    while (i < qwc) {
        uint64_t tag[2];
        memcpy(tag, data + i * 16, 16);
        uint32_t nloop = (uint32_t)(tag[0] & 0x7FFF);
        uint32_t flg = (uint32_t)(tag[0] >> 58) & 3;
        uint32_t nreg = (uint32_t)(tag[0] >> 60) & 15;
        if (!nreg)
            nreg = 16;
        int pre = (tag[0] >> 46) & 1;
        s_gif_packets++;
        if (pre)
            s_prims++;
        i++;
        uint32_t n;
        if (flg == 0)
            n = nloop * nreg;
        else if (flg == 1)
            n = (nloop * nreg + 1) / 2;
        else
            n = nloop;
        i += n;
    }
}

#if defined(IW_PC_DEBUG) || defined(IW_DQPLAY_BUILD)   /* (IW_DQPLAY_BUILD: make armrep, the PC checks left out) */
/* ---- The draw thread's work recorded and replayed (PC, build 197): a virtual test of the Vita's bottleneck.
   IW_DQREC=file:from:n[:any]: in a fight (or anywhere: any), from its `from`th drawn picture on, n pictures of what the draw thread is given
   (each GsRef_Vif1 / GsRef_Gif run with its data and its place in the game's memory, each picture's end with the
   display registers) after a snapshot of the VU1 (gVu1) and of the picture tracking here. IW_DQPLAY=file[:loops]
   (main.c, instead of the game): the same calls on the main thread, `loops` times (the snapshot restored each time),
   the GS thread throwing its queue away (IW_DQPLAY_GS=1: working it), the time a picture logged ("dqplay:"); under
   valgrind --tool=callgrind --toggle-collect=dqplay_pass the draw thread's instructions alone. IW_GSHASH=file: a hash
   of each picture's GS stream as the GS thread gets it (an upload sent whole or as a token the same), recorded and
   replayed alike, to check the replay does what the game did. ---- */
#include <stdio.h>
int g_dqrec;                       /* (gs_core.c's hooks: on when IW_DQREC is set) */
static FILE *s_dqf;
static int s_dq_from, s_dq_n, s_dq_pics, s_dq_arm, s_dq_on, s_dq_any;   /* (s_dq_any: IW_DQREC=file:from:n:any, any
                                                                         picture counted, not a fight's only) */
static uint32_t s_dq_fightpics;
enum { DQR_VIF1 = 1, DQR_GIF, DQR_FRAME };
typedef struct DqRec { uint32_t op, n, ramoff, flags; } DqRec;   /* (then the data, 16-byte aligned) */
typedef struct DqSnap {
    char magic[8];
    uint32_t vusz, gs_frames;
    struct { uint32_t left, nreg, flg, reg, total; uint64_t regs; } gscan;
    uint32_t draw_fbp;
    int pic_end;
    uint64_t disp[0x100 / 8];
} DqSnap;
static int s_gs_sink;
static FILE *s_gsh_f;
static uint64_t s_gsh;
static uint32_t s_gsh_bytes, s_gsh_skip, s_gsh_pics;
extern int g_vu_skip_unpack, g_in_fight;
static void dq_write(const void *p, size_t n) {
    if (s_dqf && fwrite(p, 1, n, s_dqf) != n) {
        rt_log("dqrec: write failed: recording stopped");
        fclose(s_dqf);
        s_dqf = NULL;
        g_dqrec = 0;
    }
}
static void dq_snapshot(void) {
    DqSnap s;
    memset(&s, 0, sizeof s);
    memcpy(s.magic, "IWDQREC1", 8);
    s.vusz = sizeof(VuState);
    s.gs_frames = s_gq.frames_in;
    memcpy(&s.gscan, &s_gscan, sizeof s.gscan);
    s.draw_fbp = s_draw_fbp;
    s.pic_end = s_pic_end;
    memcpy(s.disp, s_disp, sizeof s.disp);
    dq_write(&s, sizeof s);
    dq_write(&gVu1, sizeof gVu1);
    rt_log("dqrec: recording from the fight's picture %u (the GS's frame %u), the VIF %s", s_dq_fightpics, s.gs_frames,
           GsRef_Vif1Idle() ? "idle" : "NOT IDLE (the replay will differ)");
}
void dqrec_note(int op, const void *p, uint32_t n) {
    if (op == DQR_FRAME) {
        if (g_in_fight || s_dq_any)
            s_dq_fightpics++;
        if (s_dq_on) {
            DqRec r = {DQR_FRAME, sizeof s_disp, ~0u, (uint32_t)gVuSkipFrame | (uint32_t)g_vu_skip_unpack << 1 | (uint32_t)g_in_fight << 2};
            dq_write(&r, sizeof r);
            dq_write(s_disp, sizeof s_disp);
            if (++s_dq_pics >= s_dq_n) {
                rt_log("dqrec: %d pictures recorded", s_dq_pics);
                fclose(s_dqf);
                s_dqf = NULL;
                g_dqrec = 0;
                s_dq_on = 0;
            }
        } else if ((g_in_fight || s_dq_any) && s_dq_fightpics >= (uint32_t)s_dq_from)
            s_dq_arm = 1;
        return;
    }
    if (!s_dq_on) {
        if (!s_dq_arm)
            return;
        dq_snapshot();
        s_dq_on = 1;
    }
    uint32_t bytes = op == DQR_VIF1 ? n * 4 : n * 16, off = ~0u;
    if (!gs_ram_offset(p, bytes, &off))
        off = ~0u;
    DqRec r = {(uint32_t)op, n, off, (uint32_t)gVuSkipFrame | (uint32_t)g_vu_skip_unpack << 1 | (uint32_t)g_in_fight << 2};
    static const uint8_t zero[16];
    dq_write(&r, sizeof r);
    dq_write(p, bytes);
    if (bytes & 15)
        dq_write(zero, 16 - (bytes & 15));
}
static void dqrec_setup(void) {
    const char *e = getenv("IW_DQREC");
    if (e && *e) {
        char path[512];
        snprintf(path, sizeof path, "%s", e);
        char *c = strchr(path, ':');
        s_dq_from = 300;
        s_dq_n = 60;
        if (c) {
            *c++ = 0;
            s_dq_from = atoi(c);
            char *c2 = strchr(c, ':');
            if (c2) {
                s_dq_n = atoi(c2 + 1);
                s_dq_any = strstr(c2 + 1, ":any") != NULL;
            }
        }
        s_dqf = fopen(path, "wb");
        if (s_dqf) {
            g_dqrec = 1;
            rt_log("dqrec: %d pictures of the fight from its %dth into %s", s_dq_n, s_dq_from, path);
        } else
            rt_log("dqrec: cannot write %s", path);
    }
    e = getenv("IW_GSHASH");
    if (e && *e)
        s_gsh_f = fopen(e, "w");
}
/* (the GS thread, each entry: the hash of what it means, walked as the GS walks it: the fast path's blocks by their
   vertices, not their padding or the lanes past their last vertex, which hold whatever was there; an upload sent
   whole or as a token alike; 1: the entry thrown away, the replay's sink) */
#ifndef IW_HV_MAGIC_LO   /* (gs_internal.h's) */
#define IW_HV_MAGIC_LO 0x00002B5AA5B40000ull
#define IW_HV_MAGIC_HI 0x48565F424C4F434Bull
#endif
static uint32_t s_gw_left;   /* (quadwords of the packet being walked still to come) */
#ifdef IW_PC_DEBUG
static FILE *s_gsh_dump;   /* (IW_GSH_DUMP=file: every hashed byte written there, the GS streams' first difference found by cmp) */
#endif
static inline void gsh_add(const void *p, uint32_t n) {
    const uint8_t *d = (const uint8_t *)p;
    for (uint32_t i = 0; i < n; i++)
        s_gsh = (s_gsh ^ d[i]) * 0x100000001b3ull;
#ifdef IW_PC_DEBUG
    static int on = -1;
    if (on < 0) { on = getenv("IW_GSH_DUMP") != NULL; if (on) s_gsh_dump = fopen(getenv("IW_GSH_DUMP"), "wb"); }
    if (s_gsh_dump) fwrite(d, 1, n, s_gsh_dump);
#endif
}
extern const uint8_t *gpu_raw_at(uint32_t idx);
static void gsh_walk(const uint8_t *p, uint32_t qwc) {
    uint32_t q = 0;
    while (q < qwc) {
        if (s_gw_left) {
            uint32_t k = s_gw_left < qwc - q ? s_gw_left : qwc - q;
            if (s_gsh_skip) {   /* (an upload's bytes after its hint: not hashed, as with a token) */
                uint32_t sk = s_gsh_skip / 16 < k ? s_gsh_skip / 16 : k;
                s_gsh_skip -= sk * 16;
                q += sk;
                s_gw_left -= sk;
                continue;
            }
            gsh_add(p + q * 16, k * 16);
            s_gsh_bytes += k * 16;
            q += k;
            s_gw_left -= k;
            continue;
        }
        uint64_t lo, hi;
        memcpy(&lo, p + q * 16, 8);
        memcpy(&hi, p + q * 16 + 8, 8);
        if (lo == IW_HV_MAGIC_LO && hi == IW_HV_MAGIC_HI && q + 3 <= qwc) {
            uint32_t hdr[4];
            memcpy(hdr, p + (q + 2) * 16, 16);
            gsh_add(p + (q + 1) * 16, 16);
            gsh_add(hdr, 12);
            const uint8_t *data = p + (q + 3) * 16;
            if (q + 3 + hdr[1] <= qwc && (hdr[2] & NV_DIRECT)) {   /* (its strips' vertices in the raw ring: as they are there) */
                NvHead u;
                memcpy(&u, data, sizeof u);
                gsh_add(data, NV_UCMP);
                const uint32_t *st = (const uint32_t *)(data + NV_HEAD);
                for (uint32_t s = 0; s < u.ns && NV_HEAD + 8u * s + 8u <= hdr[1] * 16u; s++) {
                    uint32_t c = st[2 * s] & 0xFFFFu;   /* (its count and q 1 bit) */
                    gsh_add(&c, 4);
                    c &= 0x7FFFu;
                    gsh_add(gpu_raw_at(st[2 * s + 1]), 48u * c);
                }
            } else if (q + 3 + hdr[1] <= qwc && (hdr[2] & HV_NATIVE))
                gsh_add(data, hdr[1] * 16);   /* (a native block: its constants, raw vertices and strips as they are) */
            else if (q + 3 + hdr[1] <= qwc && !(hdr[2] & HV_ARENA))
                for (uint32_t v = 0; v < hdr[0]; v++) {
                    uint32_t w[9];
                    hv_vertex(data, hdr[2], v, w);
                    gsh_add(w, 36);
                }
            s_gsh_bytes += hdr[0] * 36;
            q += 3 + hdr[1];
            continue;
        }
        gsh_add(&lo, 8);
        gsh_add(&hi, 8);
        s_gsh_bytes += 16;
        uint32_t nloop = (uint32_t)(lo & 0x7FFF), flg = (uint32_t)((lo >> 58) & 3), nreg = (uint32_t)((lo >> 60) & 15);
        if (!nreg) nreg = 16;
        s_gw_left = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
        q++;
    }
}
static int gs_debug_entry(const QHead *h) {
    if (s_gsh_f) {
        if (h->kind == G_GIF)
            gsh_walk((const uint8_t *)(h + 1), h->bytes / 16);
        else if (h->kind == G_GIFTOK || h->kind == G_GIFHINT) {
            GTok t;
            memcpy(&t, h + 1, sizeof t);
            gsh_add(&t.h, 8);
            gsh_add(&t.len, 4);
            if (h->kind == G_GIFHINT)
                s_gsh_skip = t.len;   /* (the picture's bytes follow: as a token, they are not hashed) */
            else
                s_gw_left = s_gw_left > t.len / 16 ? s_gw_left - t.len / 16 : 0;
        } else if (h->kind == G_FRAME) {
            fprintf(s_gsh_f, "%u %016llx %u%s\n", s_gsh_pics++, (unsigned long long)s_gsh, s_gsh_bytes, h->pad ? " skipped" : "");
            fflush(s_gsh_f);
            s_gsh = 0xcbf29ce484222325ull;
            s_gsh_bytes = 0;
        }
    }
    return s_gs_sink;
}

typedef struct DqPic { const uint8_t *beg, *end; } DqPic;
static const uint8_t *s_dqp_buf;
static uint8_t *s_dqp_snapvu;
static DqSnap s_dqp_snap;
static DqPic *s_dqp_pics;
static uint32_t s_dqp_npics;
static uint64_t *s_dqp_us;
/* one picture of the recording (callgrind's toggle: --toggle-collect=dqplay_pic, the draw thread's work alone) */
/* (IW_ARMREP_RANGE=lo:hi, hex, build 218: the ARM model counting only the VIF runs read from main memory in [lo, hi)
   (lo = hi = 0: only those copied into the queue), each picture's other work left out: what a kind of data costs the
   draw thread, its references' strips and programs, the characters' streams against the stage's, say) */
static int s_rng_on = -1;
static uint32_t s_rng_lo, s_rng_hi;
void armrep_on(void);
void armrep_off(void);
extern volatile int g_dqp_pass;
static int s_dqp_from = -1;
static int s_rng_kind = -1;   /* (build 222, IW_ARMREP_KIND=k with the range 0:0: only the copied runs whose first command
                                  with data is k: 1 an UNPACK to VU address 0 (a mesh's constants), 2 an UNPACK elsewhere,
                                  3 DIRECT, 4 MPG (a program's piece), 5 none of those, 6 an UNPACK to TOPS (strips)) */
static void rng_init(void) {
    if (s_rng_on < 0) {
        const char *e = getenv("IW_ARMREP_RANGE");
        s_rng_on = e && sscanf(e, "%x:%x", &s_rng_lo, &s_rng_hi) == 2;
        e = getenv("IW_ARMREP_KIND");
        s_rng_kind = e ? atoi(e) : 0;
    }
}
static int rng_kind(const uint32_t *w, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        uint32_t c = (w[i] >> 24) & 0x7Fu;
        if (c >= 0x60u)
            return (w[i] & 0x8000u) ? 6 : (w[i] & 0x3FFu) == 0 ? 1 : 2;
        if (c == 0x50u || c == 0x51u)
            return 3;
        if (c == 0x4Au)
            return 4;
        if (c == 0x20u)
            i += 1;
        else if (c == 0x30u || c == 0x31u)
            i += 4;
    }
    return 5;
}
__attribute__((noinline)) void dqplay_pic(uint32_t k) {
    rng_init();
    for (const uint8_t *q = s_dqp_pics[k].beg; q < s_dqp_pics[k].end;) {
        const DqRec *r = (const DqRec *)q;
        uint32_t bytes = r->op == DQR_VIF1 ? r->n * 4 : r->op == DQR_GIF ? r->n * 16 : r->n;
        const uint8_t *d = r->ramoff != ~0u && r->op != DQR_FRAME ? g_ram + r->ramoff : (const uint8_t *)(r + 1);
        int rng = s_rng_on > 0 && g_dqp_pass >= s_dqp_from && r->op == DQR_VIF1 &&
                  (s_rng_lo == s_rng_hi ? r->ramoff == ~0u : r->ramoff != ~0u && r->ramoff >= s_rng_lo && r->ramoff < s_rng_hi) &&
                  (!s_rng_kind || rng_kind((const uint32_t *)d, r->n) == s_rng_kind);
        if (rng) armrep_on();
        gVuSkipFrame = (int)(r->flags & 1);
        g_vu_skip_unpack = (int)((r->flags >> 1) & 1);
        g_in_fight = (int)((r->flags >> 2) & 1);
        if (r->op == DQR_VIF1) {
            extern const uint8_t *g_nvs_base;   /* (build 210: the still strips' piece, as ref_dma_data's) */
            extern uint32_t g_nvs_off, g_nvs_len;
            extern int g_nvs_state;
            g_nvs_base = g_ram;
            g_nvs_off = r->ramoff;
            g_nvs_len = r->ramoff != ~0u ? r->n * 4 : 0;
            g_nvs_state = 0;
            GsRef_Vif1((const uint32_t *)d, r->n);
            g_nvs_len = 0;
        }
        else if (r->op == DQR_GIF)
            GsRef_Gif(d, r->n);
        else {
            memcpy(s_disp, d, sizeof s_disp);
            GsRef_FrameEnd();
            gs_stage_frame(gVuSkipFrame);
        }
        if (rng) armrep_off();
        q += sizeof *r + ((bytes + 15) & ~15u);
    }
}
/* (make armrep, tools/prof/armbench.sh: QEMU's iwcache plugin counts only between these two calls; the GS thread's
   pair, GS=1: each entry it works) */
__attribute__((noinline)) void armrep_on(void) { __asm__ volatile("" ::: "memory"); }
__attribute__((noinline)) void armrep_off(void) { __asm__ volatile("" ::: "memory"); }
__attribute__((noinline)) void armrep_gs_on(void) { __asm__ volatile("" ::: "memory"); }
__attribute__((noinline)) void armrep_gs_off(void) { __asm__ volatile("" ::: "memory"); }
static uint8_t *s_dqp_flush;   /* (read through between pictures: the caches emptied of the data, as on the Vita, where
                                  the game wrote it a picture's work earlier; IW_DQPLAY_WARM=1: not) */
/* (IW_ARMREP_FROM=p, build 217: the ARM model counting from the replay's pass p on, the first passes' one-time work
   (textures decoded and hashed the first time, the Square button's cells painted) left out: the steady state) */
volatile int g_dqp_pass;
void dqplay_pass(int pass) {
    rng_init();
    if (s_dqp_from < 0)
        s_dqp_from = getenv("IW_ARMREP_FROM") ? atoi(getenv("IW_ARMREP_FROM")) : 0;
    static int warm = -1;
    if (warm < 0) {
        warm = getenv("IW_DQPLAY_WARM") && atoi(getenv("IW_DQPLAY_WARM"));
        if (!warm)
            s_dqp_flush = calloc(8u << 20, 1);
    }
    for (uint32_t k = 0; k < s_dqp_npics; k++) {
        /* (the picture's data into the game's memory where it was first, as the game had written it before the draw
           thread got to it) */
        for (const uint8_t *q = s_dqp_pics[k].beg; q < s_dqp_pics[k].end;) {
            const DqRec *r = (const DqRec *)q;
            uint32_t bytes = r->op == DQR_VIF1 ? r->n * 4 : r->op == DQR_GIF ? r->n * 16 : r->n;
            if (r->op != DQR_FRAME && r->ramoff != ~0u && r->ramoff + bytes <= IW_RAM_SIZE)
                memcpy(g_ram + r->ramoff, r + 1, bytes);
            q += sizeof *r + ((bytes + 15) & ~15u);
        }
        if (s_dqp_flush) {
            volatile uint8_t sink = 0;
            for (uint32_t i = 0; i < (8u << 20); i += 32)
                sink += s_dqp_flush[i];
            (void)sink;
        }
        uint64_t t0 = rt_now_us();
        g_dqp_pass = pass;
        if (pass >= s_dqp_from && s_rng_on <= 0)
            armrep_on();
        dqplay_pic(k);
        if (pass >= s_dqp_from && s_rng_on <= 0)
            armrep_off();
        s_dqp_us[(size_t)pass * s_dqp_npics + k] = rt_now_us() - t0;
    }
}
static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}
extern void nv_stats_log(void);
extern void stg_kind_log(void);
int gs_dqplay(void) {
    char path[512];
    snprintf(path, sizeof path, "%s", getenv("IW_DQPLAY"));
    int loops = 3;
    char *c = strchr(path, ':');
    if (c) {
        *c++ = 0;
        loops = atoi(c) > 0 ? atoi(c) : 1;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        rt_log("dqplay: cannot read %s", path);
        return 1;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = plat_alloc_ram((uint32_t)sz + 64);
    if (!buf || fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        rt_log("dqplay: cannot read %s (%ld bytes)", path, sz);
        return 1;
    }
    fclose(f);
    memcpy(&s_dqp_snap, buf, sizeof s_dqp_snap);
    if (memcmp(s_dqp_snap.magic, "IWDQREC1", 8) || s_dqp_snap.vusz != sizeof(VuState)) {
        rt_log("dqplay: %s is not a recording of this build's kind", path);
        return 1;
    }
    s_dqp_snapvu = buf + sizeof s_dqp_snap;
    s_dqp_buf = s_dqp_snapvu + sizeof(VuState);
    /* the pictures */
    uint32_t cap = 64;
    s_dqp_pics = malloc(cap * sizeof *s_dqp_pics);
    const uint8_t *q = s_dqp_buf, *beg = q, *end = buf + sz;
    uint64_t vbytes = 0, gbytes = 0, nvif = 0;
    while (q + sizeof(DqRec) <= end) {
        const DqRec *r = (const DqRec *)q;
        uint32_t bytes = r->op == DQR_VIF1 ? r->n * 4 : r->op == DQR_GIF ? r->n * 16 : r->n;
        q += sizeof *r + ((bytes + 15) & ~15u);
        if (r->op == DQR_VIF1) { vbytes += bytes; nvif++; }
        if (r->op == DQR_GIF) gbytes += bytes;
        if (r->op == DQR_FRAME) {
            if (s_dqp_npics == cap)
                s_dqp_pics = realloc(s_dqp_pics, (cap *= 2) * sizeof *s_dqp_pics);
            s_dqp_pics[s_dqp_npics].beg = beg;
            s_dqp_pics[s_dqp_npics].end = q;
            s_dqp_npics++;
            beg = q;
        }
    }
    rt_log("dqplay: %s: %u pictures, VIF1 %llu KB in %llu runs, GIF %llu KB; %d passes", path, s_dqp_npics,
           (unsigned long long)(vbytes >> 10), (unsigned long long)nvif, (unsigned long long)(gbytes >> 10), loops);
    s_gs_sink = !(getenv("IW_DQPLAY_GS") && atoi(getenv("IW_DQPLAY_GS")));
    {   /* (build 206, tools/prof/armbench.sh) IW_AB_MASK / IW_AB_MASK2=hex: features off for the whole replay (the bits
           IW_AB=name flips every perf period in a game run, gs_vu1.c GsVu1_Report's names) */
        extern volatile uint32_t g_ab_mask, g_ab_mask2;
        if (getenv("IW_AB_MASK")) g_ab_mask = (uint32_t)strtoul(getenv("IW_AB_MASK"), NULL, 16);
        if (getenv("IW_AB_MASK2")) g_ab_mask2 = (uint32_t)strtoul(getenv("IW_AB_MASK2"), NULL, 16);
        extern volatile uint32_t g_ab_mask3;
        if (getenv("IW_AB_MASK3")) g_ab_mask3 = (uint32_t)strtoul(getenv("IW_AB_MASK3"), NULL, 16);
        if (g_ab_mask | g_ab_mask2) rt_log("dqplay: features off: IW_AB_MASK %08x, IW_AB_MASK2 %08x", g_ab_mask, g_ab_mask2);
    }
    s_dqp_us = calloc((size_t)loops * s_dqp_npics, sizeof *s_dqp_us);
    for (int pass = 0; pass < loops; pass++) {
        memcpy(&gVu1, s_dqp_snapvu, sizeof(VuState));
        memcpy(&s_gscan, &s_dqp_snap.gscan, sizeof s_gscan);
        s_gscan_mode = 2;   /* (the tag's registers a quadword at a time until the next tag) */
        s_draw_fbp = s_dqp_snap.draw_fbp;
        s_pic_end = s_dqp_snap.pic_end;
        memcpy(s_disp, s_dqp_snap.disp, sizeof s_disp);
        uint64_t t0 = rt_now_us();
        dqplay_pass(pass);
        gq_flush();
        ring_drain(&s_gq);
        uint64_t t = rt_now_us() - t0;
        {
            nv_stats_log();
            {
                extern volatile uint32_t g_flips_elided, g_flips_made;
                rt_log("dqplay: the game's flip left out %u times, made after all %u", g_flips_elided, g_flips_made);
            }
#ifdef IW_PC_DEBUG
            {
                extern uint64_t g_stg_b[6], g_stg_n[6];
                double np = s_dqp_npics ? s_dqp_npics : 1;
                rt_log("dqplay: staged raw a picture (KB, runs): short runs %.0f / %.0f, not still %.0f / %.0f, pictures sent whole %.0f / %.0f, "
                       "between pictures %.0f / %.0f; tokens %.0f KB / %.0f", g_stg_b[0] / 1024.0 / np, g_stg_n[0] / np, g_stg_b[1] / 1024.0 / np,
                       g_stg_n[1] / np, g_stg_b[2] / 1024.0 / np, g_stg_n[2] / np, g_stg_b[3] / 1024.0 / np, g_stg_n[3] / np,
                       g_stg_b[4] / 1024.0 / np, g_stg_n[4] / np);
                memset(g_stg_b, 0, sizeof g_stg_b);
                memset(g_stg_n, 0, sizeof g_stg_n);
                {
                    stg_kind_log();
                }
                {   /* (build 235) */
                    extern volatile uint32_t g_tfp_hits, g_tfp_miss, g_nvs_memo, g_nvs_sampled, g_nvs_sparse;
                    rt_log("dqplay: a picture's samples: uploads' %.0f in full, %.0f sparse; still pieces' %.0f in full, %.0f sparse, %.0f known from their first walk this picture",
                           (g_tfp_hits + g_tfp_miss) / np, g_tfp_sparse / np, g_nvs_sampled / np, g_nvs_sparse / np, g_nvs_memo / np);
                }
            }
#endif
        }
        uint64_t *v = malloc(s_dqp_npics * sizeof *v);
        memcpy(v, &s_dqp_us[(size_t)pass * s_dqp_npics], s_dqp_npics * sizeof *v);
        qsort(v, s_dqp_npics, sizeof *v, cmp_u64);
        rt_log("dqplay: pass %d: %llu ms, a picture %llu us on average, median %llu, fastest %llu, slowest %llu", pass,
               (unsigned long long)(t / 1000), (unsigned long long)(t / (s_dqp_npics ? s_dqp_npics : 1)),
               (unsigned long long)v[s_dqp_npics / 2], (unsigned long long)v[0], (unsigned long long)v[s_dqp_npics - 1]);
        free(v);
    }
    return 0;
}
#endif
