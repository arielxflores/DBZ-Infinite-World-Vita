/*
 * GS: the privileged registers (display set-up, CSR) and the GIF packets (drawing).
 * First version: registers are kept and the GIF stream is parsed and counted, nothing is drawn yet. The
 * renderer (from the Tenkaichi 3 port's GS layer, then its Vita GPU back end) plugs in at gs_gif_packet.
 */
#include <stdlib.h>
#include <string.h>
#include "rt.h"

static uint64_t s_priv[0x2000 / 8];
static uint64_t s_disp[0x100 / 8];   /* the display registers as they were when the frame being finished was queued */
static uint64_t s_disp_gs[0x100 / 8];   /* the same, for the GS thread (when the GS work is split off the draw thread) */
int g_gs_split;                         /* the GS (GIF packets -> GPU lists) runs on its own thread after the VU1 */
static uint32_t s_csr;
static int s_field;
static uint64_t s_gif_qw, s_gif_packets, s_prims;
static uint32_t s_last_report;
int g_gs_threaded;                   /* the GS work runs on the draw thread (IW_GS_THREAD=0: on the game's thread) */

uint32_t gs_priv_read32(uint32_t a) {
    a &= 0x1FFF;
    if (a == 0x1000 || a == 0x1004) {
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

/* SIGNAL / FINISH register writes: the CSR event bits, and the GS interrupt when IMR lets it through */
uint32_t kernel_gs_imr(void);
void gs_csr_event(uint32_t bits) {
    __atomic_fetch_or(&s_csr, bits, __ATOMIC_ACQ_REL);
    uint32_t imr = kernel_gs_imr();
    if ((bits & 1 && !(imr & 0x100)) || (bits & 2 && !(imr & 0x200)))
        kernel_raise_intc(0);
}

static void gs_drain(void);
void gs_stage_drain(void);
uint32_t GsRef_ReadImage(uint8_t *dst, uint32_t bytes);
/* GS -> EE: the pixels of the current local -> host transfer (VIF1 FIFO reads, DMA channel 1 towards memory) */
uint32_t gs_readback(uint8_t *dst, uint32_t bytes) {
#ifdef IW_GSREF
    gs_drain();   /* the GS must have done everything queued before */
    gs_stage_drain();
    uint32_t n = GsRef_ReadImage(dst, bytes);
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
void GsRef_FrameEnd(void);
int GsRef_On(void);
static int s_ref;
static uint32_t s_ref_frame;
static int s_ref_drawn;

/* ---- the draw thread: the game's thread queues the GS work (copies of the VIF1 / GIF data, frame ends) and
   goes on; the draw thread runs the VIF, the VU1 programs and the GS (which records the GPU's list for the
   render thread). Four cores: the game, the draw, the render thread, the rest (plat_vita.c). ---- */
enum { Q_WRAP, Q_VIF1, Q_GIF, Q_FRAME };
typedef struct QHead { uint32_t kind, bytes, frame, pad; } QHead;
#define RING_BYTES (16u << 20)
static uint8_t *s_ring;
static uint32_t s_head, s_tail;            /* bytes queued / done, counting on (positions modulo RING_BYTES) */
static uint32_t s_frames_queued, s_frames_done;
static PlatMutex *s_qm;
static PlatCond *s_qdata, *s_qspace;
#define FRAMES_AHEAD 2                     /* frames the game may queue ahead of the draw thread */

static void gs_stage_frame(int skipped);
static void frame_skip_decide(void);
extern int gsSkipFrame, gVuSkipFrame;
static void ref_process(uint32_t kind, const uint8_t *p, uint32_t bytes) {
    switch (kind) {
    case Q_VIF1: GsRef_Vif1((const uint32_t *)p, bytes / 4); break;
    case Q_GIF: GsRef_Gif(p, bytes / 16); break;
    case Q_FRAME: memcpy(s_disp, p, sizeof s_disp); GsRef_FrameEnd(); gs_stage_frame(gVuSkipFrame); frame_skip_decide(); break;
    }
}

static void draw_thread(void *arg) {
    (void)arg;
    for (;;) {
        plat_mutex_lock(s_qm);
        while (s_tail == s_head)
            plat_cond_timedwait_us(s_qdata, s_qm, 100000);
        uint32_t pos = s_tail % RING_BYTES;
        plat_mutex_unlock(s_qm);
        const QHead *h = (const QHead *)(s_ring + pos);
        uint32_t kind = h->kind, adv;
        if (kind == Q_WRAP) {
            adv = RING_BYTES - pos;
        } else {
            uint64_t t0 = rt_now_us();
            ref_process(kind, (const uint8_t *)(h + 1), h->bytes);
            g_perf_draw_us += rt_now_us() - t0;
            adv = 16 + ((h->bytes + 15) & ~15u);
        }
        plat_mutex_lock(s_qm);
        s_tail += adv;
        if (kind == Q_FRAME)
            s_frames_done++;
        plat_cond_broadcast(s_qspace);
        plat_mutex_unlock(s_qm);
    }
}

/* queue work for the draw thread: a copy of the data, so the game may reuse its memory at once */
static void enqueue(uint32_t kind, const void *data, uint32_t bytes) {
    uint32_t need = 16 + ((bytes + 15) & ~15u);
    int was = g_perf_where;
    g_perf_where = PERF_GPUWAIT;
    plat_mutex_lock(s_qm);
    if (kind == Q_FRAME) {
        while (s_frames_queued - s_frames_done >= FRAMES_AHEAD)
            plat_cond_timedwait_us(s_qspace, s_qm, 100000);
        s_frames_queued++;
    }
    uint32_t pos = s_head % RING_BYTES;
    if (pos + need > RING_BYTES) {   /* not enough room before the end: skip to the start */
        while (s_head + (RING_BYTES - pos) - s_tail > RING_BYTES)
            plat_cond_timedwait_us(s_qspace, s_qm, 100000);
        QHead *w = (QHead *)(s_ring + pos);
        w->kind = Q_WRAP;
        w->bytes = 0;
        s_head += RING_BYTES - pos;
        pos = 0;
        plat_cond_signal(s_qdata);
    }
    while (s_head + need - s_tail > RING_BYTES)
        plat_cond_timedwait_us(s_qspace, s_qm, 100000);
    plat_mutex_unlock(s_qm);
    g_perf_where = PERF_GS;
    QHead *h = (QHead *)(s_ring + pos);   /* [head, tail + RING) is the game's alone */
    h->kind = kind;
    h->bytes = bytes;
    h->frame = g_frame_count;
    memcpy(h + 1, data, bytes);
    plat_mutex_lock(s_qm);
    s_head += need;
    plat_cond_signal(s_qdata);
    plat_mutex_unlock(s_qm);
    g_perf_where = was;
}

/* wait until the draw thread has done everything queued (before reading what the GS made) */
static void gs_drain(void) {
    if (!g_gs_threaded)
        return;
    int was = g_perf_where;
    g_perf_where = PERF_GPUWAIT;
    plat_mutex_lock(s_qm);
    while (s_tail != s_head)
        plat_cond_timedwait_us(s_qspace, s_qm, 100000);
    plat_mutex_unlock(s_qm);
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

/* a frame ends at the first transfer after a vertical blank (in the game's order of things) */
static void ref_frame_check(void) {
    if (s_ref_frame != g_frame_count) {
        s_ref_frame = g_frame_count;
        if (s_ref_drawn)
            ref_submit(Q_FRAME, s_priv, sizeof s_disp);
        s_ref_drawn = 0;
    }
}
int gs_ref_vif1(const uint32_t *w, uint32_t n) {
    if (!s_ref)
        return 0;
    ref_frame_check();
    s_ref_drawn = 1;
    ref_submit(Q_VIF1, w, n * 4);
    return 1;
}
#else
int gs_ref_vif1(const uint32_t *w, uint32_t n) { (void)w; (void)n; return 0; }
static void gs_drain(void) {}
#endif

#ifdef IW_GSREF
/* ---- the GS thread: the draw thread runs the VIF and the VU1 programs and hands what they send the GS (GIF
   packets) on through this ring; the GS thread turns them into the GPU's list. One writer, one reader, no lock
   on the way unless one side has to wait. ---- */
void Gs_Gif(const uint8_t *p, uint32_t qwc);
void GsRef_FrameEndGs(void);
enum { G_WRAP, G_GIF, G_FRAME, G_SKIP };
#define GQ_BYTES (8u << 20)
static uint8_t *s_gq;
static uint32_t s_gq_head, s_gq_tail;     /* bytes written / read, counting on */
static uint32_t s_gq_pos, s_gq_need;      /* the writer's reservation */
static int s_gq_sleeping, s_gq_waiters;
static uint32_t s_gq_frames_in, s_gq_frames_out;   /* frame ends queued / done: the draw thread stays at most two
                                                        frames ahead of the GS thread */
static PlatMutex *s_gqm;
static PlatCond *s_gq_data, *s_gq_space;
volatile uint64_t g_perf_gs_us;

static void gq_wait_space(uint32_t upto) {
    while (upto - __atomic_load_n(&s_gq_tail, __ATOMIC_ACQUIRE) > GQ_BYTES) {
        plat_mutex_lock(s_gqm);
        __atomic_fetch_add(&s_gq_waiters, 1, __ATOMIC_SEQ_CST);
        if (upto - __atomic_load_n(&s_gq_tail, __ATOMIC_SEQ_CST) > GQ_BYTES)
            plat_cond_timedwait_us(s_gq_space, s_gqm, 2000);
        __atomic_fetch_sub(&s_gq_waiters, 1, __ATOMIC_SEQ_CST);
        plat_mutex_unlock(s_gqm);
    }
}

static void gq_publish(uint32_t head) {
    __atomic_store_n(&s_gq_head, head, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&s_gq_sleeping, __ATOMIC_SEQ_CST)) {
        plat_mutex_lock(s_gqm);
        plat_cond_signal(s_gq_data);
        plat_mutex_unlock(s_gqm);
    }
}

/* room for `bytes` of a packet in the ring (filled by the caller, then gs_stage_commit) */
uint8_t *gs_stage_reserve(uint32_t bytes) {
    uint32_t need = 16 + ((bytes + 15) & ~15u);
    uint32_t head = s_gq_head, pos = head % GQ_BYTES;
    if (pos + need > GQ_BYTES) {   /* not enough room before the end: skip to the start */
        gq_wait_space(head + (GQ_BYTES - pos));
        QHead *w = (QHead *)(s_gq + pos);
        w->kind = G_WRAP;
        w->bytes = 0;
        head += GQ_BYTES - pos;
        gq_publish(head);
        pos = 0;
    }
    gq_wait_space(head + need);
    QHead *h = (QHead *)(s_gq + pos);
    h->kind = G_GIF;
    h->bytes = bytes;
    s_gq_pos = head;
    s_gq_need = need;
    return (uint8_t *)(h + 1);
}
void gs_stage_commit(void) { gq_publish(s_gq_pos + s_gq_need); }

/* GIF packets for the GS: to the GS thread, or straight to the GS */
void gs_stage_gif(const uint8_t *p, uint32_t qwc) {
    if (!g_gs_split) {
        Gs_Gif(p, qwc);
        return;
    }
    memcpy(gs_stage_reserve(qwc * 16), p, qwc * 16);
    gs_stage_commit();
}

/* the GS's part of a frame's end (the picture to the GPU, unless the frame was skipped), with the display
   registers as they were */
static void gs_stage_frame(int skipped) {
    if (!g_gs_split) {
        if (!skipped)
            GsRef_FrameEndGs();
        return;
    }
    while (s_gq_frames_in - __atomic_load_n(&s_gq_frames_out, __ATOMIC_SEQ_CST) >= 2) {
        plat_mutex_lock(s_gqm);
        __atomic_fetch_add(&s_gq_waiters, 1, __ATOMIC_SEQ_CST);
        if (s_gq_frames_in - __atomic_load_n(&s_gq_frames_out, __ATOMIC_SEQ_CST) >= 2)
            plat_cond_timedwait_us(s_gq_space, s_gqm, 2000);
        __atomic_fetch_sub(&s_gq_waiters, 1, __ATOMIC_SEQ_CST);
        plat_mutex_unlock(s_gqm);
    }
    s_gq_frames_in++;
    uint8_t *d = gs_stage_reserve(sizeof s_disp);
    ((QHead *)d - 1)->kind = G_FRAME;
    ((QHead *)d - 1)->pad = (uint32_t)skipped;
    memcpy(d, s_disp, sizeof s_disp);
    gs_stage_commit();
}

/* the next frame drawn or not, for the GS thread (in order with the packets) */
static void gs_stage_skip(int skip) {
    if (!g_gs_split) {
        gsSkipFrame = skip;
        return;
    }
    uint8_t *d = gs_stage_reserve(0);
    ((QHead *)d - 1)->kind = G_SKIP;
    ((QHead *)d - 1)->pad = (uint32_t)skip;
    gs_stage_commit();
}

/* (the game's thread, before reading what the GS made: the draw thread is drained already) */
void gs_stage_drain(void) {
    if (!g_gs_split)
        return;
    while (__atomic_load_n(&s_gq_tail, __ATOMIC_ACQUIRE) != __atomic_load_n(&s_gq_head, __ATOMIC_ACQUIRE)) {
        plat_mutex_lock(s_gqm);
        __atomic_fetch_add(&s_gq_waiters, 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&s_gq_tail, __ATOMIC_SEQ_CST) != __atomic_load_n(&s_gq_head, __ATOMIC_SEQ_CST))
            plat_cond_timedwait_us(s_gq_space, s_gqm, 2000);
        __atomic_fetch_sub(&s_gq_waiters, 1, __ATOMIC_SEQ_CST);
        plat_mutex_unlock(s_gqm);
    }
}

static void gs_thread(void *arg) {
    (void)arg;
    for (;;) {
        uint32_t t = s_gq_tail;
        if (__atomic_load_n(&s_gq_head, __ATOMIC_ACQUIRE) == t) {
#ifdef PLATFORM_VITA
            /* a core of its own: the next packet is usually microseconds away, so look again for a while before
               sleeping (each sleep and wake is two system calls) */
            int spin;
            for (spin = 0; spin < 3000 && __atomic_load_n(&s_gq_head, __ATOMIC_ACQUIRE) == t; spin++)
                __asm__ volatile("yield");
            if (spin < 3000)
                continue;
#endif
            plat_mutex_lock(s_gqm);
            __atomic_store_n(&s_gq_sleeping, 1, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&s_gq_head, __ATOMIC_SEQ_CST) == t)
                plat_cond_timedwait_us(s_gq_data, s_gqm, 5000);
            __atomic_store_n(&s_gq_sleeping, 0, __ATOMIC_SEQ_CST);
            plat_mutex_unlock(s_gqm);
            continue;
        }
        uint32_t pos = t % GQ_BYTES, adv;
        const QHead *h = (const QHead *)(s_gq + pos);
        if (h->kind == G_WRAP) {
            adv = GQ_BYTES - pos;
        } else {
            static unsigned n;
            int timed = (n++ & 15) == 0 || h->kind != G_GIF;   /* (packets: one in 16 timed) */
            uint64_t t0 = timed ? rt_now_us() : 0;
            if (h->kind == G_GIF) {
                Gs_Gif((const uint8_t *)(h + 1), h->bytes / 16);
            } else if (h->kind == G_SKIP) {
                gsSkipFrame = (int)h->pad;
            } else {
                memcpy(s_disp_gs, h + 1, sizeof s_disp_gs);
                if (!h->pad)
                    GsRef_FrameEndGs();
                __atomic_fetch_add(&s_gq_frames_out, 1, __ATOMIC_SEQ_CST);
            }
            if (timed)
                g_perf_gs_us += (rt_now_us() - t0) * (h->kind == G_GIF ? 16 : 1);
            adv = 16 + ((h->bytes + 15) & ~15u);
        }
        __atomic_store_n(&s_gq_tail, t + adv, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&s_gq_waiters, __ATOMIC_SEQ_CST)) {
            plat_mutex_lock(s_gqm);
            plat_cond_broadcast(s_gq_space);
            plat_mutex_unlock(s_gqm);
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
        max = e ? atoi(e) : 2;
#else
        max = e ? atoi(e) : 0;
#endif
        if (max > 0)
            rt_log("GS: frame skip on, at most %d frames in a row", max);
    }
    int behind = __atomic_load_n(&s_frames_queued, __ATOMIC_ACQUIRE) - __atomic_load_n(&s_frames_done, __ATOMIC_ACQUIRE) >= 2 ||
                 (g_gs_split && s_gq_frames_in - __atomic_load_n(&s_gq_frames_out, __ATOMIC_ACQUIRE) >= 2);
    int skip = max > 0 && g_gs_threaded && behind && run < max;
    run = skip ? run + 1 : 0;
    if (skip != gVuSkipFrame)
        gs_stage_skip(skip);
    gVuSkipFrame = skip;
    if (skip)
        g_perf_skipped++;
}
#else
void gs_stage_gif(const uint8_t *p, uint32_t qwc) { (void)p; (void)qwc; }
#endif

void gs_init(void) {
#ifdef IW_GSREF
    s_ref = GsRef_On();
    if (s_ref) {
        const char *t = getenv("IW_GS_THREAD");
        g_gs_threaded = !(t && atoi(t) == 0);
        rt_log("GS: reference renderer on%s", g_gs_threaded ? ", on the draw thread" : "");
        if (g_gs_threaded) {
            s_ring = plat_alloc_ram(RING_BYTES);
            s_qm = plat_mutex_create();
            s_qdata = plat_cond_create();
            s_qspace = plat_cond_create();
            plat_thread_create("draw", draw_thread, NULL, 512, 0);
            const char *sp = getenv("IW_GS_SPLIT");
            g_gs_split = !(sp && atoi(sp) == 0);
            if (g_gs_split) {
                s_gq = plat_alloc_ram(GQ_BYTES);
                s_gqm = plat_mutex_create();
                s_gq_data = plat_cond_create();
                s_gq_space = plat_cond_create();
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
