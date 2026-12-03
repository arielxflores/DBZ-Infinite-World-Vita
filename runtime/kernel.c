/*
 * The EE kernel, high level: threads, semaphores, interrupt handlers, alarms and the other system calls.
 *
 * Guest threads are host threads, but only one of them runs guest code at a time (the "current" one), as on
 * the single EE core: the others wait on their own condition variable. A switch happens only inside a system
 * call (WaitSema, SleepThread, StartThread of a more urgent thread ...) or when interrupts are delivered.
 *
 * Interrupts (VBLANK start / end, DMA ends, alarms) are raised by the timer thread. While a guest thread runs,
 * they are delivered at its next safe point (the recompiled code checks iw_pending at loop back-edges; system
 * calls check too). When every guest thread is waiting, the timer thread runs the handlers itself.
 * Handlers run with their own register set and stack, as the kernel does.
 */
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "trace.h"
#include "target.h"
#include "pc_debug.h"

volatile uint32_t iw_pending;
uint32_t g_frame_count;

enum { TS_FREE, TS_DORMANT, TS_READY, TS_RUN, TS_WAIT, TS_SUSPEND, TS_WAITSUSPEND };
enum { WT_NONE, WT_SLEEP, WT_SEMA, WT_JOIN };

#define MAX_THREADS 64
#define MAX_SEMAS 256
#define MAX_HANDLERS 64
#define MAX_ALARMS 64

typedef struct GThread {
    int status;
    int prio, init_prio;
    uint32_t entry, stack, stack_size, gp, attr, option;
    uint32_t arg;
    int wait_type, wait_id;
    int wakeup_count;
    int suspend_count;
    uint64_t ready_seq;           /* order in its ready queue */
    int run_gen;                  /* bumped at every StartThread: a running host loop restarts */
    int wait_result;
    CPU cpu;
    PlatCond *cond;
    PlatThread *host;
    uint32_t status_addr;         /* the guest's ee_thread_t */
    int restart;                  /* when next scheduled, start again from the entry point */
    uint64_t blk_t0;              /* (the perf report's "waits:" by thread: when it blocked, and on what) */
    uint8_t blk_wt, blk_wid;
    jmp_buf jb;
} GThread;

typedef struct GSema {
    int used;
    int count, max_count, init_count, attr, option;
    int waiting;
} GSema;

typedef struct Handler {
    int used;
    int kind;   /* 0 INTC, 1 DMAC */
    int cause;
    uint32_t func, arg, gp;
    int enabled;
} Handler;

typedef struct Alarm {
    int used;
    uint64_t due_us;
    uint32_t func, arg, time;
} Alarm;

static PlatMutex *K;
static GThread s_threads[MAX_THREADS];
static GSema s_semas[MAX_SEMAS];
static Handler s_handlers[MAX_HANDLERS];
static Alarm s_alarms[MAX_ALARMS];
static int s_current;            /* running thread id, 0 = none (idle) */
static uint64_t s_seq;
static int s_int_enabled = 1;    /* COP0 Status.EIE */
static int s_in_irq;
static int s_dispatch_disabled;
static uint32_t s_heap_start, s_heap_end;
static uint32_t s_main_gp;
uint32_t kernel_main_gp(void) { return s_main_gp; }
static uint32_t s_vsync_flag_addr, s_vsync_csr_addr;
static uint32_t s_gs_imr = 0x7F00;
static CPU s_irq_cpu;
static uint32_t s_irq_stack_top;
static PlatCond *s_idle_cond;
/* (build 247, gs.c's draw thread) the timer thread woken (it waits on s_idle_cond under K) */
void kernel_timer_kick(void) {
    if (!K || !s_idle_cond)
        return;
    plat_mutex_lock(K);
    plat_cond_broadcast(s_idle_cond);
    plat_mutex_unlock(K);
}
static uint32_t s_irq_bits;      /* raised INTC lines */
static uint32_t s_dmac_bits;     /* raised DMA channels */
static uint64_t s_start_us;

#define IRQ_STACK_SIZE 0x8000u

uint64_t rt_now_us(void) { return plat_time_us() - s_start_us; }

uint32_t kernel_gs_imr(void) { return s_gs_imr; }
CPU *kernel_current(void) { return s_current ? &s_threads[s_current].cpu : NULL; }

static int cur_id(void) { return s_current; }

/* "threads: 1 p20 RUN x123 | 4 p30 WAIT sema 7 x40 ...": each guest thread's priority, state and how often it
   was given the EE since the last report (for the log, every 5 s) */
static uint32_t s_runs[MAX_THREADS];
int kernel_threads_report(char *buf, int n) {
    static const char *st[] = {"free", "dormant", "ready", "RUN", "WAIT", "susp", "waitsusp"};
    static const char *wt[] = {"", "sleep", "sema", "join"};
    int k = snprintf(buf, n, "threads: current %d", s_current);
    for (int i = 1; i < MAX_THREADS && k < n - 48; i++) {
        GThread *t = &s_threads[i];
        if (t->status == TS_FREE || t->status == TS_DORMANT)
            continue;
        k += snprintf(buf + k, n - k, " | %d p%d %s", i, t->prio, st[t->status < 7 ? t->status : 0]);
        if (t->status == TS_WAIT || t->status == TS_WAITSUSPEND)
            k += snprintf(buf + k, n - k, " %s %d", wt[t->wait_type < 4 ? t->wait_type : 0], t->wait_id);
        k += snprintf(buf + k, n - k, " x%u", s_runs[i]);
        s_runs[i] = 0;
    }
    return k;
}

/* ------------------------------------------------------------------------------------------------ scheduling */

static int s_thread_hi = 2;   /* (above the highest thread id given out: the game has a handful, the slots are 64 and
                                  each a CPU's worth of memory, a cache miss each for the scheduler's look at them) */
static int pick_next(void) {
    int best = 0;
    for (int i = 1; i < s_thread_hi; i++) {
        GThread *t = &s_threads[i];
        if (t->status != TS_READY)
            continue;
        if (!best || t->prio < s_threads[best].prio ||
            (t->prio == s_threads[best].prio && t->ready_seq < s_threads[best].ready_seq))
            best = i;
    }
    return best;
}

/* each thread's blocked time by what it waited for and what made it ready (the perf report's "ee waits:" line):
   the waker is the interrupt line / DMA channel / alarm / callback being delivered, else the thread running */
#define TW_N 48
typedef struct { uint8_t tid, wt, wid, wake; } TwKey;
static struct { TwKey k; uint64_t us; uint32_t n; } s_tw[TW_N];
static uint8_t s_cur_event;   /* 1 + line: INTC, 32 + ch: DMAC, 64 alarm, 65 callback; 0: a thread's call */
static void make_ready(int id) {
    GThread *t = &s_threads[id];
    if (t->blk_t0) {
        uint64_t dt = rt_now_us() - t->blk_t0;
        TwKey k = {(uint8_t)id, t->blk_wt, t->blk_wid, s_cur_event ? s_cur_event : (uint8_t)(128 + (s_current & 63))};
        int i;
        for (i = 0; i < TW_N && s_tw[i].n && memcmp(&s_tw[i].k, &k, sizeof k); i++) {}
        if (i < TW_N) {
            s_tw[i].k = k;
            s_tw[i].us += dt;
            s_tw[i].n++;
        }
        t->blk_t0 = 0;
    }
    t->status = TS_READY;
    t->ready_seq = ++s_seq;
}

/* With K held, on the host thread of `self` (or of the timer when self == 0): give the EE to the most urgent
   ready thread and, if that is not self, wait until self is chosen again. */
extern volatile uint64_t g_ee_wait_pipe_us;   /* (gs.c's picture skip) */
extern int gs_pipe_busy(void);
static uint64_t s_idle_t0;
static uint64_t s_other_t0;   /* (a thread other than the main one began running then: 0 none) */
volatile uint64_t g_ee_idle_total_us, g_ee_other_us;   /* (tasks.c's step report) */
extern int g_dec_active;
static int s_idle_pipe;
/* the EE's idle time by what it waited for (the perf report's "ee idle:" line): the thread that blocked last before
   it (its wait, and the recompiled function it called the system from) and what ended the idle (the interrupt line, DMA
   channel, alarm or IOP callback whose handler made a thread ready) */
#define IDLE_N 24
typedef struct { uint32_t ra; uint8_t tid, wt, wid, wake; } IdleKey;
static struct { IdleKey k; uint64_t us; uint32_t n; } s_idle_tab[IDLE_N];
static uint64_t s_idle_other_us;
static IdleKey s_block_key, s_idle_key;   /* the last block's; the current idle's */
static uint8_t s_wake;                    /* 0 not known, 1 + line: INTC, 32 + ch: DMAC, 64 alarm, 65 callback */
static void idle_account(uint64_t dt) {
    IdleKey k = s_idle_key;
    k.wake = s_wake;
    for (int i = 0; i < IDLE_N; i++) {
        if (s_idle_tab[i].n == 0) {
            s_idle_tab[i].k = k;
        } else if (memcmp(&s_idle_tab[i].k, &k, sizeof k) != 0)
            continue;
        s_idle_tab[i].us += dt;
        s_idle_tab[i].n++;
        return;
    }
    s_idle_other_us += dt;
}
static uint32_t s_nswitch;   /* (threads switched: iw_irq's timed sample) */
static void reschedule(int self) {
    if (s_in_irq && self)
        return;                  /* inside an interrupt handler: after it */
    if (s_dispatch_disabled && self && s_threads[self].status == TS_RUN)
        return;
    int next = pick_next();
    if (self && s_threads[self].status == TS_RUN) {
        if (!next || s_threads[next].prio >= s_threads[self].prio)
            return;              /* nobody more urgent */
        make_ready(self);        /* preempted: back of its queue (good enough) */
        s_threads[self].ready_seq = 0;   /* ... but first among its priority */
    }
    if (next) {
        if (s_current == 0 && s_idle_t0) {   /* (the EE's idle time, and the part of it spent waiting for the draw thread) */
            uint64_t now = rt_now_us(), dt = now - s_idle_t0;
            if (s_idle_pipe)
                g_ee_wait_pipe_us += dt;
            idle_account(dt);
            g_ee_idle_total_us += dt;
            s_idle_t0 = 0;
            s_other_t0 = next != 1 ? now : 0;
        } else if (g_dec_active) {   /* (tasks.c's step report: the time the game's other threads ran) */
            uint64_t now = rt_now_us();
            if (s_other_t0) g_ee_other_us += now - s_other_t0;
            s_other_t0 = next != 1 ? now : 0;
        }
        s_current = next;
        s_threads[next].status = TS_RUN;
        s_runs[next]++;
        s_nswitch++;
        tr_ev('W', (uint8_t)next, 0);
        plat_cond_signal(s_threads[next].cond);
    } else {
        if (s_current != 0 || !s_idle_t0) {
            tr_ev('I', 0, 0);
            s_idle_t0 = rt_now_us();
            if (s_other_t0) { g_ee_other_us += s_idle_t0 - s_other_t0; s_other_t0 = 0; }
            s_idle_pipe = gs_pipe_busy();
            s_idle_key = s_block_key;
            s_wake = 0;
        }
        s_current = 0;
        plat_cond_broadcast(s_idle_cond);
    }
    if (!self)
        return;
    uint8_t eew = g_ee_where;   /* (the sampler's place is the EE's: this thread's back once it has the EE again) */
    while (s_current != self)
        plat_cond_wait(s_threads[self].cond, K);
    g_ee_where = eew;
    if (s_threads[self].restart && self != 1)
        longjmp(s_threads[self].jb, 1);
}

/* block the current thread (status already set to TS_WAIT) */
static int block_current(void) {
    int self = cur_id();
    s_block_key.ra = s_threads[self].cpu.fn;   /* (the recompiled function the call came from: ra is not kept) */
    s_block_key.tid = (uint8_t)self;
    s_block_key.wt = (uint8_t)s_threads[self].wait_type;
    s_block_key.wid = (uint8_t)s_threads[self].wait_id;
    s_threads[self].blk_t0 = rt_now_us();
    s_threads[self].blk_wt = (uint8_t)s_threads[self].wait_type;
    s_threads[self].blk_wid = (uint8_t)s_threads[self].wait_id;
    reschedule(self);
    return s_threads[self].wait_result;
}

/* ------------------------------------------------------------------------------------------------ interrupts */

/* ---- the game's DMA queue's two DMAC handlers natively (IW_HLE_DMAH=0: off; IW_AB=dmah). Every transfer of
   channels 1, 2, 8 and 9 ends in an interrupt that runs both (~6000 a second in a fight, 1.5 us of guest code and
   the kernel's lock twice around each on the Vita): 0x13ba90 (the queue's next transfer onto the channel that
   ended, 0x13b920 starting it) and 0x13bc50 (the channel's pending owner made its owner). Done here, instruction for
   instruction in effect; 0x13b920 is still the guest's when its checks (done here first, no side effects) say it
   will start a transfer. ---- */
static int s_hle_dmah = -1;
static int s_nhandlers = 1;   /* (one past the highest handler slot used: the scan's end) */
void F_0013b920(CPU *restrict c, uint8_t *restrict m);
/* (build 219) the models' chains queued by the guest's send (the channel busy): their ring slots, the chain's address
   with bit 0 set (hle_qsend_model), so that the start of that entry (0x13b920: from the guest's send, its DMAC
   handler or the native one) walks it beside the game as the native send's kick does; the entry's own address must
   match (a slot reused, the ring full) */
static uint32_t s_qm_tadr[4][256];
int g_kick_model;
/* (config/hle.txt: every call of 0x13b920, the queue's next entry onto its channel) */
void hle_qstart(CPU *restrict c, uint8_t *restrict m) {
    uint32_t q = c->r[4].w[0], ch = c->r[5].w[0];
    if (q < 4u && ch == 1u) {
        uint32_t gp = c->r[28].w[0], qs = 0x4ac8c0u + 76u * q, ri = LH(m, qs + 6) & 0xFFFFu;
        uint32_t *f = &s_qm_tadr[q][ri & 255u];
        if (*f && (int32_t)LH(m, qs + 4) > 0) {
            uint32_t item = LW(m, gp - 0x76c0u + 4u * q) + ri * 24u;
            if (LW(m, item) == 1u && (LW(m, item + 8) | 1u) == *f) {
                *f = 0;
                g_kick_model = 1;
                F_0013b920(c, m);
                g_kick_model = 0;
                return;
            }
        }
    }
    F_0013b920(c, m);
}
static int dmaq_can_start(uint32_t gp, uint32_t q, uint32_t ch) {   /* 0x13b920's checks before it starts one */
    uint8_t *m = g_ram;
    uint32_t qs = 0x4ac8c0u + 76u * q;
    if ((int32_t)LH(m, qs + 4) <= 0) return 0;                        /* nothing queued */
    if ((int32_t)LW(m, gp - 0x7520u + 4u * q) >= 0) return 0;          /* the queue's transfer still going */
    uint32_t item = LW(m, gp - 0x76c0u + 4u * q) + LH(m, qs + 6) * 24u;
    if (LW(m, item) != ch) return 0;                                   /* the next one is for another channel */
    if ((int32_t)LB(m, 0x4ac850u + ch) != -1) return 0;                /* the channel spoken for */
    return 1;
}
static uint32_t dmaq_start_locked(uint32_t gp, uint32_t q, uint32_t ch) {   /* 0x13b920(q, ch): ch, or -1 */
    if (!dmaq_can_start(gp, q, ch))
        return 0xffffffffu;
    CPU *c = &s_irq_cpu;
    c->r[4].w[0] = q; c->r[4].w[1] = 0;
    c->r[5].w[0] = ch; c->r[5].w[1] = 0;
    c->r[28].w[0] = gp; c->r[28].w[1] = 0;
    c->r[29].w[0] = s_irq_stack_top; c->r[29].w[1] = 0;
    plat_mutex_unlock(K);
    EEW_PUSH(EEW_GUEST);
    hle_qstart(c, g_ram);
    EEW_POP();
    plat_mutex_lock(K);
    return c->r[2].w[0];
}
static void hle_dmah_ba90(uint32_t ch, uint32_t q, uint32_t gp) {
    uint8_t *m = g_ram;
    if ((int32_t)LW(m, gp - 0x7520u + 4u * q) < 0) {   /* the queue idle: its next one onto this channel */
        if (dmaq_start_locked(gp, q, ch) != 0xffffffffu)
            SB(m, 0x4ac850u + ch, q);
    } else if ((int32_t)LB(m, 0x4ac840u + ch) == (int32_t)q) {   /* the queue's transfer on this channel ended */
        SW(m, gp - 0x7520u + 4u * q, 0xffffffffu);
        SB(m, 0x4ac840u + ch, 0xffu);
        if (dmaq_start_locked(gp, q, ch) != 0xffffffffu)
            SB(m, 0x4ac850u + ch, q);
        else {
            uint32_t qs = 0x4ac8c0u + 76u * q;
            if ((int32_t)LH(m, qs + 4) > 0) {   /* the next one is for another channel: there if it is free */
                uint32_t item = LW(m, gp - 0x76c0u + 4u * q) + LH(m, qs + 6) * 24u;
                uint32_t ch2 = LW(m, item);
                if ((int32_t)LB(m, 0x4ac840u + ch2) == -1 && dmaq_start_locked(gp, q, ch2) != 0xffffffffu)
                    SB(m, 0x4ac840u + ch2, q);
            }
        }
    }
    s_int_enabled = 1;   /* (its ei) */
}
static void hle_dmah_bc50(uint32_t ch) {
    uint8_t *m = g_ram;
    SB(m, 0x4ac840u + ch, LB(m, 0x4ac850u + ch));
    SB(m, 0x4ac850u + ch, 0xffu);
    s_int_enabled = 1;
}
#ifndef PLATFORM_VITA
/* (IW_DMAH_CHECK=1: where neither would start a transfer, the native one's writes against the guest's, from the same
   state: the owner / pending bytes and the queues' current transfers) */
static int s_dmah_check = -1;
static uint32_t s_dmah_checked, s_dmah_bad;
static void dmah_snap(uint32_t gp, uint8_t *b) {
    memcpy(b, g_ram + 0x4ac840u, 32);
    memcpy(b + 32, g_ram + ((gp - 0x7520u) & (IW_RAM_SIZE - 1u)), 64);
}
static void dmah_put(uint32_t gp, const uint8_t *b) {
    memcpy(g_ram + 0x4ac840u, b, 32);
    memcpy(g_ram + ((gp - 0x7520u) & (IW_RAM_SIZE - 1u)), b + 32, 64);
}
#endif
static int hle_dmah(const Handler *h, int cause, uint32_t gp) {   /* 1: done natively */
    if (s_hle_dmah < 0) {
        s_hle_dmah = !(getenv("IW_HLE_DMAH") && atoi(getenv("IW_HLE_DMAH")) == 0);
#ifdef IW_PC_DEBUG
        s_dmah_check = getenv("IW_DMAH_CHECK") && atoi(getenv("IW_DMAH_CHECK"));
#endif
    }
    extern volatile uint32_t g_ab_mask2;
    if (!s_hle_dmah || (g_ab_mask2 & 1u) || (h->func != 0x13ba90u && h->func != 0x13bc50u))
        return 0;
    uint32_t ch = (uint32_t)cause;
#ifdef IW_PC_DEBUG
    if (s_dmah_check && h->func == 0x13ba90u) {
        uint32_t q = h->arg, qs = 0x4ac8c0u + 76u * q;
        int start = dmaq_can_start(gp, q, ch);
        if (!start && (int32_t)LH(g_ram, qs + 4) > 0) {   /* (the other channel's case) */
            uint32_t item = LW(g_ram, gp - 0x76c0u + 4u * q) + LH(g_ram, qs + 6) * 24u;
            start = dmaq_can_start(gp, q, LW(g_ram, item)) || 1;   /* (not checked: it might start one) */
        }
        if (!start) {
            uint8_t s0[96], sn[96], sg[96];
            dmah_snap(gp, s0);
            hle_dmah_ba90(ch, q, gp);
            dmah_snap(gp, sn);
            dmah_put(gp, s0);
            uint32_t args[3] = {ch, q, 0};
            s_irq_cpu.r[28].w[0] = gp; s_irq_cpu.r[28].w[1] = 0;
            s_irq_cpu.r[29].w[0] = s_irq_stack_top; s_irq_cpu.r[29].w[1] = 0;
            plat_mutex_unlock(K);
            guest_call(&s_irq_cpu, h->func, 3, args);
            plat_mutex_lock(K);
            dmah_snap(gp, sg);
            s_dmah_checked++;
            if (memcmp(sn, sg, 96) && s_dmah_bad++ < 20)
                rt_log("native DMA handler 13ba90(%u, %u) differs from the guest's", ch, q);
            if ((s_dmah_checked & 0xFFFF) == 0)
                rt_log("native DMA handlers: %u checked, %u differ", s_dmah_checked, s_dmah_bad);
            return 1;
        }
    }
#endif
    if (h->func == 0x13bc50u)
        hle_dmah_bc50(ch);
    else
        hle_dmah_ba90(ch, h->arg, gp);
    return 1;
}

/* ---- The game's DMA queue send (0x13b760) natively (IW_DMA_SEND=0: off; IW_AB=dsend). Every VIF1 / GIF transfer of
   the game goes through it: interrupts off, the transfer put in the queue's ring, started at once when the queue and
   the channel are idle (0x13b920: six register writes, the last one the kick), interrupts on: and there the
   transfer's DMAC interrupt, already raised when the kick ended it, is delivered: the kernel's lock, the two handlers
   (native since build 157), the reschedule: ~5 us on the Vita (r167a: lock 1.2, delivery 3.0, reschedule 1.0), ~4000
   times a second in a fight, with the guest code and the register writes' way in ~3000 host instructions a send.
   Here, when the queue and the channel are idle, interrupts on, outside a handler, and the channel's DMAC handlers
   are the queue's own with nothing queued for them to start: the ring's entry written and taken (the indices and
   the count of sends as the guest code leaves them), the transfer started (hw_dma_start), the queue's transfer flag
   and the channel's owner set as 0x13b920 / 0x13b760 set them; and when the kick ended the transfer, the handlers
   run at once (kernel_dmac_now: what the interrupt's delivery at the send's EI ran, instruction for instruction in
   effect: both left idle again) with no interrupt raised. A transfer that goes on (the draw thread ends it) raises
   its interrupt as ever. Anything else pending is delivered at the next safe point, as after any EI.
   Only its callers in other files come here (the linker's --wrap): the scratchpad channels' sends (0x13b6a0 /
   0x13b700, the same file) are the guest's. ---- */
static uint32_t s_n_dmac[16];
static int s_dsend = -1;
volatile uint32_t g_dsend_fast, g_dsend_slow, g_dsend_later;
int hw_dma_idle(int ch);
int hw_dma_start(int ch, uint32_t madr, uint32_t qwc, uint32_t tadr, uint32_t sadr, uint32_t chcr_low);
/* (the channel's DMAC handlers: the queue's own, none with a transfer queued that it would start?) */
static int dmac_handlers_plain(int ch) {
    int n = 0;
    for (int i = 0; i < s_nhandlers; i++) {
        const Handler *h = &s_handlers[i];
        if (!h->used || !h->enabled || h->kind != 1 || h->cause != ch)
            continue;
        if (h->func == 0x13bc50u) { n++; continue; }
        if (h->func != 0x13ba90u || h->arg >= 4u || (int32_t)LH(g_ram, 0x4ac8c0u + 76u * h->arg + 4) > 0)
            return 0;
        n++;
    }
    return n;
}
static void kernel_dmac_now(int ch) {
    for (int i = 0; i < s_nhandlers; i++) {
        const Handler *h = &s_handlers[i];
        if (!h->used || !h->enabled || h->kind != 1 || h->cause != ch)
            continue;
        if (h->func == 0x13bc50u)
            hle_dmah_bc50((uint32_t)ch);
        else
            hle_dmah_ba90((uint32_t)ch, h->arg, h->gp ? h->gp : s_main_gp);
    }
    s_n_dmac[ch]++;
}
void __real_F_0013b760(CPU *restrict c, uint8_t *restrict m);
static int s_qsend_model, s_qsend_native;
void __wrap_F_0013b760(CPU *restrict c, uint8_t *restrict m);
/* (build 219, config/hle.txt "site": the models' chains' sends, FUN_00138900's at 0x138a0c and FUN_00138830's at
   0x1388e0; in the same file as FUN_0013b760 and so not through the link's wrap before: the guest's send). The
   native send kicks it marked (g_kick_model); the guest's queues it (the channel busy: most of a fight's), its ring
   slot marked for hle_qstart */
void hle_qsend_model(CPU *restrict c, uint8_t *restrict m) {
    uint32_t q = c->r[4].w[0], ch = c->r[5].w[0], *f = NULL;
    if (q < 4u && ch == 1u) {
        f = &s_qm_tadr[q][LH(m, 0x4ac8c0u + 76u * q + 8) & 255u];
        *f = (c->r[8].w[0] & 0x0FFFFFFFu) | 1u;
    }
    s_qsend_model = 1;
    s_qsend_native = 0;
    __wrap_F_0013b760(c, m);
    s_qsend_model = 0;
    if (f && s_qsend_native)
        *f = 0;
}
void __wrap_F_0013b760(CPU *restrict c, uint8_t *restrict m) {
    extern volatile uint32_t g_ab_mask2;
    if (IW_UNLIKELY(s_dsend < 0)) {
        s_dsend = !(getenv("IW_DMA_SEND") && atoi(getenv("IW_DMA_SEND")) == 0);
        if (s_hle_dmah < 0)
            s_hle_dmah = !(getenv("IW_HLE_DMAH") && atoi(getenv("IW_HLE_DMAH")) == 0);
        rt_log("DMA: the game's queue send %s", s_dsend ? "native where the queue and the channel are idle (IW_DMA_SEND=0: the guest's)" : "the guest's (IW_DMA_SEND=0)");
    }
    uint32_t q = c->r[4].w[0], ch = c->r[5].w[0], gp = c->r[28].w[0];
    if (s_dsend && s_hle_dmah > 0 && !(g_ab_mask2 & ((1u << 27) | 1u)) && q < 4u && (ch == 1u || ch == 2u) && !s_in_irq && s_int_enabled) {
        uint32_t qs = 0x4ac8c0u + 76u * q, size = LW(m, gp - 0x76c4u), wi = LH(m, qs + 8) & 0xFFFFu;
        if (LH(m, qs + 4) == 0 && (int32_t)LW(m, gp - 0x7520u + 4u * q) < 0 && (int32_t)LB(m, 0x4ac840u + ch) == -1 && (int32_t)LB(m, 0x4ac850u + ch) == -1 &&
            (LH(m, qs + 6) & 0xFFFFu) == wi && size > 1u && !(size & (size - 1u)) && wi < size && hw_dma_idle((int)ch) && dmac_handlers_plain((int)ch)) {
            /* 0x13b760: the ring's entry, the write index, the sends' count (the queue's count up and, the transfer
               started, down again); 0x13b920: the entry's transfer onto its channel, the read index */
            uint32_t item = LW(m, gp - 0x76c0u + 4u * q) + wi * 24u;
            uint32_t low = (c->r[6].w[0] & 1u) | (c->r[7].w[0] & 3u) << 2 | 0x140u;
            uint32_t tadr = c->r[8].w[0], madr = c->r[9].w[0], qwc = c->r[10].w[0], sadr = c->r[11].w[0];
            SW(m, item, ch);
            SW(m, item + 4, low);
            SW(m, item + 8, tadr);
            SW(m, item + 12, madr);
            SW(m, item + 16, qwc);
            SW(m, item + 20, sadr);
            uint32_t ni = (wi + 1u) & (size - 1u) & 0xFFFFu;
            SH(m, qs + 8, ni);
            SH(m, qs + 0xa, LH(m, qs + 0xa) + 1);
            /* (build 219: a model's chain, FUN_00138900's or FUN_00138830's send (hle_qsend_model): walked beside the
               game, gs.c gs_vif1_defer) */
            g_kick_model = s_qsend_model && ch == 1u;
            s_qsend_native = 1;
            int done = hw_dma_start((int)ch, madr, qwc, tadr, sadr, low);
            g_kick_model = 0;
            SW(m, gp - 0x7520u + 4u * q, 1u);
            SH(m, qs + 6, ni);
            SB(m, 0x4ac840u + ch, q);
            if (done) {
                kernel_dmac_now((int)ch);
                g_dsend_fast++;
            } else
                g_dsend_later++;
            c->r[2].w[0] = 0;
            c->r[2].w[1] = 0;
            return;
        }
    }
    g_dsend_slow++;
    __real_F_0013b760(c, m);
}

/* (the perf report: one safe point in 32 timed (the clock is a system call on the Vita, 0.7 us a read): the wait for
   the kernel's lock, the delivery, the guest handlers in it, the reschedule; those that switched threads apart) */
static int s_irq_timed;
volatile uint64_t g_irq_t[4];
volatile uint32_t g_irq_tn, g_irq_th, g_irq_tsw;
static void run_handlers_locked(int kind, int cause) {
    for (int i = 0; i < s_nhandlers; i++) {
        Handler *h = &s_handlers[i];
        if (!h->used || !h->enabled || h->kind != kind || h->cause != cause)
            continue;
        if (kind == 1 && hle_dmah(h, cause, h->gp ? h->gp : s_main_gp)) {
            if (s_irq_timed) g_irq_th++;
            continue;
        }
        uint32_t args[3] = {(uint32_t)cause, h->arg, 0};
        s_irq_cpu.r[28].w[0] = h->gp ? h->gp : s_main_gp;
        s_irq_cpu.r[28].w[1] = 0;
        s_irq_cpu.r[29].w[0] = s_irq_stack_top;
        s_irq_cpu.r[29].w[1] = 0;
        plat_mutex_unlock(K);
        EEW_PUSH(EEW_GUEST);
        uint64_t tg = s_irq_timed ? rt_now_us() : 0;
        guest_call(&s_irq_cpu, h->func, 3, args);
        if (s_irq_timed) { g_irq_t[3] += rt_now_us() - tg; g_irq_th++; }
        EEW_POP();
        plat_mutex_lock(K);
    }
}

static void run_alarms_locked(void) {
    uint64_t now = rt_now_us();
    for (int i = 0; i < MAX_ALARMS; i++) {
        Alarm *a = &s_alarms[i];
        if (!a->used || a->due_us > now)
            continue;
        a->used = 0;
        uint32_t args[3] = {(uint32_t)i, a->time, a->arg};
        s_irq_cpu.r[28].w[0] = s_main_gp;
        s_irq_cpu.r[29].w[0] = s_irq_stack_top;
        plat_mutex_unlock(K);
        guest_call(&s_irq_cpu, a->func, 3, args);
        plat_mutex_lock(K);
    }
}

/* callbacks the IOP side wants run on the EE (RPC end functions, CD callbacks): in interrupt context */
#define MAX_CBS 64
static struct { uint32_t func, a[3]; } s_cbs[MAX_CBS];
static int s_ncbs;

void kernel_queue_cb(uint32_t func, uint32_t x, uint32_t y, uint32_t z) {
    plat_mutex_lock(K);
    if (s_ncbs < MAX_CBS) {
        s_cbs[s_ncbs].func = func;
        s_cbs[s_ncbs].a[0] = x;
        s_cbs[s_ncbs].a[1] = y;
        s_cbs[s_ncbs].a[2] = z;
        s_ncbs++;
    } else
        rt_log("callback queue full");
    iw_pending = 1;
    if (!s_current)
        plat_cond_broadcast(s_idle_cond);
    plat_mutex_unlock(K);
}

static void run_cbs_locked(void) {
    while (s_ncbs > 0) {
        uint32_t func = s_cbs[0].func, a[3] = {s_cbs[0].a[0], s_cbs[0].a[1], s_cbs[0].a[2]};
        memmove(s_cbs, s_cbs + 1, sizeof s_cbs[0] * (size_t)(s_ncbs - 1));
        s_ncbs--;
        s_irq_cpu.r[28].w[0] = s_main_gp;
        s_irq_cpu.r[29].w[0] = s_irq_stack_top;
        plat_mutex_unlock(K);
        guest_call(&s_irq_cpu, func, 3, a);
        plat_mutex_lock(K);
    }
}

/* (the clock is a system call on the Vita, and deliver_locked looks twice an interrupt, ~4000 a second in a fight:
   not read while no alarm is set) */
static int s_alarm_any;
static int alarm_due(void) {
    if (!s_alarm_any)
        return 0;
    uint64_t now = rt_now_us();
    int used = 0;
    for (int i = 0; i < MAX_ALARMS; i++)
        if (s_alarms[i].used) {
            used = 1;
            if (s_alarms[i].due_us <= now)
                return 1;
        }
    if (!used)
        s_alarm_any = 0;
    return 0;
}

/* "ee idle: 61% thread 1 sleep 0 in 0012abcd, woken by intc2 (59/s) | ...": the EE's idle time (of the period) by
   the wait before it and what ended it, the biggest first */
int kernel_idle_report(char *buf, int n, uint64_t wall_us) {
    plat_mutex_lock(K);
    static const char *wt[] = {"", "sleep", "sema", "join"};
    int k = snprintf(buf, n, "ee idle:");
    double secs = (double)wall_us / 1e6;
    for (int pass = 0; pass < 5 && k < n - 96; pass++) {
        int best = -1;
        for (int i = 0; i < IDLE_N; i++)
            if (s_idle_tab[i].n && (best < 0 || s_idle_tab[i].us > s_idle_tab[best].us))
                best = i;
        if (best < 0 || s_idle_tab[best].us * 100 < wall_us)
            break;
        IdleKey *q = &s_idle_tab[best].k;
        char wake[16];
        if (q->wake == 0) snprintf(wake, sizeof wake, "?");
        else if (q->wake <= 15) snprintf(wake, sizeof wake, "intc%d", q->wake - 1);
        else if (q->wake < 64) snprintf(wake, sizeof wake, "dmac%d", q->wake - 32);
        else snprintf(wake, sizeof wake, q->wake == 64 ? "alarm" : "callback");
        k += snprintf(buf + k, n - k, "%s %.0f%% thread %u (from %08x) %s %u in %08x, woken by %s (%.0f/s)", pass ? " |" : "",
                      (double)s_idle_tab[best].us * 100.0 / (double)wall_us, q->tid, s_threads[q->tid].entry,
                      wt[q->wt < 4 ? q->wt : 0], q->wid, q->ra, wake, s_idle_tab[best].n / secs);
        s_idle_tab[best].us = 0;   /* (taken: the next pass finds the next) */
    }
    if (s_idle_other_us * 100 >= wall_us)
        k += snprintf(buf + k, n - k, " | %.0f%% other", (double)s_idle_other_us * 100.0 / (double)wall_us);
    memset(s_idle_tab, 0, sizeof s_idle_tab);
    s_idle_other_us = 0;
    plat_mutex_unlock(K);
    return k;
}

/* "ee waits: thread 1: 70% (sleep 0 woken by intc2 55/s, sema 3 by thread 4 ...) | ...": each thread's blocked time
   in the period, by its wait and what made it ready */
int kernel_waits_report(char *buf, int n, uint64_t wall_us) {
    plat_mutex_lock(K);
    static const char *wt[] = {"", "sleep", "sema", "join"};
    double secs = (double)wall_us / 1e6;
    int k = snprintf(buf, n, "ee waits:");
    for (int tid = 1; tid < MAX_THREADS && k < n - 160; tid++) {
        uint64_t tot = 0;
        for (int i = 0; i < TW_N; i++)
            if (s_tw[i].n && s_tw[i].k.tid == tid) tot += s_tw[i].us;
        if (tot * 50 < wall_us)
            continue;   /* (under 2%) */
        k += snprintf(buf + k, n - k, " | thread %d (from %08x): %.0f%%", tid, s_threads[tid].entry, (double)tot * 100.0 / (double)wall_us);
        for (int pass = 0; pass < 3 && k < n - 80; pass++) {
            int best = -1;
            for (int i = 0; i < TW_N; i++)
                if (s_tw[i].n && s_tw[i].k.tid == tid && (best < 0 || s_tw[i].us > s_tw[best].us)) best = i;
            if (best < 0 || s_tw[best].us * 100 < wall_us) break;
            TwKey *q = &s_tw[best].k;
            char wk[24];
            if (q->wake >= 128) snprintf(wk, sizeof wk, "thread %d", q->wake - 128);
            else if (q->wake <= 15) snprintf(wk, sizeof wk, "intc%d", q->wake - 1);
            else if (q->wake < 64) snprintf(wk, sizeof wk, "dmac%d", q->wake - 32);
            else snprintf(wk, sizeof wk, q->wake == 64 ? "alarm" : "callback");
            k += snprintf(buf + k, n - k, "%s %s %u %.0f%% by %s %.0f/s", pass ? "," : "", wt[q->wt < 4 ? q->wt : 0], q->wid,
                          (double)s_tw[best].us * 100.0 / (double)wall_us, wk, s_tw[best].n / secs);
            s_tw[best].n = 0;   /* (taken) */
            s_tw[best].us = 0;
        }
    }
    memset(s_tw, 0, sizeof s_tw);
    plat_mutex_unlock(K);
    return k;
}

/* for the log ("irq:" line): interrupts delivered by INTC line and DMA channel, and safe points that took them */
static uint32_t s_n_intc[15], s_n_safe;
int kernel_irq_report(char *buf, int n) {
    int k = snprintf(buf, n, "irq:");
    for (int i = 0; i < 15; i++)
        if (s_n_intc[i]) k += snprintf(buf + k, n - k, " intc%d %u", i, s_n_intc[i]);
    for (int i = 0; i < 16; i++)
        if (s_n_dmac[i]) k += snprintf(buf + k, n - k, " dmac%d %u", i, s_n_dmac[i]);
    k += snprintf(buf + k, n - k, " | safe points taken %u | mask %04x", s_n_safe, g_intc_mask);
    memset(s_n_intc, 0, sizeof s_n_intc);
    memset(s_n_dmac, 0, sizeof s_n_dmac);
    s_n_safe = 0;
    return k;
}

/* With K held: run everything pending. */
static void deliver_locked(void) {
    if (s_in_irq || !s_int_enabled)
        return;
    s_in_irq = 1;
    for (;;) {
        /* (the raises set their bits without the lock (kernel_raise_intc / dmac): the pending flag cleared before
           the bits are looked at, so that one raised after the look sets it again) */
        iw_pending = 0;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        uint32_t intc = __atomic_load_n(&s_irq_bits, __ATOMIC_ACQUIRE) & g_intc_mask;
        uint32_t dmac = __atomic_exchange_n(&s_dmac_bits, 0, __ATOMIC_ACQ_REL);
        int alarms = alarm_due();
        if (!intc && !dmac && !alarms && !s_ncbs)
            break;
        if (intc)
            __atomic_fetch_and(&s_irq_bits, ~intc, __ATOMIC_ACQ_REL);
        /* (s_wake: the first of these whose handler made a thread ready while the EE was idle) */
#define WAKE_NOTE(w) do { if (!s_current && !s_wake && pick_next()) s_wake = (uint8_t)(w); } while (0)
        for (int line = 0; line < 15; line++)
            if (intc & (1u << line)) {
                s_n_intc[line]++;
                s_cur_event = (uint8_t)(1 + line);
                tr_ev('h', (uint8_t)line, 0);
                run_handlers_locked(0, line);
                WAKE_NOTE(1 + line);
            }
        for (int ch = 0; ch < 16; ch++)
            if (dmac & (1u << ch)) {
                s_n_dmac[ch]++;
                s_cur_event = (uint8_t)(32 + ch);
                tr_ev('H', (uint8_t)ch, 0);
                run_handlers_locked(1, ch);
                WAKE_NOTE(32 + ch);
            }
        if (alarms) {
            s_cur_event = 64;
            run_alarms_locked();
            WAKE_NOTE(64);
        }
        if (s_ncbs) {
            s_cur_event = 65;
            run_cbs_locked();
            WAKE_NOTE(65);
        }
        s_cur_event = 0;
#undef WAKE_NOTE
    }
    s_in_irq = 0;
}

/* safe point in recompiled code */
void iw_irq(CPU *c, uint8_t *m) {
    (void)c;
    (void)m;
    if (s_in_irq)
        return;
    s_n_safe++;
    EEW_PUSH(EEW_IRQ);
    static unsigned tn;
    int timed = (tn++ & 31) == 0;
    uint64_t t0 = timed ? rt_now_us() : 0, t1 = 0, t2 = 0;
    plat_mutex_lock(K);
    if (timed) { t1 = rt_now_us(); s_irq_timed = 1; }
    deliver_locked();
    s_irq_timed = 0;
    if (timed) t2 = rt_now_us();
    uint32_t sw = s_nswitch;
    reschedule(cur_id());
    if (timed) {
        uint64_t t3 = rt_now_us();
        g_irq_t[0] += t1 - t0;
        g_irq_t[1] += t2 - t1;
        if (sw == s_nswitch) g_irq_t[2] += t3 - t2;
        else g_irq_tsw++;
        g_irq_tn++;
    }
    plat_mutex_unlock(K);
    EEW_POP();
}
volatile uint8_t g_ee_where;

void kernel_raise_intc(int line) {
    /* (without the lock while a guest thread runs: it looks at iw_pending at its next safe point; when the EE is
       idle, the lock for the timer thread's wake) */
    __atomic_fetch_or(&s_irq_bits, 1u << line, __ATOMIC_ACQ_REL);
    __atomic_fetch_or(&g_intc_stat, 1u << line, __ATOMIC_ACQ_REL);
    if (g_intc_mask & (1u << line))
        iw_pending = 1;
    if (!__atomic_load_n(&s_current, __ATOMIC_ACQUIRE)) {
        plat_mutex_lock(K);
        if (!s_current)
            plat_cond_broadcast(s_idle_cond);
        plat_mutex_unlock(K);
    }
}

void kernel_raise_dmac(int ch) {
    if (__atomic_load_n(&s_current, __ATOMIC_ACQUIRE)) {   /* (a guest thread runs: no lock, as kernel_raise_intc) */
        __atomic_fetch_or(&s_dmac_bits, 1u << ch, __ATOMIC_ACQ_REL);
        iw_pending = 1;
        if (__atomic_load_n(&s_current, __ATOMIC_ACQUIRE))
            return;
    }
    plat_mutex_lock(K);
    if (!s_current && s_idle_t0 && s_idle_pipe && !gs_pipe_busy()) {
        /* (the EE idle, its last transfer with the draw thread done now: only that part was a wait for drawing;
           the rest of its idle time, a sleep till the vertical blank, is its own pace) */
        g_ee_wait_pipe_us += rt_now_us() - s_idle_t0;
        s_idle_pipe = 0;
    }
    __atomic_fetch_or(&s_dmac_bits, 1u << ch, __ATOMIC_ACQ_REL);
    iw_pending = 1;
    if (!s_current)
        plat_cond_broadcast(s_idle_cond);
    plat_mutex_unlock(K);
}

const char *guest_fn_name(uint32_t a);
/* IW_WATCH=addr,addr,... (hex, up to 8): each word logged when it has changed since the last vertical blank, with
   the function the game's running thread was last in (host builds record it) */
static void watch_words(void) {
    static int n = -1;
    static uint32_t a[8], v[8];
    if (n < 0) {
        n = 0;
        const char *e = getenv("IW_WATCH");
        while (e && *e && n < 8) {
            a[n++] = (uint32_t)strtoul(e, (char **)&e, 16) & ~3u;
            while (*e == ',' || *e == ' ') e++;
        }
    }
    for (int i = 0; i < n; i++) {
        uint32_t x = g_r32(a[i]);
        if (x != v[i]) {
            uint32_t fn = s_current ? s_threads[s_current].cpu.fn : 0;
            rt_log("watch %08x: %08x -> %08x at frame %u (thread %d, in %08x %s)", a[i], v[i], x, g_frame_count,
                   s_current, fn, fn ? guest_fn_name(fn) : "");
            v[i] = x;
        }
    }
}

void kernel_vblank(int start) {
    if (start) {
        g_frame_count++;
        tr_ev('V', 1, 0);
        watch_words();
#ifdef IW_PC_DEBUG
        {   /* IW_RAM_DUMP=frame,frame,...: main memory written to ram_<frame>.bin at those vertical blanks (PC) */
            static const char *e = (const char *)-1;
            if (e == (const char *)-1) e = getenv("IW_RAM_DUMP");
            for (const char *p = e; p && *p; ) {
                uint32_t f = (uint32_t)strtoul(p, (char **)&p, 10);
                if (f == g_frame_count) {
                    char fn[64];
                    snprintf(fn, sizeof fn, "ram_%u.bin", f);
                    FILE *fp = fopen(fn, "wb");
                    if (fp) { fwrite(g_ram, 1, 32u << 20, fp); fclose(fp); }
                    rt_log("RAM written to %s", fn);
                }
                while (*p == ',') p++;
            }
        }
#endif
        gs_vblank();
        if (s_vsync_flag_addr) {
            g_w32(s_vsync_flag_addr, 1);
            if (s_vsync_csr_addr) {
                uint32_t csr = gs_priv_read32(0x12001000);
                g_w32(s_vsync_csr_addr, csr);
                g_w32(s_vsync_csr_addr + 4, 0);
            }
        }
    }
    kernel_raise_intc(start ? 2 : 3);
}

volatile int g_perf_where;
volatile uint32_t g_perf_pictures, g_perf_lists;
volatile uint64_t g_perf_render_us, g_perf_vu1_us, g_perf_draw_us, g_perf_kick_us;
volatile uint64_t g_gs_packed_us;
volatile uint32_t g_gs_packed_verts;
volatile uint64_t g_gs_begin_us, g_gs_packed_calls;
volatile uint64_t g_dma_ref_bytes, g_dma_inline_bytes;
volatile uint32_t g_perf_vu1_calls, g_perf_draws, g_perf_verts, g_perf_states;

/* IW_PROFILE=1 (host builds, where the code records the address of each call it makes): where the game's code
   spends its time, by the function the last call was made from, every 30 seconds */
const char *guest_fn_name(uint32_t a);
#define PROF_N 16384
static uint32_t s_prof_pc[PROF_N], s_prof_n[PROF_N];
static void prof_sample(void) {
    static int on = -1;
    static uint64_t last;
    if (on < 0)
        on = getenv("IW_PROFILE") != NULL;
    if (!on)
        return;
    if (s_current && g_perf_where == PERF_GAME) {
        uint32_t pc = s_threads[s_current].cpu.pc;
        uint32_t h = (pc * 2654435761u) >> 18;
        for (int k = 0; k < 64; k++, h = (h + 1) & (PROF_N - 1)) {
            if (s_prof_pc[h] == pc || s_prof_n[h] == 0) {
                s_prof_pc[h] = pc;
                s_prof_n[h]++;
                break;
            }
        }
    }
    uint64_t now = rt_now_us();
    if (!last)
        last = now;
    if (now - last < 30000000)
        return;
    last = now;
    /* by function */
    static const char *fn[4096];
    static uint32_t fc[4096];
    int nf = 0;
    uint32_t total = 0;
    for (int i = 0; i < PROF_N; i++) {
        if (!s_prof_n[i])
            continue;
        const char *name = guest_fn_name(s_prof_pc[i]);
        total += s_prof_n[i];
        int k;
        for (k = 0; k < nf && fn[k] != name; k++) {}
        if (k == nf && nf < 4096) { fn[nf] = name; fc[nf] = 0; nf++; }
        if (k < 4096) fc[k] += s_prof_n[i];
        s_prof_n[i] = 0;
        s_prof_pc[i] = 0;
    }
    rt_log("profile: %u samples of the game's code, by the function its last call was made from:", total);
    for (int r = 0; r < 25 && total; r++) {
        int best = -1;
        for (int k = 0; k < nf; k++)
            if (fc[k] && (best < 0 || fc[k] > fc[best])) best = k;
        if (best < 0) break;
        rt_log("  %5.1f%%  %s", fc[best] * 100.0 / total, fn[best]);
        fc[best] = 0;
    }
}

/* every 5 seconds: what the EE thread did (sampled each time the timer thread wakes) and what the GPU side did */
/* (the perf report on a thread of its own, IW_PERF=0: none: written on the timer thread, its 30-odd log lines held up
   the vertical blanks and interrupts ~110-140 ms every 5 s (r85e's timeline: no blank for that long at each report,
   then a burst), a stall of the game seven pictures long) */
static uint32_t s_perf_n[PERF_N + 1];
static volatile int s_perf_due;
static PlatMutex *s_perf_mx;
static PlatCond *s_perf_cv;
static int s_perf_on = -1;
static void perf_report_fn(void);
static void perf_thread(void *arg) {
    (void)arg;
    for (;;) {
        plat_mutex_lock(s_perf_mx);
        while (!s_perf_due)
            plat_cond_timedwait_us(s_perf_cv, s_perf_mx, 1000000);
        s_perf_due = 0;
        plat_mutex_unlock(s_perf_mx);
        perf_report_fn();
    }
}
static void perf_sample(void) {
    s_perf_n[s_current ? g_perf_where & 3 : PERF_N]++;
    prof_sample();
    tr_tick();
    if (s_perf_on < 0) {
        const char *e = getenv("IW_PERF");
        s_perf_on = e ? atoi(e) != 0 : 1;
        if (s_perf_on) {
            s_perf_mx = plat_mutex_create();
            s_perf_cv = plat_cond_create();
            plat_thread_create("perf", perf_thread, NULL, 128, 0);
        }
    }
    if (!s_perf_on)
        return;
    static uint64_t last;
    uint64_t now = rt_now_us();
    if (now - last < 250000)
        return;
    last = now;
    plat_mutex_lock(s_perf_mx);
    s_perf_due = 1;
    plat_cond_signal(s_perf_cv);
    plat_mutex_unlock(s_perf_mx);
}
extern void tasks_report(double secs);
void GsGpu_MemInfo(char *buf, int n);
int GsVu1_Report(char *buf, int n, double secs);
int plat_cpu_report(char *buf, int n, uint64_t wall_us);
int plat_vsync_report(char *buf, int n, uint64_t wall_us);
int kernel_threads_report(char *buf, int n), ipu_report(char *buf, int n), cri_report(char *buf, int n);
int kernel_irq_report(char *buf, int n);
int kernel_idle_report(char *buf, int n, uint64_t wall_us);
int kernel_waits_report(char *buf, int n, uint64_t wall_us);
static void perf_report_fn(void) {
    uint32_t *const n = s_perf_n;
    static uint32_t vbl0, pic0, lists0;
    static uint64_t t0, r0, vu0, d0, ku0, g0, qb0, rb0, ib0;
    extern volatile uint64_t g_perf_queued_bytes;
    extern volatile uint64_t g_perf_gs_us;
    static uint32_t vc0, sk0, dr0, st0, ve0;
    extern volatile uint32_t g_perf_skipped;
    uint64_t now = rt_now_us();
    if (!t0) {
        t0 = now;
        vbl0 = g_frame_count;
        return;
    }
    if (now - t0 < 5000000)
        return;
    double s = (double)(now - t0) / 1e6;
    {
        tasks_report(s);
    }
#ifndef PLATFORM_VITA
    {   /* (make host-pgogen: the clang profile written every 20 s, a run that is killed keeps it; LLVM_PROFILE_FILE) */
        extern int __llvm_profile_write_file(void) __attribute__((weak));
        static uint64_t pw;
        if (__llvm_profile_write_file && now - pw >= 20000000) {
            pw = now;
            __llvm_profile_write_file();
        }
    }
#endif
    uint32_t tot = 0;
    for (int i = 0; i <= PERF_N; i++)
        tot += n[i];
    if (!tot)
        tot = 1;
    double pics = (g_perf_pictures - pic0) / s;
    double lists = (g_perf_lists - lists0) / s;
    {
        extern void plat_memstats_report(void) __attribute__((weak));
        if (plat_memstats_report)
            plat_memstats_report();
    }
    extern unsigned gGpuTexDecodes, gGpuTexHits, gGsUploadsSkipped, gGsUploadsWritten, gGpuTexById, gGpuTexHashed;
    static unsigned ha0;
    static unsigned id0;
    extern uint64_t gGsUploadBytes;
    static uint64_t ub0;
    extern unsigned gGsUploadsDeferred, gGsUploadsMaterialized;
    static unsigned de0, ma0;
    static unsigned dec0, hit0, us0, uw0;
    rt_log("perf: %.1f vblanks/s, %.1f pictures/s (%.1f skipped), %.1f lists/s | EE thread: game %u%%, GS %u%% (%.0f KB queued per picture: %.0f by reference, %.0f in the lists), VU1 %u%% (%.1f ms per picture, %.1f of it GS kicks, %.0f calls per picture), waiting for the GPU %u%%, idle %u%% | draw thread busy %u%% | gs thread busy %u%% | render thread busy %u%% (%.0f draws, %.0f states, %.1fk vertices per list) | textures decoded %.0f/s (%.0f reused, %.0f known by upload, %.0f by memory) | uploads %.0f/s, %.0f KB per picture (%.0f deferred, %.0f of those written later)",
           (g_frame_count - vbl0) / s, pics, (g_perf_skipped - sk0) / s, (g_perf_lists - lists0) / s,
           n[PERF_GAME] * 100 / tot, n[PERF_GS] * 100 / tot, pics > 0 ? (double)(g_perf_queued_bytes - qb0) / 1024.0 / s / pics : 0.0,
           pics > 0 ? (double)(g_dma_ref_bytes - rb0) / 1024.0 / s / pics : 0.0, pics > 0 ? (double)(g_dma_inline_bytes - ib0) / 1024.0 / s / pics : 0.0,
           n[PERF_VU1] * 100 / tot,
           pics > 0 ? (double)(g_perf_vu1_us - vu0) / 1000.0 / s / pics : 0.0,
           pics > 0 ? (double)(g_perf_kick_us - ku0) / 1000.0 / s / pics : 0.0,
           pics > 0 ? (double)(g_perf_vu1_calls - vc0) / s / pics : 0.0, n[PERF_GPUWAIT] * 100 / tot,
           n[PERF_N] * 100 / tot, (unsigned)((g_perf_draw_us - d0) / 10000 / s), (unsigned)((g_perf_gs_us - g0) / 10000 / s),
           (unsigned)((g_perf_render_us - r0) / 10000 / s),
           lists > 0 ? (g_perf_draws - dr0) / s / lists : 0.0, lists > 0 ? (g_perf_states - st0) / s / lists : 0.0,
           lists > 0 ? (g_perf_verts - ve0) / 1000.0 / s / lists : 0.0,
           (gGpuTexDecodes - dec0) / s, (gGpuTexHits - hit0) / s, (gGpuTexById - id0) / s, (gGpuTexHashed - ha0) / s,
           (gGsUploadsSkipped + gGsUploadsWritten - us0 - uw0) / s, pics > 0 ? (double)(gGsUploadBytes - ub0) / 1024.0 / s / pics : 0.0,
           (gGsUploadsDeferred - de0) / s, (gGsUploadsMaterialized - ma0) / s);
    {   /* (build 229) the draw thread's exact time a drawn picture (gs.c draw_thread; its waits for work left out), and
           with IW_AB_PIC=1 each A/B half's, the halves taking turns picture by picture */
        extern volatile uint64_t g_draw_pic_sum_us, g_draw_ab_us[2];
        extern volatile uint32_t g_draw_pic_n, g_draw_ab_n[2], g_ab_pic_bit3, g_ab_pic_bit1;
        static uint64_t ds0, da0[2];
        static uint32_t dn0, dan0[2];
        const uint32_t dn = g_draw_pic_n - dn0, an0 = g_draw_ab_n[0] - dan0[0], an1 = g_draw_ab_n[1] - dan0[1];
        if (g_ab_pic_bit3 | g_ab_pic_bit1)
            rt_log("draw: %.2f ms a drawn picture, its waits left out (%u pictures) [A/B by pictures: on %.2f ms (%u), off %.2f ms (%u)]",
                   dn ? (double)(g_draw_pic_sum_us - ds0) / 1000.0 / dn : 0.0, dn,
                   an0 ? (double)(g_draw_ab_us[0] - da0[0]) / 1000.0 / an0 : 0.0, an0, an1 ? (double)(g_draw_ab_us[1] - da0[1]) / 1000.0 / an1 : 0.0, an1);
        else
            rt_log("draw: %.2f ms a drawn picture, its waits left out (%u pictures)", dn ? (double)(g_draw_pic_sum_us - ds0) / 1000.0 / dn : 0.0, dn);
        {   /* (build 230, IW_PIECE_STAT=1, gs.c) the VU1 work in the referenced pieces the picture before had too */
            extern volatile uint64_t g_pst_calls[3], g_pst_pieces[3];
            static uint64_t pc0[3], pp0[3];
            uint64_t pc[3], pp[3], t = 0;
            for (int k = 0; k < 3; k++) { pc[k] = g_pst_calls[k] - pc0[k]; pp[k] = g_pst_pieces[k] - pp0[k]; t += pc[k]; pc0[k] = g_pst_calls[k]; pp0[k] = g_pst_pieces[k]; }
            if (t && dn)
                rt_log("pieces: of a drawn picture's %.0f VU1 calls %.1f%% in referenced pieces the picture before had too (%.0f pieces), %.1f%% in new ones (%.0f), %.1f%% in copied entries (%.0f)",
                       (double)t / dn, 100.0 * pc[0] / t, (double)pp[0] / dn, 100.0 * pc[1] / t, (double)pp[1] / dn, 100.0 * pc[2] / t, (double)pp[2] / dn);
        }
        ds0 = g_draw_pic_sum_us; dn0 = g_draw_pic_n;
        da0[0] = g_draw_ab_us[0]; da0[1] = g_draw_ab_us[1]; dan0[0] = g_draw_ab_n[0]; dan0[1] = g_draw_ab_n[1];
    }
    plat_pmon_report(s);   /* (IW_PMON) */
    plat_pgo_tick();       /* (IW_PGO_GEN) */
    {   /* the decoded textures kept (gs_gles.c's tex_budget) */
        extern volatile uint32_t g_tex_mb, g_tex_freed;
        extern volatile uint32_t g_arena_waits, g_arena_wait_us, g_arena_lists_off, g_ixr_waits, g_ixr_lists_off;
        static uint32_t tf0, aw0, au0, ao0, iw0, io0;
        rt_log("textures: %u MB decoded in the slots, %.1f/s given up (IW_TEX_MB) | vertex arena: %.1f waits/s for the GPU, %.1f ms/s, %.1f lists/s too big for it"
               " | index ring: %.1f waits/s, %.1f lists/s too big",
               g_tex_mb, (g_tex_freed - tf0) / s, (g_arena_waits - aw0) / s, (g_arena_wait_us - au0) / 1000.0 / s, (g_arena_lists_off - ao0) / s,
               (g_ixr_waits - iw0) / s, (g_ixr_lists_off - io0) / s);
        ao0 = g_arena_lists_off;
        iw0 = g_ixr_waits;
        io0 = g_ixr_lists_off;
        tf0 = g_tex_freed;
        aw0 = g_arena_waits;
        au0 = g_arena_wait_us;
    }
    {   /* the characters' skinning (hle_skin.c) against the vertices drawn: how much of the VU1 work is theirs */
        extern volatile uint32_t g_skin_verts, g_skin_groups;
        static uint32_t sv0, sg0, pv0;
        if (pics > 0)
            rt_log("skin: %.0f vertices skinned per picture in %.0f bone groups; %.0f vertices drawn per picture",
                   (g_skin_verts - sv0) / s / pics, (g_skin_groups - sg0) / s / pics, (g_perf_verts - pv0) / s / pics);
        sv0 = g_skin_verts;
        sg0 = g_skin_groups;
        pv0 = g_perf_verts;
    }
#ifndef PLATFORM_VITA
    {   /* IW_PEEK=addr,addr,... (hex): guest words, now and then (PC) */
        const char *e = getenv("IW_PEEK");
        if (e) {
            char b[512];
            int o = 0;
            while (*e && o < 480) {
                uint32_t a = (uint32_t)strtoul(e, (char **)&e, 16);
                uint32_t v = a + 4 <= (32u << 20) ? *(uint32_t *)(g_ram + a) : 0;
                o += snprintf(b + o, sizeof b - o, " %08x=%08x", a, v);
                if (*e == ',') e++; else break;
            }
            rt_log("peek:%s", b);
        }
    }
#endif
    {   /* the game's thread: its DMA kicks (time, count by channel) and system calls (the most frequent) */
        extern volatile uint64_t g_dma_kick_us[10];
        extern volatile uint32_t g_dma_kicks[10], g_syscalls[128];
        extern volatile uint64_t g_dma_bytes[10];
        static uint64_t ku0[10], kb0[10];
        static uint32_t kn0[10], sc0[128];
        char b[900];
        int o = 0;
        for (int ch = 0; ch < 10; ch++)
            if (g_dma_kicks[ch] - kn0[ch])
                o += snprintf(b + o, sizeof b - o, " ch%d %.0f/s %.1f ms/s %.0f KB/s", ch, (g_dma_kicks[ch] - kn0[ch]) / s,
                              (g_dma_kick_us[ch] - ku0[ch]) / 1000.0 / s, (g_dma_bytes[ch] - kb0[ch]) / 1024.0 / s);
        o += snprintf(b + o, sizeof b - o, " | system calls:");
        uint32_t d[128];
        for (int i = 0; i < 128; i++) { d[i] = g_syscalls[i] - sc0[i]; sc0[i] = g_syscalls[i]; }
        for (int k = 0; k < 6; k++) {
            int best = -1;
            for (int i = 0; i < 128; i++) if (d[i] && (best < 0 || d[i] > d[best])) best = i;
            if (best < 0) break;
            o += snprintf(b + o, sizeof b - o, " %02x %.0f/s", best, d[best] / s);
            d[best] = 0;
        }
        {   /* the safe points' timed sample (per call, us) */
            static uint64_t it0[4];
            static uint32_t itn0, ith0, itsw0;
            uint32_t tn = g_irq_tn - itn0, th = g_irq_th - ith0, tsw = g_irq_tsw - itsw0;
            if (tn) {
                uint32_t nsw = tn - tsw;
                o += snprintf(b + o, sizeof b - o, " | safe points (1 in 32 timed, us): lock %.2f, delivery %.2f (guest %.2f in %.2f handlers), reschedule %.2f, %.1f%% switched",
                              (g_irq_t[0] - it0[0]) / (double)tn, (g_irq_t[1] - it0[1]) / (double)tn, (g_irq_t[3] - it0[3]) / (double)tn,
                              th / (double)tn, nsw ? (g_irq_t[2] - it0[2]) / (double)nsw : 0.0, tsw * 100.0 / tn);
            }
            for (int i = 0; i < 4; i++) it0[i] = g_irq_t[i];
            itn0 = g_irq_tn; ith0 = g_irq_th; itsw0 = g_irq_tsw;
        }
        {
            extern volatile uint32_t g_spr_skips, g_spr_mats;
            static uint32_t sk0, sm0;
            o += snprintf(b + o, sizeof b - o, " | scratchpad copies not made %.0f/s, its image made real %.0f/s", (g_spr_skips - sk0) / s, (g_spr_mats - sm0) / s);
            sk0 = g_spr_skips; sm0 = g_spr_mats;
        }
        {   /* (hle_libc.c: the game's memset / memcpy natively, and those left to the recompiled ones) */
            extern volatile uint32_t g_hle_mem_calls[2], g_hle_mem_real[2];
            extern volatile uint64_t g_hle_mem_bytes[2];
            static uint32_t mc0[2], mr0[2];
            static uint64_t mb0[2];
            o += snprintf(b + o, sizeof b - o, " | memset %.0f/s (%.0f KB/s, %.0f/s recompiled), memcpy %.0f/s (%.0f KB/s, %.0f/s recompiled)",
                          (g_hle_mem_calls[0] - mc0[0]) / s, (double)(g_hle_mem_bytes[0] - mb0[0]) / 1024.0 / s, (g_hle_mem_real[0] - mr0[0]) / s,
                          (g_hle_mem_calls[1] - mc0[1]) / s, (double)(g_hle_mem_bytes[1] - mb0[1]) / 1024.0 / s, (g_hle_mem_real[1] - mr0[1]) / s);
            for (int k = 0; k < 2; k++) { mc0[k] = g_hle_mem_calls[k]; mr0[k] = g_hle_mem_real[k]; mb0[k] = g_hle_mem_bytes[k]; }
        }
        {
            static uint32_t df0, ds0, dl0;
            o += snprintf(b + o, sizeof b - o, " | queue sends native %.0f/s (%.0f/s of them ended later), the guest's %.0f/s", (g_dsend_fast + g_dsend_later - df0 - dl0) / s,
                          (g_dsend_later - dl0) / s, (g_dsend_slow - ds0) / s);
            df0 = g_dsend_fast; ds0 = g_dsend_slow; dl0 = g_dsend_later;
        }
        {   /* (build 219: the models' chains walked beside the game) */
            extern volatile uint32_t g_defer_jobs, g_defer_by_draw, g_defer_by_game, g_defer_busy, g_defer_chk_bad, g_defer_freed_waits;
            extern volatile uint64_t g_defer_draw_wait_us;
            static uint32_t j0, d0, g0, b0;
            static uint64_t w0;
            if (g_defer_jobs != j0)
                o += snprintf(b + o, sizeof b - o, " | models' chains walked beside the game %.0f/s (%.0f/s by the draw thread, %.1f ms/s, %.0f/s by the mirror; "
                              "%.0f/s at the kick, no job free; %u differed; the mirror's waits ended on a freed job %u so far)", (g_defer_jobs - j0) / s, (g_defer_by_draw - d0) / s,
                              (g_defer_draw_wait_us - w0) / 1000.0 / s, (g_defer_by_game - g0) / s, (g_defer_busy - b0) / s, g_defer_chk_bad, g_defer_freed_waits);
            j0 = g_defer_jobs; d0 = g_defer_by_draw; g0 = g_defer_by_game; b0 = g_defer_busy; w0 = g_defer_draw_wait_us;
        }
        {   /* (build 220: a mesh's packets natively, hle_mesh.c) */
            extern volatile uint32_t g_meshpk_calls, g_meshpk_native;
            static uint32_t c0, n0;
            if (g_meshpk_calls != c0)
                o += snprintf(b + o, sizeof b - o, " | mesh packets %.0f/s, %.0f/s native", (g_meshpk_calls - c0) / s, (g_meshpk_native - n0) / s);
            c0 = g_meshpk_calls; n0 = g_meshpk_native;
        }
        rt_log("ee: DMA kicks%s", b);
        for (int ch = 0; ch < 10; ch++) { ku0[ch] = g_dma_kick_us[ch]; kn0[ch] = g_dma_kicks[ch]; kb0[ch] = g_dma_bytes[ch]; }
    }
    {   /* the FRAME register (where the GS draws): set through PATH2/PATH3 packets (the draw thread sees those) */
        extern volatile uint32_t g_frame_sets_p23, g_frame_sets_all, g_pic_drawn, g_pic_skipped;
        extern volatile uint64_t g_ee_wait_pipe_us;
        static uint32_t f0, a0, pd0, ps0;
        static uint64_t pw0;
        extern volatile uint32_t g_md_dropped, g_md_drawn, g_md_even, g_ma_steps, g_draw_pic_us;
        static uint32_t md0, mw0, ma0, me0, shc1, mwt0;
        extern volatile uint32_t g_md_waits;
        static uint64_t shb1, shi1, sst1;
        extern volatile uint64_t g_sh_bytes, g_sh_img_bytes, g_sh_still_bytes;
        extern volatile uint32_t g_sh_count;
        rt_log("frame: the game's pictures %.1f/s, %.1f/s of them drawn, %.1f/s skipped; the EE waited for the draw thread %.0f ms/s; FRAME set %.0f/s through EE packets, %.0f/s in all; character select's steps %.1f/s dropped (%.1f/s for an even pace), %.1f/s drawn, %.1f/s in step with the draw thread; the draw thread %.1f ms a drawn picture; the mirror's copies %.1f/s, %.0f KB each (%.0f KB of pictures' bytes, %.0f KB of still ones left to main memory), waits instead %.1f/s",
               (g_pic_drawn + g_pic_skipped - pd0 - ps0) / s, (g_pic_drawn - pd0) / s, (g_pic_skipped - ps0) / s,
               (g_ee_wait_pipe_us - pw0) / 1000.0 / s, (g_frame_sets_p23 - f0) / s, (g_frame_sets_all - a0) / s,
               (g_md_dropped - md0) / s, (g_md_even - me0) / s, (g_md_drawn - mw0) / s, (g_ma_steps - ma0) / s, g_draw_pic_us / 1000.0,
               (g_sh_count - shc1) / s, g_sh_count != shc1 ? (g_sh_bytes - shb1) / 1024.0 / (g_sh_count - shc1) : 0.0,
               g_sh_count != shc1 ? (g_sh_img_bytes - shi1) / 1024.0 / (g_sh_count - shc1) : 0.0,
               g_sh_count != shc1 ? (g_sh_still_bytes - sst1) / 1024.0 / (g_sh_count - shc1) : 0.0, (g_md_waits - mwt0) / s);
        {   /* (build 210: the game's packets in two buffers by turns, gs.c) */
            extern volatile uint32_t g_pk_swaps, g_pk_waits, g_pk_max_kb;
            extern volatile uint64_t g_pk_wait_us, g_pk_ref_bytes;
            static uint32_t pks0, pkw0;
            static uint64_t pkwu0, pkb0;
            if (g_pk_swaps != pks0)
                rt_log("packets: the game's packets in two buffers by turns, %.1f changes/s, %.0f KB a change referred to where they lie, %u KB of the second buffer used at most; waits for the draw thread %.1f/s, %.1f ms/s",
                       (g_pk_swaps - pks0) / s, (g_pk_ref_bytes - pkb0) / 1024.0 / (g_pk_swaps - pks0), g_pk_max_kb,
                       (g_pk_waits - pkw0) / s, (g_pk_wait_us - pkwu0) / 1000.0 / s);
            pks0 = g_pk_swaps;
            pkw0 = g_pk_waits;
            pkwu0 = g_pk_wait_us;
            pkb0 = g_pk_ref_bytes;
        }
        shi1 = g_sh_img_bytes;
        sst1 = g_sh_still_bytes;
        mwt0 = g_md_waits;
        shc1 = g_sh_count;
        shb1 = g_sh_bytes;
        me0 = g_md_even;
        ma0 = g_ma_steps;
        md0 = g_md_dropped;
        mw0 = g_md_drawn;
        f0 = g_frame_sets_p23;
        a0 = g_frame_sets_all;
        pd0 = g_pic_drawn;
        ps0 = g_pic_skipped;
        pw0 = g_ee_wait_pipe_us;
    }
    {   /* the GS thread's uploads: how many shared bytes already in the pool, how much was copied, time in them */
        extern unsigned gGsUploadsShared;
        extern uint64_t gGsUploadCopied, gGsXferUs;
        static unsigned sh0, de1;
        static uint64_t cp0, xu0, ub1;
        extern unsigned gGsUniUploads;
        static unsigned uu0;
        rt_log("uploads: %.0f/s, %.0f KB/s (%.0f deferred/s, %.0f of them sharing bytes already there), %.0f KB/s copied, %.1f ms/s in them on the GS thread, %.1f/s one colour all over into targets (not copied)",
               (gGsUploadsSkipped + gGsUploadsWritten + gGsUploadsDeferred - us0 - uw0 - de1) / s, (double)(gGsUploadBytes - ub1) / 1024.0 / s,
               (gGsUploadsDeferred - de1) / s, (gGsUploadsShared - sh0) / s, (double)(gGsUploadCopied - cp0) / 1024.0 / s,
               (double)(gGsXferUs - xu0) / 1000.0 / s, (gGsUniUploads - uu0) / s);
        uu0 = gGsUniUploads;
        {   /* the copier thread (IW_DMA_COPY=6) */
            extern volatile uint64_t g_cq_bytes, g_cq_fwd_bytes, g_cq_pool_bytes, g_cq_pool_wait_us;
            extern volatile uint32_t g_cq_fwd_n, g_cq_ends, g_cq_fwd_ends;
            static uint64_t cb0, fb0, pb0, pw0;
            static uint32_t fn0, ce0, fe0;
            if (g_cq_bytes != cb0)
                rt_log("copier: %.0f KB/s copied for the draw thread (%.0f KB/s of it into its pool, waiting for room %.1f ms/s), "
                       "%.0f transfers/s ended by it; %.0f refs/s (%.0f KB/s) passed on by reference, %.0f transfers/s ended by "
                       "the draw thread for them",
                       (double)(g_cq_bytes + g_cq_pool_bytes - cb0 - pb0) / 1024.0 / s, (double)(g_cq_pool_bytes - pb0) / 1024.0 / s,
                       (double)(g_cq_pool_wait_us - pw0) / 1000.0 / s, (g_cq_ends - ce0) / s, (g_cq_fwd_n - fn0) / s,
                       (double)(g_cq_fwd_bytes - fb0) / 1024.0 / s, (g_cq_fwd_ends - fe0) / s);
            cb0 = g_cq_bytes; fb0 = g_cq_fwd_bytes; fn0 = g_cq_fwd_n; ce0 = g_cq_ends; fe0 = g_cq_fwd_ends;
            pb0 = g_cq_pool_bytes; pw0 = g_cq_pool_wait_us;
        }
        {   /* the L2 prefetcher (gs.c, IW_L2PF) */
            extern volatile uint64_t g_l2pf_bytes, g_l2pf_seq_bytes, g_l2pf_dedup_bytes;
            extern volatile uint32_t g_l2pf_behind;
            static uint64_t lb0, ls0, ld0;
            static uint32_t lh0;
            if (g_l2pf_bytes != lb0 || g_l2pf_behind != lh0)
                rt_log("l2pf: %.0f KB/s read ahead of the draw thread (and %.0f KB/s after the last reference; %.0f KB/s not read again, read lately), overtaken by it %.0f/s",
                       (double)(g_l2pf_bytes - lb0) / 1024.0 / s, (double)(g_l2pf_seq_bytes - ls0) / 1024.0 / s,
                       (double)(g_l2pf_dedup_bytes - ld0) / 1024.0 / s, (g_l2pf_behind - lh0) / s);
            lb0 = g_l2pf_bytes; lh0 = g_l2pf_behind; ls0 = g_l2pf_seq_bytes; ld0 = g_l2pf_dedup_bytes;
        }
        {   /* VIF1 transfers ended early, their tails copied (gs.c, IW_DMA_TAIL_KB) */
            extern volatile uint32_t g_dtail_early, g_dtail_plain;
            static uint32_t de0, dp0;
            if (g_dtail_early != de0 || g_dtail_plain != dp0)
                rt_log("dma tails: %.0f/s transfers ended with their tails copied, %.0f/s ended when worked (a last reference too big)",
                       (g_dtail_early - de0) / s, (g_dtail_plain - dp0) / s);
            de0 = g_dtail_early; dp0 = g_dtail_plain;
        }
        {   /* the upload tokens (gs.c, gs_core.c) */
            extern volatile uint32_t g_tok_n, g_tok_full;
            extern volatile uint64_t g_tok_bytes;
            extern unsigned gGsTokHits, gGsTokMiss, gGsTokRegs;
            extern volatile uint32_t g_tfp_hits, g_tfp_miss;
            extern volatile uint32_t g_nvs_memo, g_nvs_sampled, g_nvs_sparse, g_tfp_sparse;
            static uint32_t tn0, tf0, fh0, fm0, nm0, ns0, nsp0, tsp0;
            static uint64_t tb0;
            static unsigned th0, tm0, tr0;
            if (g_tok_n != tn0 || g_tok_full != tf0)
                rt_log("upload tokens: %.0f/s (%.0f KB/s not sent), %.0f/s sent whole; at the GS: %.0f/s from the pool, %.0f/s read again, %.0f/s remembered; hashes known by a sample %.0f/s, worked out %.0f/s",
                       (g_tok_n - tn0) / s, (double)(g_tok_bytes - tb0) / 1024.0 / s, (g_tok_full - tf0) / s, (gGsTokHits - th0) / s,
                       (gGsTokMiss - tm0) / s, (gGsTokRegs - tr0) / s, (g_tfp_hits - fh0) / s, (g_tfp_miss - fm0) / s);
            if (g_nvs_memo != nm0 || g_nvs_sampled != ns0 || g_tfp_sparse != tsp0)   /* (build 235, 236) */
                rt_log("samples: still pieces' %.0f/s in full, %.0f/s sparse, %.0f/s known from the piece's first walk in the picture; "
                       "uploads' %.0f/s in full, %.0f/s sparse",
                       (g_nvs_sampled - ns0) / s, (g_nvs_sparse - nsp0) / s, (g_nvs_memo - nm0) / s,
                       (g_tfp_hits + g_tfp_miss - fh0 - fm0) / s, (g_tfp_sparse - tsp0) / s);
            fh0 = g_tfp_hits; fm0 = g_tfp_miss; nm0 = g_nvs_memo; ns0 = g_nvs_sampled; nsp0 = g_nvs_sparse; tsp0 = g_tfp_sparse;
            tn0 = g_tok_n; tf0 = g_tok_full; tb0 = g_tok_bytes; th0 = gGsTokHits; tm0 = gGsTokMiss; tr0 = gGsTokRegs;
        }
        sh0 = gGsUploadsShared;
        de1 = gGsUploadsDeferred;
        cp0 = gGsUploadCopied;
        xu0 = gGsXferUs;
        ub1 = gGsUploadBytes;
    }
    {   /* the GS thread: the VU programs' vertices into the GPU's list, the draw states it worked out */
        extern volatile uint64_t g_gs_packed_us;
        extern volatile uint32_t g_gs_packed_verts, g_gs_state_builds;
        extern unsigned g_gs_state_hits, g_gs_state_mru, g_gs_slot_memo;
        static uint64_t pu0;
        static uint32_t pv0, sb0, sh0, sm0, ss0, sg0;
        extern volatile uint32_t g_gs_sig_hits;
        static uint64_t gb0, gc0;
        static uint32_t hv0, hb0, hm0, sk0;
        extern volatile uint32_t g_gs_hv_verts, g_gs_hv_blocks, g_hv_merged, g_gs_state_kept;
        rt_log("gs: %.0fk packed vertices/s (%.1f ms/s, %.1f of it working out the draw, %.0f packets/s), %.0fk homogeneous vertices/s (%.0f blocks/s, %.0f/s drawn with the one before), %.0f draw states worked out/s (%.0f kept while the registers' signature stood, %.0f more found worked out before, %.0f of them by the registers' signature, %.0f among the last four, %.0f with their texture slot as it was)", (g_gs_packed_verts - pv0) / 1000.0 / s,
               (double)(g_gs_packed_us - pu0) / 1000.0 / s, (double)(g_gs_begin_us - gb0) / 1000.0 / s, (double)(g_gs_packed_calls - gc0) / s,
               (g_gs_hv_verts - hv0) / 1000.0 / s, (g_gs_hv_blocks - hb0) / s, (g_hv_merged - hm0) / s,
               (g_gs_state_builds - sb0) / s, (g_gs_state_kept - sk0) / s, (g_gs_state_hits - sh0) / s, (g_gs_sig_hits - sg0) / s, (g_gs_state_mru - sm0) / s, (g_gs_slot_memo - ss0) / s);
        sm0 = g_gs_state_mru; ss0 = g_gs_slot_memo; sg0 = g_gs_sig_hits;
        pu0 = g_gs_packed_us; pv0 = g_gs_packed_verts; sb0 = g_gs_state_builds; sh0 = g_gs_state_hits; gb0 = g_gs_begin_us; gc0 = g_gs_packed_calls;
        hv0 = g_gs_hv_verts; hb0 = g_gs_hv_blocks; hm0 = g_hv_merged; sk0 = g_gs_state_kept;
    }
    {   /* the render thread: per list */
        extern volatile uint64_t g_rt_draw_us, g_rt_present_us, g_rt_opx_us;
        extern volatile uint32_t g_rt_switches, g_rt_tgtsamples, g_rt_uploads, g_rt_copies, g_rt_fills, g_rt_prog_switches;
        extern volatile uint32_t g_rt_nodepth, g_rt_deflicker, g_rt_noop, g_rt_date2, g_rt_mips, g_rt_hoisted, g_rt_nodepth_load, g_rt_scull_in, g_rt_scull_out, g_rt_qw1, g_rt_zclears;
        extern volatile uint32_t g_rt_nat_draws, g_gs_nv_blocks, g_flips_elided, g_flips_made;
        static uint32_t rnd0, gnb0, fle0, flm0;
        static uint64_t rd0, rp0, rx0;
        static uint32_t rs0, rt0, ru0, rc0, rfl0, rq0, rz0, rf0, rn0, ra0, rm0, rh0, rl0, rci0, rco0, rw0, rzc0;
        double nl = lists * s;
        char mem[160];
        GsGpu_MemInfo(mem, sizeof mem);
        if (nl > 0)
            rt_log("render: per list %.2f ms drawing (%.1f target switches, %.1f of them without depth, %.1f without its load, %.1f runs drawn first, %.1f deflicker passes left out, %.1f draws that change nothing left out, %.1f depth clears drawn as clears, %.1f program switches, %.1f homogeneous draws read without a division, %.1f destination alpha test passes, %.0f of %.0f shadow triangles left out, %.1f draws from a target, %.1f uploads (%.1f mipmapped), %.1f copies (%.1f of them fills), %.2f ms in those), %.2f ms showing%s",
                   (double)(g_rt_draw_us - rd0) / 1000.0 / nl, (g_rt_switches - rs0) / nl, (g_rt_nodepth - rz0) / nl, (g_rt_nodepth_load - rl0) / nl, (g_rt_hoisted - rh0) / nl,
                   (g_rt_deflicker - rf0) / nl, (g_rt_noop - rn0) / nl, (g_rt_zclears - rzc0) / nl, (g_rt_prog_switches - rq0) / nl, (g_rt_qw1 - rw0) / nl, (g_rt_date2 - ra0) / nl, (g_rt_scull_out - rco0) / nl, (g_rt_scull_in - rci0) / nl,
                   (g_rt_tgtsamples - rt0) / nl, (g_rt_uploads - ru0) / nl, (g_rt_mips - rm0) / nl, (g_rt_copies - rc0) / nl, (g_rt_fills - rfl0) / nl,
                   (double)(g_rt_opx_us - rx0) / 1000.0 / nl, (double)(g_rt_present_us - rp0) / 1000.0 / nl, mem);
#ifdef PLATFORM_VITA
        {   /* (vitagl-iw.patch's GXM state cache: the calls left out and made, per list) */
            extern unsigned vgl_iw_gxm_calls[2];
            static unsigned gc0, gc1;
            unsigned a = vgl_iw_gxm_calls[0] - gc0, b = vgl_iw_gxm_calls[1] - gc1;
            if (nl > 0 && a + b)
                rt_log("render: GXM state calls per list: %.0f left out as changing nothing, %.0f made (%.0f%% left out)", a / nl, b / nl,
                       100.0 * a / (a + b));
            gc0 = vgl_iw_gxm_calls[0];
            gc1 = vgl_iw_gxm_calls[1];
        }
#endif
        if (nl > 0 && g_gs_nv_blocks != gnb0)
            rt_log("render: native draws per list %.1f, from %.1f native blocks; the game's flip left out %u times, made after all %u",
                   (g_rt_nat_draws - rnd0) / nl, (g_gs_nv_blocks - gnb0) / nl, g_flips_elided - fle0, g_flips_made - flm0);
        rnd0 = g_rt_nat_draws; gnb0 = g_gs_nv_blocks; fle0 = g_flips_elided; flm0 = g_flips_made;
        rd0 = g_rt_draw_us; rp0 = g_rt_present_us; rx0 = g_rt_opx_us;
        rs0 = g_rt_switches; rt0 = g_rt_tgtsamples; ru0 = g_rt_uploads; rc0 = g_rt_copies; rfl0 = g_rt_fills; rq0 = g_rt_prog_switches;
        rz0 = g_rt_nodepth; rf0 = g_rt_deflicker; rn0 = g_rt_noop; ra0 = g_rt_date2; rm0 = g_rt_mips; rh0 = g_rt_hoisted; rl0 = g_rt_nodepth_load; rci0 = g_rt_scull_in; rco0 = g_rt_scull_out; rw0 = g_rt_qw1; rzc0 = g_rt_zclears;
    }
    {   /* the disc image's reads (cdimage.c) */
        extern volatile uint32_t g_cd_reads, g_cd_sectors;
        extern volatile uint64_t g_cd_us, g_cd_max_us;
        static uint32_t cr0, cs0;
        static uint64_t cu0;
        if (g_cd_reads != cr0) {
            uint32_t nr = g_cd_reads - cr0;
            extern volatile uint32_t g_cd_async_reads;
            static uint32_t ca0;
            rt_log("disc reads: %u in the period (%.1f KB each, %.0f KB/s, %u of them by the disc thread), %.1f ms/s in them, the longest %.1f ms",
                   nr, (g_cd_sectors - cs0) * 2.0 / nr, (g_cd_sectors - cs0) * 2.0 / s, g_cd_async_reads - ca0, (double)(g_cd_us - cu0) / 1000.0 / s,
                   (double)g_cd_max_us / 1000.0);
            ca0 = g_cd_async_reads;
        }
        cr0 = g_cd_reads; cs0 = g_cd_sectors; cu0 = g_cd_us; g_cd_max_us = 0;
    }
    {   /* where the game's thread waited for the draw / GS threads */
        extern volatile uint64_t g_gs_wait_room_us, g_gs_wait_frames_us, g_gs_drain_us;
        extern volatile uint32_t g_gs_readbacks;
        static uint64_t wr0, wf0, dr1;
        static uint32_t rb1;
        extern uint64_t gGsReadPendUs, gGsReadUs;
        static uint64_t rp0, rr0;
        extern volatile uint32_t g_rb_fast_n;
        static uint32_t rf0;
        extern volatile uint64_t g_draw_wait_gs_us, g_gs_wait_render_us;
        static uint64_t dw0, gw0;
        extern volatile uint32_t g_dq_grows, g_dq_resizes;
        static uint32_t dg0, dz0;
        extern volatile uint32_t g_rb_slow_why[4];
        static uint32_t why0[4];
        rt_log("waits: %.1f ms/s for frames ahead, %.1f ms/s for queue room (the draw queue grown for a big entry %.1f/s, resized %.1f/s), %.1f readbacks/s (%.1f of them at once, %.1f as the last read; waited: %.1f out of a fight, %.1f setting unknown, %.1f pages with data; %.1f ms/s draining, %.1f writing uploads, %.1f reading) | draw thread waiting for the GS thread %.1f ms/s | GS thread waiting for the render thread %.1f ms/s",
               (double)(g_gs_wait_frames_us - wf0) / 1000.0 / s, (double)(g_gs_wait_room_us - wr0) / 1000.0 / s,
               (g_dq_grows - dg0) / s, (g_dq_resizes - dz0) / s,
               (g_gs_readbacks - rb1 + g_rb_fast_n - rf0) / s, (g_rb_fast_n - rf0) / s, (g_rb_slow_why[3] - why0[3]) / s,
               (g_rb_slow_why[0] - why0[0]) / s, (g_rb_slow_why[1] - why0[1]) / s, (g_rb_slow_why[2] - why0[2]) / s,
               (double)(g_gs_drain_us - dr1) / 1000.0 / s,
               (double)(gGsReadPendUs - rp0) / 1000.0 / s, (double)(gGsReadUs - rr0) / 1000.0 / s,
               (double)(g_draw_wait_gs_us - dw0) / 1000.0 / s, (double)(g_gs_wait_render_us - gw0) / 1000.0 / s);
        for (int k = 0; k < 4; k++) why0[k] = g_rb_slow_why[k];
        wf0 = g_gs_wait_frames_us; wr0 = g_gs_wait_room_us; dr1 = g_gs_drain_us; rb1 = g_gs_readbacks;
        rp0 = gGsReadPendUs; rr0 = gGsReadUs; rf0 = g_rb_fast_n;
        dg0 = g_dq_grows; dz0 = g_dq_resizes;
        dw0 = g_draw_wait_gs_us; gw0 = g_gs_wait_render_us;
    }
    {
        char vb[1000];   /* (rt_log takes up to 1 KB a line) */
        if (GsVu1_Report(vb, sizeof vb, s) > 0)
            rt_log("%s", vb);
    }
    {
        char cb[512];
        if (plat_cpu_report(cb, sizeof cb, now - t0) > 0)
            rt_log("%s", cb);
        if (plat_vsync_report(cb, sizeof cb, now - t0) > 0)
            rt_log("%s", cb);
        char tb[1200];
        if (kernel_threads_report(tb, sizeof tb) > 0)
            rt_log("%s", tb);
        if (ipu_report(tb, sizeof tb) > 0)
            rt_log("%s", tb);
        if (cri_report(tb, sizeof tb) > 0)
            rt_log("%s", tb);
        if (kernel_irq_report(tb, sizeof tb) > 0)
            rt_log("%s", tb);
        {
            extern volatile uint32_t g_csr_reads, g_csr_finish, g_csr_signal, g_drop_events, g_dmp_instr, g_dmp_scanned, g_ramw_waits, g_ramw_late;
            extern volatile uint64_t g_ramw_us;
            static uint32_t cr0, cf0, cs0, cd0, ce0, mi0, ms0, rw0;
            static uint64_t ru0;
            rt_log("gs csr: the game read it %.0f/s; FINISH %.0f/s (%.1f/s at the kick), SIGNAL %.0f/s (%.1f/s from transfers dropped); IMR %04x; "
                   "dropped transfers' VU1 program uploads %.0f instructions/s, %.0f/s sent; reads into main memory waiting for the draw thread %.1f/s, %.1f ms/s (%u given up)", (g_csr_reads - cr0) / s,
                   (g_csr_finish - cf0) / s, (g_finish_early_n - ce0) / s, (g_csr_signal - cs0) / s, (g_drop_events - cd0) / s, (unsigned)kernel_gs_imr(),
                   (g_dmp_scanned - ms0) / s, (g_dmp_instr - mi0) / s, (g_ramw_waits - rw0) / s, (double)(g_ramw_us - ru0) / 1000.0 / s, g_ramw_late);
            cr0 = g_csr_reads; cf0 = g_csr_finish; cs0 = g_csr_signal; cd0 = g_drop_events; ce0 = g_finish_early_n; mi0 = g_dmp_instr; ms0 = g_dmp_scanned;
            rw0 = g_ramw_waits; ru0 = g_ramw_us;
        }
        if (s_main_gp) {   /* the game's flip (its vertical blank handler, 0x142800): every reload + 1 blanks at most */
            uint32_t g = s_main_gp & (IW_RAM_SIZE - 1u);
            int32_t reload, count, mask;
            memcpy(&reload, g_ram + g - 0x761c, 4);
            memcpy(&count, g_ram + g - 0x7618, 4);
            memcpy(&mask, g_ram + g - 0x75f8, 4);
            extern volatile uint32_t g_evb_count;
            static uint32_t evb0;
            extern volatile uint32_t g_dec_catchups, g_dec_early, g_dec_ahead;
            static uint32_t dc0, de0, da0;
            rt_log("flip: at most every %d vertical blanks (count %d, field mask %d, missed %d, flips so far %u); early blanks %.1f/s, the decimation's catch-up blanks %.1f/s (%.1f/s of them early, for a drawn step; %.1f/s the game ahead of the clock)", reload + 1, count, mask,
                   (int)g_ram[g - 0x75e4], (unsigned)(*(uint32_t *)(g_ram + g - 0x75e0)), (g_evb_count - evb0) / s, (g_dec_catchups - dc0) / s, (g_dec_early - de0) / s,
                   (g_dec_ahead - da0) / s);
            evb0 = g_evb_count;
            dc0 = g_dec_catchups;
            de0 = g_dec_early;
            da0 = g_dec_ahead;
        }
        if (kernel_idle_report(tb, sizeof tb, now - t0) > 0)
            rt_log("%s", tb);
        if (kernel_waits_report(tb, sizeof tb, now - t0) > 9)
            rt_log("%s", tb);
    }
    de0 = gGsUploadsDeferred;
    ma0 = gGsUploadsMaterialized;
    ub0 = gGsUploadBytes;
    id0 = gGpuTexById;
    ha0 = gGpuTexHashed;
    us0 = gGsUploadsSkipped;
    uw0 = gGsUploadsWritten;
    dec0 = gGpuTexDecodes;
    hit0 = gGpuTexHits;
    memset(s_perf_n, 0, sizeof s_perf_n);
    t0 = now;
    vbl0 = g_frame_count;
    pic0 = g_perf_pictures;
    lists0 = g_perf_lists;
    r0 = g_perf_render_us;
    vu0 = g_perf_vu1_us;
    ku0 = g_perf_kick_us;
    sk0 = g_perf_skipped;
    qb0 = g_perf_queued_bytes;
    rb0 = g_dma_ref_bytes;
    ib0 = g_dma_inline_bytes;
    dr0 = g_perf_draws;
    st0 = g_perf_states;
    ve0 = g_perf_verts;
    g0 = g_perf_gs_us;
    vc0 = g_perf_vu1_calls;
    d0 = g_perf_draw_us;
}

/* ---- the early vertical blank (IW_EARLY_VBLANK, 1: on; IW_AB=evb: off every other period). The game flips (its
   vertical blank handler, 0x142800) at the first blank where its picture's DMA is done, and begins the next picture
   only then: a picture the draw thread finished just after a blank waited most of a refresh for the next one (r85e's
   timeline: the draw thread done ~51 ms into a picture, the next picture begun at 56-67 ms, 3.4-4 refreshes each).
   When a blank came while the game wanted to flip and its DMA was not done (the blank missed), the blank is given
   again as soon as the DMA is done, and the blanks go on a whole period from there: never more than the video rate,
   the game's pictures no longer rounded up to whole refreshes. Pictures on time are not touched. ---- */
static int s_evb = -1;
static int s_evb_missed;
static uint64_t s_last_vb;
volatile uint32_t g_evb_count;
static int evb_want_flip(void) {   /* the game has a picture to flip, and its flip interval has run out */
    if (!s_main_gp)
        return 0;
    uint32_t g = s_main_gp & (IW_RAM_SIZE - 1u);
    int32_t count;
    memcpy(&count, g_ram + g - 0x7618, 4);
    return g_ram[g - 0x75ec] != 0 && count <= 0;
}
static int evb_dma_idle(void) {    /* the game's DMA queues empty (what its handler checks before it flips) */
    uint32_t g = s_main_gp & (IW_RAM_SIZE - 1u);
    uint16_t a, b;
    int32_t c1, c2;
    memcpy(&a, g_ram + 0x4ac8c4, 2);
    memcpy(&b, g_ram + 0x4ac910, 2);
    memcpy(&c1, g_ram + g - 0x7520, 4);
    memcpy(&c2, g_ram + g - 0x751c, 4);
    return !a && !b && c1 < 0 && c2 < 0;
}
static int evb_on(void) {
    if (s_evb < 0) {
        const char *e = getenv("IW_EARLY_VBLANK");
        s_evb = e ? atoi(e) != 0 : 1;
        rt_log("EE: early vertical blanks %s", s_evb ? "on (a blank the game missed comes again once its DMA is done)" : "off (IW_EARLY_VBLANK=0)");
    }
    extern volatile uint32_t g_ab_mask;
    return s_evb && !(g_ab_mask & 2048u);
}

/* ---- the decimation's clock (tasks.c): in a fight, the game's steps against 60 a second. A step the game starts
   behind it leaves its draw tasks out, and the vertical blank that ends a step the game is behind for comes as soon
   as the game is ready to flip (the timer thread): the logic catches up. More than IW_DECIMATE_CAP (8) steps behind,
   the clock lets the rest go (the game slows down rather than drawing nothing). ---- */
extern int g_dec_active;
static uint64_t s_dec_t0;
static uint32_t s_dec_steps;
static int s_dec_was, s_dec_cap = -1;
static uint32_t s_dec_poll_us = 2000;   /* (IW_DEC_POLL_US: the timer's look again while the game waits for its flip) */
static int s_dec_wake = 1;              /* (build 247: the draw thread wakes the timer at the step's mark; IW_DEC_WAKE=0: not) */
extern volatile uint32_t g_dq_wake_mark;   /* (gs.c) */
extern volatile int g_dq_wake_on;
uint32_t tasks_dec_mark(void);             /* (tasks.c: the mark dec_draw_ready waits for the draw thread to pass) */
volatile uint32_t g_dec_catchups, g_dec_early, g_dec_ahead;
int kernel_dec_step_start(int active) {
    if (!active) {
        s_dec_was = 0;
        return 0;
    }
    const double period = IW_NTSC ? 16683.0 : 20000.0;
    uint64_t now = rt_now_us();
    if (s_dec_cap < 0) {
        const char *e = getenv("IW_DECIMATE_CAP");
        s_dec_cap = e ? atoi(e) : 8;
        e = getenv("IW_DEC_WAKE");
        s_dec_wake = e ? atoi(e) != 0 : 1;
        e = getenv("IW_DEC_POLL_US");
        s_dec_poll_us = e ? (uint32_t)atoi(e) : s_dec_wake ? 2000 : 200;
        if (s_dec_poll_us < 50) s_dec_poll_us = 50;
    }
    if (!s_dec_was) {
        s_dec_t0 = now;
        s_dec_steps = 0;
        s_dec_was = 1;
    }
    int behind = (int)((double)(now - s_dec_t0) / period) - (int)s_dec_steps;
    if (behind > s_dec_cap) {   /* (too far behind: let it go) */
        s_dec_t0 = now - (uint64_t)((double)s_dec_steps * period);
        behind = 0;
    }
    s_dec_steps++;
    return behind;
}
/* the step just begun: when it was due on the decimation's clock (gs_gles.c's pace), 0 outside it */
uint64_t kernel_dec_nominal_us(void) {
    const double period = IW_NTSC ? 16683.0 : 20000.0;
    if (!s_dec_was || !s_dec_steps)
        return 0;
    return s_dec_t0 + (uint64_t)((double)(s_dec_steps - 1) * period);
}
static int s_dec_why;   /* (dec_flip_due's: 0 the step late, 1 early for a step to be drawn, 2 the game ahead) */
extern int dec_draw_ready(void);
static int dec_flip_due(uint64_t now) {   /* the step just done is late: its blank now */
    const double period = IW_NTSC ? 16683.0 : 20000.0;
    if (!s_dec_was || !g_dec_active)
        return 0;
    uint64_t due = s_dec_t0 + (uint64_t)((double)s_dec_steps * period);
    if (now < due) {
        /* (on time: early by up to a step when the next step can be drawn at once, IW_DEC_EARLY=0: not) */
        static int early = -1, ahead = -1;
        if (early < 0) early = getenv("IW_DEC_EARLY") ? atoi(getenv("IW_DEC_EARLY")) : 1;
        /* (and the game ahead of the clock by up to IW_DEC_AHEAD steps whatever the draw thread's state: the time
           the game's thread would idle till the clock caught up, spent on its next steps instead; a step it is
           ahead for is drawn as soon as the draw thread is ready, the time banked paying for it. Its pictures go
           on the screen at their steps' times all the same (the pace). IW_AB=dahead: not every other period) */
        if (ahead < 0) ahead = getenv("IW_DEC_AHEAD") ? atoi(getenv("IW_DEC_AHEAD")) : 2;
        extern volatile uint32_t g_ab_mask;
        int ah = (g_ab_mask & (1u << 27)) ? 0 : ahead;
        if (ah > 0 && now + (uint64_t)((double)ah * period) >= due)
            s_dec_why = 2;
        else if (!early || (g_ab_mask & 16384u) || now + (uint64_t)period < due ||
            !dec_draw_ready())   /* (IW_AB=dearly: not every other period) */
            return 0;
        else
            s_dec_why = 1;
    } else
        s_dec_why = 0;
    /* (and the game's main thread waiting for the flip: 0x142710 sets gp-0x75e8, the handler flips only then) */
    uint32_t g = s_main_gp & (IW_RAM_SIZE - 1u);
    return g && g_ram[g - 0x75e8] != 0;
}

/* the timer thread: VBLANK start / end at the video rate (59.94 Hz NTSC, 50 Hz PAL), alarms; runs handlers when the EE is idle */
static void timer_thread(void *arg) {
    (void)arg;
    const uint64_t period = IW_NTSC ? 16683 : 20000;
    uint64_t next = rt_now_us() + period;
    int phase = 0;
    for (;;) {
        uint64_t now = rt_now_us();
        /* (and no DMA end interrupt raised and not yet delivered: deliver_locked runs the INTC handlers before the
           DMAC ones, so the blank's handler saw the scratchpad transfers' ends (ch8 / ch9) not handled yet, did not
           flip, and the game slept a whole refresh: r130a's traces, one undrawn step in ~14, 13-16 ms idle each) */
        if (g_tr_on && phase == 0 && g_dec_active && s_main_gp && g_ram[(s_main_gp & (IW_RAM_SIZE - 1u)) - 0x75e8] != 0) {
            /* (the timeline: what holds the catch-up blank back while the game waits for its flip, when that changes:
               C mask, 1 the last blank too near, 2 the next one too near, 4 a DMA end not delivered, 8 not due,
               16 no picture to flip, 32 the game's DMA not done) */
            static uint8_t last = 0xFF;
            uint8_t mk = (uint8_t)((now - s_last_vb < 1200 ? 1 : 0) | (next <= now + 600 ? 2 : 0) | (s_dmac_bits || s_current == 1 ? 4 : 0) |
                                   (!dec_flip_due(now) ? 8 : 0) | (!evb_want_flip() ? 16 : 0) | (!evb_dma_idle() ? 32 : 0));
            if (mk != last) { tr_ev('C', mk, 0); last = mk; }
        }
        extern volatile uint32_t g_ab_mask;
        /* (and the game's main thread not running: it sets its flip flag (gp-0x75e8) before the end of its frame's code, which then
           kicks its last scratchpad transfers; a blank given meanwhile was taken at the next safe point with those
           transfers' end handlers not run yet (INTC first), and the game did not flip: r136a's traces) */
        int dmac_wait = (s_dmac_bits || s_current == 1) && !(g_ab_mask & (1u << 29));   /* (IW_AB=vbdmac: not every other period) */
        /* (the dark start, fast: tasks.c g_start_fast, the game waiting for its flip: its blank now) */
        extern volatile int g_start_fast;
        int fast_wait = g_start_fast && s_main_gp && g_ram[(s_main_gp & (IW_RAM_SIZE - 1u)) - 0x75e8] != 0;
        if (phase == 0 && fast_wait && now - s_last_vb >= 1000 && next > now + 600 && !dmac_wait && evb_dma_idle()) {
            s_evb_missed = 0;
            s_last_vb = now;
            kernel_vblank(1);
            next = now + 400;
            phase = 1;
        } else if (phase == 0 && g_dec_active && now - s_last_vb >= 1200 && next > now + 600 && !dmac_wait && dec_flip_due(now) &&
            evb_want_flip() && evb_dma_idle()) {
            /* (decimation: a late step's blank as soon as the game is ready; its end soon after) */
            s_evb_missed = 0;
            s_last_vb = now;
            g_dec_catchups++;
            if (s_dec_why == 1) g_dec_early++;
            else if (s_dec_why == 2) g_dec_ahead++;
            kernel_vblank(1);
            next = now + 400;
            phase = 1;
        } else if (phase == 0 && s_evb_missed && now - s_last_vb >= 2000 && next > now + 1500 && !s_dmac_bits && s_current != 1 && evb_on() &&
            evb_want_flip() && evb_dma_idle()) {
            /* (the missed blank again, now; the next one a whole period on) */
            s_evb_missed = 0;
            s_last_vb = now;
            g_evb_count++;
            kernel_vblank(1);
            next = now + 1400;
            phase = 1;
        } else if (now < next) {
            /* until the next blank, or until an interrupt comes while the EE is idle (kernel_raise_*: the DMA
               ends the draw thread signals must reach a waiting game at once, not at the next tick) */
            uint64_t d = next - now, cap = 2000;
            extern volatile uint32_t g_ab_mask;
            if (phase == 0 && g_dec_active && s_dec_was && s_main_gp && !(g_ab_mask & 262144u) &&   /* (IW_AB=dpoll) */
                g_ram[(s_main_gp & (IW_RAM_SIZE - 1u)) - 0x75e8] != 0) {
                /* (decimation, the game waiting for its flip: looked at again soon, not at the next tick 2 ms on: the
                   catch-up blank's conditions (its DMA done, the 1.2 ms since the last blank) come true without an
                   interrupt to wake this thread; host r99: 2.1 ms of each undrawn step was this wait)
                   (build 247: r245c, polled every 1000 us instead of 200: a fight's pictures 37.3 a second against 32.4,
                   the timer 3% of core 0 against 6% (and in r242d's samples a third of the core in the kernel for it).
                   What it waited for without a wake was the draw thread passing the step's mark (dec_draw_ready): the
                   draw thread now wakes it there (gs.c g_dq_wake_mark), the game's own flags and DMA ends already did
                   (the game going idle, kernel_raise_*); so the poll is 2000 us, IW_DEC_POLL_US) */
                uint64_t gap = s_last_vb + 1200;
                cap = gap > now ? gap - now + 10 : s_dec_poll_us;
                if (cap > 2000) cap = 2000;
                if (s_dec_wake) {
                    __atomic_store_n(&g_dq_wake_mark, tasks_dec_mark(), __ATOMIC_RELEASE);
                    __atomic_store_n(&g_dq_wake_on, 1, __ATOMIC_RELEASE);
                }
            } else if (phase == 0 && g_start_fast)
                cap = 250;   /* (the dark start, fast: the game's wait for its flip seen soon) */
            plat_mutex_lock(K);
            if (s_current || !iw_pending)
                plat_cond_timedwait_us(s_idle_cond, K, (uint32_t)(d > cap ? cap : d));
            plat_mutex_unlock(K);
        } else {
            if (phase == 0) {
                /* (a blank the game will miss: it wants to flip and its DMA is not done) */
                s_evb_missed = evb_on() && evb_want_flip() && !evb_dma_idle();
                s_last_vb = now;
                kernel_vblank(1);
                next += 1400;     /* vertical blank lasts ~1.4 ms */
                phase = 1;
            } else {
                kernel_vblank(0);
                next += period - 1400;
                /* in step with the display's own blanks when it has them (the Vita): the game's frames then come
                   once per refresh instead of drifting against it (two in one refresh make the second wait). A
                   phase-locked loop: the blank moves at most 1 ms a frame towards the display's nearest one, so the
                   rate stays the video rate whatever the display's timestamps look like */
                extern volatile uint64_t g_plat_vblank_us;
                uint64_t lr = g_plat_vblank_us, pt = plat_time_us();
                if (lr && pt - lr < 100000) {
                    int64_t free_abs = (int64_t)(next + s_start_us);
                    int64_t k = (free_abs - (int64_t)lr + (int64_t)period / 2) / (int64_t)period;
                    int64_t e = (int64_t)lr + k * (int64_t)period - free_abs;   /* -period/2 .. period/2 */
                    if (e > 1000) e = 1000;
                    if (e < -1000) e = -1000;
                    next = (uint64_t)((int64_t)next + e);
                }
                phase = 0;
            }
            if (rt_now_us() > next + 100000)
                next = rt_now_us() + 1000;   /* we were stopped (debugger): do not catch up */
        }
        perf_sample();
        plat_mutex_lock(K);
        if (alarm_due())
            iw_pending = 1;
        if (!s_current && iw_pending) {
            deliver_locked();
            if (!s_current)
                reschedule(0);
        }
        plat_mutex_unlock(K);
    }
}

/* ------------------------------------------------------------------------------------------------ threads */

static void exit_current_locked(void);

static void thread_host(void *p) {
    int id = (int)(intptr_t)p;
    GThread *t = &s_threads[id];
    plat_mutex_lock(K);
    setjmp(t->jb);   /* K is held here, also after a longjmp */
    for (;;) {
        while (s_current != id)
            plat_cond_wait(t->cond, K);
        t->restart = 0;
        CPU *c = &t->cpu;
        memset(c->r, 0, sizeof c->r);
        c->r[28].w[0] = t->gp;
        c->r[29].w[0] = (t->stack + t->stack_size - 0x40) & ~15u;
        c->thread = (uint32_t)id;
#ifdef IW_FN_STACK
        c->fnsp = 0;
#endif
        c->vf[0].f[3] = 1.0f;
        plat_mutex_unlock(K);
        g_ee_where = EEW_GUEST;
        uint32_t a = t->arg;
        LOGV("thread %d starts at %08x (%s) arg %08x prio %d", id, t->entry, guest_fn_name(t->entry), a, t->prio);
        guest_call(c, t->entry, 1, &a);
        plat_mutex_lock(K);
        LOGV("thread %d returned", id);
        exit_current_locked();
    }
}

static void exit_current_locked(void) {
    int id = cur_id();
    if (id == 1)
        rt_fatal("the main thread exited");
    s_threads[id].status = TS_DORMANT;
    s_threads[id].restart = 1;
    reschedule(id);   /* comes back (by longjmp) when started again */
}

static int thread_alloc(void) {
    for (int i = 2; i < MAX_THREADS; i++)
        if (s_threads[i].status == TS_FREE) {
            if (i + 1 > s_thread_hi)
                s_thread_hi = i + 1;
            return i;
        }
    return -1;
}

/* ------------------------------------------------------------------------------------------------ system calls */

static uint32_t a0(CPU *c) { return c->r[4].w[0]; }
static uint32_t a1(CPU *c) { return c->r[5].w[0]; }
static uint32_t a2(CPU *c) { return c->r[6].w[0]; }
static uint32_t a3(CPU *c) { return c->r[7].w[0]; }
static uint32_t t0(CPU *c) { return c->r[8].w[0]; }

static int add_handler(int kind, int cause, uint32_t func, int next, uint32_t arg) {
    (void)next;
    for (int i = 1; i < MAX_HANDLERS; i++) {
        if (!s_handlers[i].used) {
            s_handlers[i] = (Handler){1, kind, cause, func, arg, s_main_gp, 1};
            if (i + 1 > s_nhandlers) s_nhandlers = i + 1;
            return i;
        }
    }
    return -1;
}

static void thread_status_to_guest(int id, uint32_t addr) {
    GThread *t = &s_threads[id];
    uint8_t *p = gptr(addr);
    if (!p)
        return;
    static const uint32_t st[] = {0, 0x10, 0x02, 0x01, 0x04, 0x08, 0x0c};
    uint32_t w[12] = {st[t->status], t->entry, t->stack, t->stack_size, t->gp, (uint32_t)t->init_prio,
                      (uint32_t)t->prio, t->attr, t->option, (uint32_t)t->wait_type, (uint32_t)t->wait_id,
                      (uint32_t)t->wakeup_count};
    memcpy(p, w, sizeof w);
}

static void osd_config(uint32_t addr) {
    /* screen 4:3, language English, time zone 0 (GMT) */
    uint32_t v = (0u << 0) | (0u << 1) | (1u << 4) | (0u << 21);
    g_w32(addr, v);
}

/* ---- CRI ADXM's lock and unlock (0x157c90 / 0x157d18, config/hle.txt), here: the same steps on the threads, under
   one hold of the kernel's lock instead of seven system calls a pair (GetThreadId, ChangeThreadPriority,
   ReferThreadStatus and Resume / SuspendThread, each through its stub): ~2500 pairs a second in a fight, the system
   calls 12% of the game's thread (r132a). The lock: the count at 0x424910 first taken, the caller's priority
   raised to *(0x4248e0) (the old one at 0x42c200, its id at 0x42c204) and the thread at *(0x424968) resumed if
   suspended (the scheduler looking after each, as the system calls do); the count up. The unlock: the count
   down; at 0 that thread suspended unless it is already, the priority given back; the count not below 0. ---- */
static inline uint32_t km32(const uint8_t *m, uint32_t a) { uint32_t v; memcpy(&v, m + a, 4); return v; }
static inline void kw32(uint8_t *m, uint32_t a, uint32_t v) { memcpy(m + a, &v, 4); }
volatile uint32_t g_adxm_locks;
void F_00157c90(CPU *restrict c, uint8_t *restrict m);
void F_00157d18(CPU *restrict c, uint8_t *restrict m);
void hle_adxm_lock(CPU *restrict c, uint8_t *restrict m) {
    extern volatile uint32_t g_ab_mask;
    if (g_ab_mask & (1u << 30)) {   /* (IW_AB=adxm: the recompiled guest code every other period) */
        F_00157c90(c, m);
        return;
    }
    IW_FN_ENTER(c, 0x157c90u);
    g_adxm_locks++;
    if (km32(m, 0x424910) == 0) {
        plat_mutex_lock(K);
        int self = cur_id();
        if (self > 0 && self < MAX_THREADS) {
            kw32(m, 0x42c200, (uint32_t)s_threads[self].prio);   /* (ChangeThreadPriority's answer: the old one) */
            kw32(m, 0x42c204, (uint32_t)self);
            s_threads[self].prio = (int)km32(m, 0x4248e0);
            reschedule(self);   /* (as ChangeThreadPriority does) */
        }
        int x = (int)km32(m, 0x424968);
        if (x > 0 && x < MAX_THREADS && s_threads[x].status != TS_FREE &&
            (s_threads[x].status == TS_SUSPEND || s_threads[x].status == TS_WAITSUSPEND)) {
            GThread *t = &s_threads[x];   /* (ResumeThread) */
            if (t->suspend_count > 0 && --t->suspend_count == 0) {
                if (t->status == TS_SUSPEND) {
                    make_ready(x);
                    iw_pending = 1;
                } else if (t->status == TS_WAITSUSPEND)
                    t->status = TS_WAIT;
            }
        }
        reschedule(cur_id());
        plat_mutex_unlock(K);
    }
    uint32_t n = km32(m, 0x424910) + 1;
    kw32(m, 0x424910, n);
    c->r[2].w[0] = n;
    c->r[2].w[1] = (uint32_t)((int32_t)n >> 31);
    IW_FN_LEAVE(c);
}
void hle_adxm_unlock(CPU *restrict c, uint8_t *restrict m) {
    extern volatile uint32_t g_ab_mask;
    if (g_ab_mask & (1u << 30)) {
        F_00157d18(c, m);
        return;
    }
    IW_FN_ENTER(c, 0x157d18u);
    uint32_t n = km32(m, 0x424910) - 1;
    kw32(m, 0x424910, n);
    if (n == 0) {
        plat_mutex_lock(K);
        int x = (int)km32(m, 0x424968);
        if (x > 0 && x < MAX_THREADS && s_threads[x].status != TS_FREE && x != cur_id() &&
            s_threads[x].status != TS_SUSPEND && s_threads[x].status != TS_WAITSUSPEND) {
            GThread *t = &s_threads[x];   /* (SuspendThread) */
            if (t->status == TS_READY)
                t->status = TS_SUSPEND;
            else if (t->status == TS_WAIT)
                t->status = TS_WAITSUSPEND;
            t->suspend_count++;
        }
        int self = cur_id();
        if (self > 0 && self < MAX_THREADS)
            s_threads[self].prio = (int)km32(m, 0x42c200);
        reschedule(self);
        plat_mutex_unlock(K);
    }
    uint32_t v = km32(m, 0x424910);
    if ((int32_t)v < 0)
        kw32(m, 0x424910, 0);
    c->r[2].w[0] = v;
    c->r[2].w[1] = (uint32_t)((int32_t)v >> 31);
    IW_FN_LEAVE(c);
}

volatile uint32_t g_syscalls[128];   /* (the perf report: the game's system calls by number) */
static void iw_syscall_body(CPU *c, uint8_t *m, uint32_t pc);
static volatile uint8_t s_cur_sys;   /* (the sampler: the system call being run) */
void iw_syscall(CPU *c, uint8_t *m, uint32_t pc) {
    EEW_PUSH(EEW_SYSCALL);
    uint8_t was = s_cur_sys;
    int32_t n = (int32_t)c->r[3].w[0];
    s_cur_sys = (uint8_t)((n < 0 ? -n : n) & 127);
    iw_syscall_body(c, m, pc);
    s_cur_sys = was;
    EEW_POP();
}
static void iw_syscall_body(CPU *c, uint8_t *m, uint32_t pc) {
    (void)m;
    int32_t n = (int32_t)c->r[3].w[0];
    int num = n < 0 ? -n : n;
    g_syscalls[num & 127]++;
    uint32_t ret = 0;
    plat_mutex_lock(K);
    switch (num) {
    case 0x02: /* SetGsCrt */
        gs_set_crt((int)a0(c), (int)a1(c), (int)a2(c));
        break;
    case 0x04: /* Exit */
        rt_log("Exit(%d) from %08x", (int)a0(c), pc);
        plat_mutex_unlock(K);
        rt_fatal("the game called Exit");
    case 0x10: /* AddIntcHandler */
        ret = (uint32_t)add_handler(0, (int)a0(c), a1(c), (int)a2(c), a3(c));
        LOGV("AddIntcHandler(%d, %08x %s) -> %d", (int)a0(c), a1(c), guest_fn_name(a1(c)), (int)ret);
        break;
    case 0x11: /* RemoveIntcHandler */
    case 0x13: /* RemoveDmacHandler */
        if (a1(c) < MAX_HANDLERS)
            s_handlers[a1(c)].used = 0;
        break;
    case 0x12: /* AddDmacHandler */
        ret = (uint32_t)add_handler(1, (int)a0(c), a1(c), (int)a2(c), a3(c));
        LOGV("AddDmacHandler(%d, %08x %s) -> %d", (int)a0(c), a1(c), guest_fn_name(a1(c)), (int)ret);
        break;
    case 0x14: case 0x1a: /* EnableIntc */
        g_intc_mask |= 1u << (a0(c) & 15);
        ret = 1;
        break;
    case 0x15: case 0x1b: /* DisableIntc */
        g_intc_mask &= ~(1u << (a0(c) & 15));
        ret = 1;
        break;
    case 0x16: case 0x1c: /* EnableDmac */
    case 0x17: case 0x1d: /* DisableDmac */
        ret = 1;
        break;
    case 0x18: case 0x1e: { /* SetAlarm(time in hsyncs, handler, arg) */
        ret = (uint32_t)-1;
        for (int i = 0; i < MAX_ALARMS; i++) {
            if (!s_alarms[i].used) {
                s_alarms[i] = (Alarm){1, rt_now_us() + (uint64_t)(a0(c) & 0xFFFF) * 64u, a1(c), a2(c), a0(c)};
                s_alarm_any = 1;
                ret = (uint32_t)i;
                break;
            }
        }
        break;
    }
    case 0x19: case 0x1f: /* ReleaseAlarm */
        if (a0(c) < MAX_ALARMS)
            s_alarms[a0(c)].used = 0;
        break;
    case 0x20: { /* CreateThread(ee_thread_t *) */
        uint32_t p = a0(c);
        int id = thread_alloc();
        if (id < 0) {
            ret = (uint32_t)-1;
            break;
        }
        GThread *t = &s_threads[id];
        t->status = TS_DORMANT;
        t->entry = g_r32(p + 4);
        t->stack = g_r32(p + 8);
        t->stack_size = g_r32(p + 12);
        t->gp = g_r32(p + 16);
        t->init_prio = t->prio = (int)g_r32(p + 20);
        t->attr = g_r32(p + 28);
        t->option = g_r32(p + 32);
        t->wakeup_count = 0;
        t->status_addr = p;
        if (!t->cond)
            t->cond = plat_cond_create();
        if (!t->host) {
            char name[32];
            snprintf(name, sizeof name, "ee%d", id);
            t->host = plat_thread_create(name, thread_host, (void *)(intptr_t)id, 256, 0);
        }
        LOGV("CreateThread -> %d entry %08x (%s) stack %08x+%x prio %d", id, t->entry, guest_fn_name(t->entry),
             t->stack, t->stack_size, t->prio);
        if (t->stack < 0x1000u || t->stack + t->stack_size > IW_RAM_SIZE)   /* (build 226: IW_SP_RAW takes every stack in main memory) */
            rt_log("CreateThread %d: its stack %08x+%x is not in main memory%s", id, t->stack, t->stack_size,
#ifdef IW_SP_RAW
                   ": this build (IW_SP_RAW) reads and writes it unchecked, wrongly"
#else
                   ""
#endif
                   );
        ret = (uint32_t)id;
        break;
    }
    case 0x21: /* DeleteThread */
        if (a0(c) < MAX_THREADS && s_threads[a0(c)].status == TS_DORMANT) {
            s_threads[a0(c)].status = TS_FREE;   /* the host thread stays (reused) */
            ret = a0(c);
        } else
            ret = (uint32_t)-1;
        break;
    case 0x22: { /* StartThread(id, arg) */
        int id = (int)a0(c);
        if (id <= 0 || id >= MAX_THREADS || s_threads[id].status != TS_DORMANT) {
            ret = (uint32_t)-1;
            break;
        }
        GThread *t = &s_threads[id];
        t->arg = a1(c);
        t->prio = t->init_prio;
        t->run_gen++;
        make_ready(id);
        ret = (uint32_t)id;
        set_ret(c, ret);
        reschedule(cur_id());
        plat_mutex_unlock(K);
        return;
    }
    case 0x23: /* ExitThread */
    case 0x24: /* ExitDeleteThread */
        set_ret(c, 0);
        exit_current_locked();   /* does not come back */
        plat_mutex_unlock(K);
        rt_fatal("ExitThread returned");
    case 0x25: case 0x26: { /* TerminateThread */
        int id = (int)a0(c);
        if (id > 0 && id < MAX_THREADS && id != cur_id()) {
            if ((s_threads[id].status == TS_WAIT || s_threads[id].status == TS_WAITSUSPEND) && s_threads[id].wait_type == WT_SEMA)
                s_semas[s_threads[id].wait_id].waiting--;
            s_threads[id].status = TS_DORMANT;
            s_threads[id].restart = 1;
            ret = (uint32_t)id;
        } else
            ret = (uint32_t)-1;
        break;
    }
    case 0x27: s_dispatch_disabled = 1; break;
    case 0x28: s_dispatch_disabled = 0; break;
    case 0x29: case 0x2a: { /* ChangeThreadPriority(id, prio) */
        int id = (int)a0(c);
        if (id == 0)
            id = cur_id();
        if (id <= 0 || id >= MAX_THREADS) {
            ret = (uint32_t)-1;
            break;
        }
        ret = (uint32_t)s_threads[id].prio;
        s_threads[id].prio = (int)a1(c);
        if (num == 0x29) {
            set_ret(c, ret);
            reschedule(cur_id());
            plat_mutex_unlock(K);
            return;
        }
        break;
    }
    case 0x2b: case 0x2c: { /* RotateThreadReadyQueue(prio) */
        int prio = (int)a0(c);
        int self = cur_id();
        ret = (uint32_t)prio;
        if (num == 0x2b && self && s_threads[self].prio == prio && !s_in_irq) {
            make_ready(self);             /* to the back of its queue */
            int next = pick_next();
            if (next != self) {
                s_current = next;
                s_threads[next].status = TS_RUN;
                plat_cond_signal(s_threads[next].cond);
                while (s_current != self)
                    plat_cond_wait(s_threads[self].cond, K);
            } else
                s_threads[self].status = TS_RUN;
        } else {
            for (int i = 1; i < MAX_THREADS; i++)
                if (s_threads[i].status == TS_READY && s_threads[i].prio == prio) {
                    s_threads[i].ready_seq = ++s_seq;
                    break;
                }
        }
        break;
    }
    case 0x2d: case 0x2e: { /* ReleaseWaitThread */
        int id = (int)a0(c);
        if (id > 0 && id < MAX_THREADS && (s_threads[id].status == TS_WAIT || s_threads[id].status == TS_WAITSUSPEND)) {
            if (s_threads[id].wait_type == WT_SEMA)
                s_semas[s_threads[id].wait_id].waiting--;
            s_threads[id].wait_result = -418;
            s_threads[id].wait_type = WT_NONE;
            ret = (uint32_t)id;
            if (s_threads[id].status == TS_WAITSUSPEND)
                s_threads[id].status = TS_SUSPEND;
            else
                make_ready(id);
            if (num == 0x2d) {
                reschedule(cur_id());
            } else
                iw_pending = 1;
        }
        break;
    }
    case 0x2f: /* GetThreadId */
        ret = (uint32_t)cur_id();
        break;
    case 0x30: case 0x31: { /* ReferThreadStatus(id, info) */
        int id = (int)a0(c);
        if (id == 0)
            id = cur_id();
        if (id <= 0 || id >= MAX_THREADS || s_threads[id].status == TS_FREE) {
            ret = (uint32_t)-1;
            break;
        }
        if (a1(c))
            thread_status_to_guest(id, a1(c));
        static const uint32_t st[] = {0, 0x10, 0x02, 0x01, 0x04, 0x08, 0x0c};
        ret = st[s_threads[id].status];
        break;
    }
    case 0x32: { /* SleepThread */
        int self = cur_id();
        GThread *t = &s_threads[self];
        if (t->wakeup_count > 0) {
            t->wakeup_count--;
            ret = 0;
            break;
        }
        t->status = TS_WAIT;
        t->wait_type = WT_SLEEP;
        t->wait_result = 0;
        block_current();
        ret = 0;
        break;
    }
    case 0x33: case 0x34: { /* WakeupThread(id) */
        int id = (int)a0(c);
        if (id <= 0 || id >= MAX_THREADS) {
            ret = (uint32_t)-1;
            break;
        }
        GThread *t = &s_threads[id];
        if (t->status == TS_WAITSUSPEND && t->wait_type == WT_SLEEP) {
            /* asleep and suspended: the sleep ends, the suspension stays (ResumeThread makes it ready) */
            t->wait_type = WT_NONE;
            t->status = TS_SUSPEND;
        } else if (t->status == TS_WAIT && t->wait_type == WT_SLEEP) {
            t->wait_type = WT_NONE;
            make_ready(id);
            if (num == 0x33) {
                set_ret(c, (uint32_t)id);
                reschedule(cur_id());
                plat_mutex_unlock(K);
                return;
            }
            iw_pending = 1;
        } else
            t->wakeup_count++;
        ret = (uint32_t)id;
        break;
    }
    case 0x35: case 0x36: { /* CancelWakeupThread */
        int id = (int)a0(c);
        if (id == 0)
            id = cur_id();
        if (id > 0 && id < MAX_THREADS) {
            ret = (uint32_t)s_threads[id].wakeup_count;
            s_threads[id].wakeup_count = 0;
        }
        break;
    }
    case 0x37: case 0x38: { /* SuspendThread */
        int id = (int)a0(c);
        if (id > 0 && id < MAX_THREADS && id != cur_id()) {
            GThread *t = &s_threads[id];
            if (t->status == TS_READY)
                t->status = TS_SUSPEND;
            else if (t->status == TS_WAIT)
                t->status = TS_WAITSUSPEND;
            t->suspend_count++;
            ret = (uint32_t)id;
        } else
            ret = (uint32_t)-1;
        break;
    }
    case 0x39: case 0x3a: { /* ResumeThread */
        int id = (int)a0(c);
        if (id > 0 && id < MAX_THREADS) {
            GThread *t = &s_threads[id];
            if (t->suspend_count > 0 && --t->suspend_count == 0) {
                if (t->status == TS_SUSPEND) {
                    make_ready(id);
                    iw_pending = 1;
                } else if (t->status == TS_WAITSUSPEND)
                    t->status = TS_WAIT;
            }
            ret = (uint32_t)id;
            if (num == 0x39) {
                set_ret(c, ret);
                reschedule(cur_id());
                plat_mutex_unlock(K);
                return;
            }
        } else
            ret = (uint32_t)-1;
        break;
    }
    case 0x3c: { /* SetupThread(gp, stack, stack_size, args, root) -> sp */
        uint32_t stack = a1(c), size = a2(c);
        if (stack == 0xFFFFFFFFu)
            stack = IW_RAM_SIZE - size;
        s_main_gp = a0(c);
        GThread *t = &s_threads[1];
        t->stack = stack;
        t->stack_size = size;
        t->gp = a0(c);
        ret = stack + size - 0x2A0;
        /* the interrupt stack sits just below the main stack */
        s_irq_stack_top = stack - 0x40;
        rt_log("SetupThread: gp %08x stack %08x size %x args %08x -> sp %08x", a0(c), stack, size, a3(c), ret);
        /* argc / argv for main(): one argument, the executable's name */
        if (a3(c)) {
            uint32_t args = a3(c);
            g_w32(args, 1);                 /* argc */
            g_w32(args + 4, args + 16);     /* argv[0] */
            g_w32(args + 8, 0);
            snprintf((char *)gptr(args + 16), 32, "cdrom0:\\%s;1", IW_BOOT_ELF);
        }
        break;
    }
    case 0x3d: /* SetupHeap(start, size) */
        s_heap_start = a0(c);
        s_heap_end = (int32_t)a1(c) < 0 ? s_threads[1].stack - IRQ_STACK_SIZE : a0(c) + a1(c);
        ret = s_heap_end;
        rt_log("SetupHeap %08x-%08x", s_heap_start, s_heap_end);
        break;
    case 0x3e: /* EndOfHeap */
        ret = s_heap_end;
        break;
    case 0x40: { /* CreateSema(ee_sema_t *) */
        uint32_t p = a0(c);
        ret = (uint32_t)-1;
        for (int i = 1; i < MAX_SEMAS; i++) {
            if (!s_semas[i].used) {
                GSema *s = &s_semas[i];
                memset(s, 0, sizeof *s);
                s->used = 1;
                s->max_count = (int)g_r32(p + 4);
                s->init_count = (int)g_r32(p + 8);
                s->count = s->init_count;
                s->attr = (int)g_r32(p + 16);
                s->option = (int)g_r32(p + 20);
                ret = (uint32_t)i;
                break;
            }
        }
        LOGVV("CreateSema(init %d max %d) -> %d", (int)g_r32(p + 8), (int)g_r32(p + 4), (int)ret);
        break;
    }
    case 0x41: { /* DeleteSema */
        int id = (int)a0(c);
        if (id > 0 && id < MAX_SEMAS && s_semas[id].used) {
            for (int i = 1; i < MAX_THREADS; i++)
                if (s_threads[i].status == TS_WAIT && s_threads[i].wait_type == WT_SEMA && s_threads[i].wait_id == id) {
                    s_threads[i].wait_result = -1;
                    make_ready(i);
                }
            s_semas[id].used = 0;
            ret = (uint32_t)id;
        } else
            ret = (uint32_t)-1;
        break;
    }
    case 0x42: case 0x43: { /* SignalSema */
        int id = (int)a0(c);
        if (id <= 0 || id >= MAX_SEMAS || !s_semas[id].used) {
            ret = (uint32_t)-1;
            break;
        }
        GSema *s = &s_semas[id];
        ret = (uint32_t)id;
        if (s->waiting > 0) {
            /* wake the first waiter (by priority, then by order) */
            int best = 0;
            for (int i = 1; i < MAX_THREADS; i++) {
                GThread *t = &s_threads[i];
                if ((t->status == TS_WAIT || t->status == TS_WAITSUSPEND) && t->wait_type == WT_SEMA && t->wait_id == id)
                    if (!best || t->prio < s_threads[best].prio)
                        best = i;
            }
            if (best) {
                s->waiting--;
                s_threads[best].wait_type = WT_NONE;
                s_threads[best].wait_result = id;
                if (s_threads[best].status == TS_WAITSUSPEND)
                    s_threads[best].status = TS_SUSPEND;
                else
                    make_ready(best);
                if (num == 0x42) {
                    set_ret(c, ret);
                    reschedule(cur_id());
                    plat_mutex_unlock(K);
                    return;
                }
                iw_pending = 1;   /* a reschedule after the handler */
                break;
            }
        }
        if (s->count < s->max_count || s->max_count <= 0)
            s->count++;
        break;
    }
    case 0x44: { /* WaitSema */
        int id = (int)a0(c);
        if (id <= 0 || id >= MAX_SEMAS || !s_semas[id].used) {
            ret = (uint32_t)-1;
            break;
        }
        GSema *s = &s_semas[id];
        if (s->count > 0) {
            s->count--;
            ret = (uint32_t)id;
            break;
        }
        int self = cur_id();
        if (!self) {
            rt_log("WaitSema(%d) outside a thread", id);
            ret = (uint32_t)-1;
            break;
        }
        GThread *t = &s_threads[self];
        t->status = TS_WAIT;
        t->wait_type = WT_SEMA;
        t->wait_id = id;
        s->waiting++;
        ret = (uint32_t)block_current();
        break;
    }
    case 0x45: case 0x46: { /* PollSema */
        int id = (int)a0(c);
        if (id > 0 && id < MAX_SEMAS && s_semas[id].used && s_semas[id].count > 0) {
            s_semas[id].count--;
            ret = (uint32_t)id;
        } else
            ret = (uint32_t)-1;
        break;
    }
    case 0x47: case 0x48: { /* ReferSemaStatus(id, info) */
        int id = (int)a0(c);
        if (id > 0 && id < MAX_SEMAS && s_semas[id].used) {
            GSema *s = &s_semas[id];
            uint32_t p = a1(c);
            g_w32(p, (uint32_t)s->count);
            g_w32(p + 4, (uint32_t)s->max_count);
            g_w32(p + 8, (uint32_t)s->init_count);
            g_w32(p + 12, (uint32_t)s->waiting);
            g_w32(p + 16, (uint32_t)s->attr);
            g_w32(p + 20, (uint32_t)s->option);
            ret = (uint32_t)id;
        } else
            ret = (uint32_t)-1;
        break;
    }
    case 0x4a: /* SetOsdConfigParam */
    case 0x6e:
        break;
    case 0x4b: /* GetOsdConfigParam */
        osd_config(a0(c));
        break;
    case 0x6f: /* GetOsdConfigParam2 */
        if (gptr(a0(c)))
            memset(gptr(a0(c)), 0, a1(c) < 256 ? a1(c) : 256);
        break;
    case 0x5a: /* QueryBootMode */
        ret = 0;
        break;
    case 0x5c: case 0x5d: { /* EnableIntcHandler / DisableIntcHandler (cause, id) */
        uint32_t id = a1(c);
        if (id < MAX_HANDLERS)
            s_handlers[id].enabled = num == 0x5c;
        break;
    }
    case 0x5e: case 0x5f: {
        uint32_t id = a1(c);
        if (id < MAX_HANDLERS)
            s_handlers[id].enabled = num == 0x5e;
        break;
    }
    case 0x63: case 0x67: /* GetCop0 */
        ret = iw_mfc0(c, (uint32_t)a0(c));
        break;
    case 0x64: case 0x68: /* FlushCache */
    case 0x61: case 0x62:
        break;
    case 0x66: case 0x6a: /* CpuConfig */
        break;
    /* numbers as this game's libkernel uses them (the i-variants are the negative ones) */
    case 0x70: /* GsGetIMR / iGsGetIMR */
        ret = s_gs_imr;
        break;
    case 0x71: /* GsPutIMR / iGsPutIMR */
        ret = s_gs_imr;
        s_gs_imr = a0(c);
        break;
    case 0x72: /* SetPgifHandler */
        break;
    case 0x73: /* SetVSyncFlag(flag, csr) */
        s_vsync_flag_addr = a0(c);
        s_vsync_csr_addr = a1(c);
        break;
    case 0x75: { /* _print */
        char buf[256];
        rt_strncpy_from_guest(buf, a0(c), sizeof buf);
        rt_log("guest print: %s", buf);
        break;
    }
    case 0x76: /* sceSifDmaStat / isceSifDmaStat: done */
        ret = (uint32_t)-1;
        break;
    case 0x77: { /* sceSifSetDma / isceSifSetDma(sceSifDmaData *, count) */
        uint32_t p = a0(c);
        int cnt = (int)a1(c);
        uint8_t *io = iop_ram();
        for (int i = 0; i < cnt; i++) {
            uint32_t src = g_r32(p + i * 16), dst = g_r32(p + i * 16 + 4) & 0x1FFFFF, size = g_r32(p + i * 16 + 8);
            uint8_t *sp = gptr(src);
            if (sp && io && dst + size <= 0x200000) {
                memcpy(io + dst, sp, size);
                cri_sif_dma(dst, size);
            }
        }
        ret = 1;
        break;
    }
    case 0x78: /* sceSifSetDChain */
    case 0x79: /* sceSifSetReg */
        break;
    case 0x7a: /* sceSifGetReg */
        ret = 0x60000;   /* SIF initialised */
        break;
    case 0x7c: /* Deci2Call */
        ret = (uint32_t)-1;
        break;
    case 0x7d: case 0x7e: /* PSMode, MachineType */
        ret = 0;
        break;
    case 0x7f: /* GetMemorySize */
        ret = IW_RAM_SIZE;
        break;
    case 0x6b: /* sceSifStopDma */
        break;
    case 0x74: /* SetSyscall: the SDK patching the kernel; the calls it would patch are done here */
        LOGV("SetSyscall(%u, %08x) ignored", a0(c), a1(c));
        break;
    default:
        {
            char key[24];
            snprintf(key, sizeof key, "sys%d", (int)n);
            rt_log_once(key, "unhandled system call 0x%x (%d) at %08x in %s", num, (int)n, pc, guest_fn_name(pc));
        }
        break;
    }
    set_ret(c, ret);
    if (iw_pending && s_current && !s_in_irq) {
        deliver_locked();
        reschedule(cur_id());
    }
    plat_mutex_unlock(K);
}

void iw_break(CPU *c, uint8_t *m, uint32_t pc, uint32_t code) {
    (void)c;
    (void)m;
    char key[32];
    snprintf(key, sizeof key, "brk%08x", pc);
    rt_log_once(key, "break %u at %08x in %s", code, pc, guest_fn_name(pc));
}

void iw_unimpl(CPU *c, uint8_t *m, uint32_t pc, uint32_t word) {
    (void)c;
    (void)m;
    char key[32];
    snprintf(key, sizeof key, "unimpl%08x", pc);
    rt_log_once(key, "unimplemented instruction %08x at %08x in %s", word, pc, guest_fn_name(pc));
}

/* ------------------------------------------------------------------------------------------------ COP0 */

static uint32_t s_cop0[32];

/* (PC tests, IW_DET_CLOCK=1: the EE's clocks, COP0 Count and the timers (hw.c), from the game's logic steps (1/60 s
   each) and a microsecond more at each read, not the host's time: two runs alike step for step, as far as the game's
   own state goes (the CPU players read Count; two runs of the same build parted ~190 steps into the fight), for
   checking a change of the recompiled code by the players' blocks (tasks.c IW_STEP_HASH)) */
uint64_t iw_clock_us(void) {
#ifndef PLATFORM_VITA
    static int det = -1;
    static uint64_t last;
    if (IW_UNLIKELY(det < 0))
        det = getenv("IW_DET_CLOCK") && atoi(getenv("IW_DET_CLOCK"));
    if (det) {   /* (the step's start, or a microsecond past the last read: never back) */
        extern volatile uint32_t g_task_steps;
        uint64_t v = (uint64_t)g_task_steps * 16667u;
        if (v <= last) v = last + 1;
        last = v;
        return v;
    }
#endif
    return rt_now_us();
}
uint32_t iw_mfc0(CPU *c, uint32_t reg) {
    (void)c;
    switch (reg) {
    case 9: /* Count: 294.912 MHz */
        return (uint32_t)(iw_clock_us() * 294912ull / 1000ull);
    case 12: /* Status */
        return (s_cop0[12] & ~0x10001u) | (s_int_enabled ? 0x10001u : 0u);
    case 15: /* PRId */
        return 0x2E20;
    default:
        return s_cop0[reg & 31];
    }
}

void iw_mtc0(CPU *c, uint32_t reg, uint32_t v) {
    (void)c;
    s_cop0[reg & 31] = v;
}

void iw_cop0(CPU *c, uint8_t *m, uint32_t pc, uint32_t word) {
    (void)m;
    uint32_t funct = word & 63;
    if (funct == 56) {   /* ei */
        s_int_enabled = 1;
        if (iw_pending)
            iw_irq(c, m);
    } else if (funct == 57) {   /* di */
        s_int_enabled = 0;
    } else if (funct == 24) {   /* eret */
        rt_log_once("eret", "eret at %08x", pc);
    }
}

int iw_cpcond0(CPU *c) {
    (void)c;
    return 1;   /* DMA transfers finish immediately */
}

/* ------------------------------------------------------------------------------------------------ start */

void kernel_init(void) {
    K = plat_mutex_create();
    s_idle_cond = plat_cond_create();
    s_start_us = plat_time_us();
    s_irq_cpu.vf[0].f[3] = 1.0f;
    g_intc_mask = 0;
}

/* The game thread's profile (IW_FNPROF, iwcpu.h): every millisecond or so (an irregular period, not in step with
   the frames) the recompiled function the running guest thread is in, when it runs game code; every 30 seconds
   the functions with most samples, logged. */
#if 1   /* (the GS / draw threads' places sampled with it: kept without IW_FNPROF too, the function part left out) */
#define FNP_N 8192
static uint32_t s_fnp_addr[FNP_N], s_fnp_cnt[FNP_N];
#ifdef IW_FN_STACK
static uint32_t s_fni_addr[FNP_N], s_fni_cnt[FNP_N], s_fni_total;
static void fnprof_incl_report(void) {
    if (!s_fni_total) return;
    char buf[1800];
    int o = snprintf(buf, sizeof buf, "inclusive profile: %u samples:", s_fni_total);
    for (int r = 0; r < 60; r++) {
        int best = -1;
        for (int i = 0; i < FNP_N; i++)
            if (s_fni_cnt[i] && (best < 0 || s_fni_cnt[i] > s_fni_cnt[best])) best = i;
        if (best < 0 || o > (int)sizeof buf - 64) break;
        o += snprintf(buf + o, sizeof buf - o, " %.1f%% %06x", s_fni_cnt[best] * 100.0 / s_fni_total, s_fni_addr[best]);
        s_fni_cnt[best] = 0;
    }
    memset(s_fni_cnt, 0, sizeof s_fni_cnt);
    memset(s_fni_addr, 0, sizeof s_fni_addr);
    s_fni_total = 0;
    rt_log("%s", buf);
}
#endif
static void fnprof_report(uint32_t total, uint32_t other) {
    static const char *fn[2048];
    static uint32_t fc[2048];
    int nf = 0;
    uint32_t sum = 0;
    for (int i = 0; i < FNP_N; i++) {
        if (!s_fnp_cnt[i])
            continue;
        const char *name = guest_fn_name(s_fnp_addr[i]);
        int k;
        for (k = 0; k < nf && fn[k] != name; k++) {}
        if (k == nf && nf < 2048) { fn[nf] = name; fc[nf] = 0; nf++; }
        if (k < 2048) fc[k] += s_fnp_cnt[i];
        sum += s_fnp_cnt[i];
        s_fnp_cnt[i] = 0;
        s_fnp_addr[i] = 0;
    }
    if (!sum)
        return;
    char buf[1400];
    int o = snprintf(buf, sizeof buf, "profile: %u samples in game code (%u%% of the time sampled):", sum, total ? (unsigned)((uint64_t)sum * 100 / total) : 0);
    for (int r = 0; r < 30; r++) {
        int best = -1;
        for (int k = 0; k < nf; k++)
            if (fc[k] && (best < 0 || fc[k] > fc[best])) best = k;
        if (best < 0 || o > (int)sizeof buf - 64) break;
        o += snprintf(buf + o, sizeof buf - o, " %.1f%% %s", fc[best] * 100.0 / sum, fn[best]);
        fc[best] = 0;
    }
    rt_log("%s", buf);
    (void)other;
}
/* where the GS and draw threads were at each sample (gs_internal.h's GSW_* / DRW_*), reported with the game's */
extern volatile uint8_t g_gs_where, g_draw_where, g_vu_where;
static uint32_t s_gsw[16], s_drw[16], s_vuw[2], s_eew[EEW_N], s_sysw[128];
static void where_report(void) {
    static const char *gn[] = {"waiting", "GIF", "homogeneous blocks", "packed vertices", "draw states", "textures",
                               "uploads", "deferred uploads written", "waiting for the render thread",
                               "waiting for the VU worker"};
    static const char *dn[] = {"waiting", "VIF", "unpacks", "VU1 calls (the rest)", "program uploads", "GIF copies",
                               "waiting for the GS thread", "VU1 fast-path loops", "VU1 programs (compiled)",
                               "programs recognised", "GIF kicks", "VIF commands", "transfer tails copied",
                               "GS queue handed on", "fast path set up", "fast path handed on"};
    char buf[600];
    {   /* the game's threads in the port's own code */
        static const char *en[EEW_N] = {"guest code", "DMA kicks", "their copies", "their waits for room", "waking the draw thread",
                                        "the reads back's scan", "interrupts", "system calls", "skinning", "the mirror",
                                        "their interrupts raised", "their ends handed on", "their queue entries opened"};
        uint32_t sum = 0;
        for (int i = 0; i < EEW_N; i++) sum += s_eew[i];
        if (sum) {
            int o = snprintf(buf, sizeof buf, "ee thread, sampled:");
            for (int i = 0; i < EEW_N; i++)
                if (s_eew[i]) o += snprintf(buf + o, sizeof buf - o, " %s %.1f%%,", en[i], s_eew[i] * 100.0 / sum);
            if (o > 0 && buf[o - 1] == ',') buf[--o] = 0;
            /* (the system calls with most samples) */
            if (s_eew[EEW_SYSCALL]) {
                o += snprintf(buf + o, sizeof buf - o, " | system calls by number:");
                for (int r = 0; r < 6; r++) {
                    int best = -1;
                    for (int i = 0; i < 128; i++)
                        if (s_sysw[i] && (best < 0 || s_sysw[i] > s_sysw[best])) best = i;
                    if (best < 0) break;
                    o += snprintf(buf + o, sizeof buf - o, " %02x %.1f%%", best, s_sysw[best] * 100.0 / s_eew[EEW_SYSCALL]);
                    s_sysw[best] = 0;
                }
            }
            rt_log("%s", buf);
        }
        memset(s_eew, 0, sizeof s_eew);
        memset(s_sysw, 0, sizeof s_sysw);
    }
    for (int t = 0; t < 2; t++) {
        uint32_t *c = t ? s_drw : s_gsw, sum = 0;
        int n = t ? 16 : 10;   /* (the draw thread's DRW_N, all of them) */
        for (int i = 0; i < 16; i++) sum += c[i];
        if (!sum) continue;
        int o = snprintf(buf, sizeof buf, "%s thread, sampled:", t ? "draw" : "gs");
        for (int i = 0; i < n && o < (int)sizeof buf - 60; i++)
            if (c[i]) o += snprintf(buf + o, sizeof buf - o, " %s %.0f%%,", t ? dn[i] : gn[i], c[i] * 100.0 / sum);
        if (o > 0 && buf[o - 1] == ',') buf[o - 1] = 0;
        rt_log("%s", buf);
        memset(c, 0, 16 * sizeof *c);
    }
    if (s_vuw[1]) {
        extern volatile uint32_t g_wk_jobs, g_wk_wakes;
        extern volatile uint64_t g_wk_wait_us[3];
        static uint32_t j0, k0;
        static uint64_t w0[3];
        double w[3];
        for (int i = 0; i < 3; i++) {
            w[i] = (double)(g_wk_wait_us[i] - w0[i]) / 1000.0;
            w0[i] = g_wk_wait_us[i];
        }
        extern volatile uint64_t g_wk_busy_us;
        static uint64_t b0;
        rt_log("vu worker thread, sampled: at work %.0f%% (%u batches, %.0f ms in them, %u of them woke it; the draw thread waited for it "
               "%.0f ms: ring full %.0f, unpacks over its memory %.0f, other VU work %.0f)",
               s_vuw[1] * 100.0 / (s_vuw[0] + s_vuw[1]), g_wk_jobs - j0, (double)(g_wk_busy_us - b0) / 1000.0, g_wk_wakes - k0,
               w[0] + w[1] + w[2], w[0], w[1], w[2]);
        b0 = g_wk_busy_us;
        j0 = g_wk_jobs;
        k0 = g_wk_wakes;
    }
    s_vuw[0] = s_vuw[1] = 0;
    {   /* the threads woken through their queues (system calls each) */
        extern volatile uint32_t g_ring_wakes[4];
        static uint32_t k0[4];
        static uint64_t t0;
        uint64_t now = rt_now_us();
        double s = t0 ? (double)(now - t0) / 1e6 : 0.0;
        if (s > 0)
            rt_log("wakes/s: the draw thread %.0f (by the game), the GS thread %.0f (by the draw thread); waits for room ended: the game %.0f, the draw thread %.0f",
                   (g_ring_wakes[0] - k0[0]) / s, (g_ring_wakes[1] - k0[1]) / s, (g_ring_wakes[2] - k0[2]) / s, (g_ring_wakes[3] - k0[3]) / s);
        for (int i = 0; i < 4; i++) k0[i] = g_ring_wakes[i];
        t0 = now;
    }
}
static void fnprof_thread(void *arg) {
    (void)arg;
    uint32_t seed = 12345, total = 0;
    uint64_t last = rt_now_us();
    for (;;) {
        seed = seed * 1103515245u + 12345u;
        plat_sleep_us(700 + ((seed >> 16) & 511));
        total++;
        s_gsw[g_gs_where & 15]++;
        s_drw[g_draw_where & 15]++;
        if (s_current) {
            s_eew[g_ee_where < EEW_N ? g_ee_where : 0]++;
            if (g_ee_where == EEW_SYSCALL) s_sysw[s_cur_sys & 127]++;
        }
        s_vuw[g_vu_where & 1]++;
        int cur = s_current;
#ifdef IW_FNPROF
        static int ftask = -1;
        if (ftask < 0) ftask = getenv("IW_FNPROF_TASK") ? (int)strtoul(getenv("IW_FNPROF_TASK"), NULL, 16) : 0;
        extern uint32_t g_cur_task;
        if (cur && g_perf_where == PERF_GAME && (!ftask || (cur == 1 && g_cur_task == (uint32_t)ftask))) {
#else
        if (0) {
#endif
            uint32_t a = s_threads[cur].cpu.fn;
#ifdef IW_FN_STACK
            {   /* (inclusive: each function on the calls' stack once) */
                CPU *sc = &s_threads[cur].cpu;
                uint32_t sp = sc->fnsp, seen[64];
                int ns = 0;
                if (sp > 64) sp = 64;
                for (uint32_t i = 0; i < sp; i++) {
                    uint32_t f = sc->fnstk[i];
                    int dup = 0;
                    for (int k = 0; k < ns; k++) if (seen[k] == f) { dup = 1; break; }
                    if (dup) continue;
                    seen[ns++] = f;
                    uint32_t hh = (f * 2654435761u) >> 19;
                    for (int k = 0; k < 32; k++, hh = (hh + 1) & (FNP_N - 1))
                        if (s_fni_addr[hh] == f || s_fni_cnt[hh] == 0) { s_fni_addr[hh] = f; s_fni_cnt[hh]++; break; }
                }
                s_fni_total++;
            }
#endif
            uint32_t h = (a * 2654435761u) >> 19;
            for (int k = 0; k < 32; k++, h = (h + 1) & (FNP_N - 1)) {
                if (s_fnp_addr[h] == a || s_fnp_cnt[h] == 0) {
                    s_fnp_addr[h] = a;
                    s_fnp_cnt[h]++;
                    break;
                }
            }
        }
        uint64_t now = rt_now_us();
        if (now - last >= 10000000) {
            fnprof_report(total, 0);
#ifdef IW_FN_STACK
            fnprof_incl_report();
#endif
            where_report();
            total = 0;
            last = now;
        }
    }
}
#endif

void kernel_start_main(uint32_t entry) {
    GThread *t = &s_threads[1];
    t->status = TS_RUN;
    t->prio = t->init_prio = 1;
    t->cond = plat_cond_create();
    t->entry = entry;
    t->cpu.thread = 1;
    t->cpu.vf[0].f[3] = 1.0f;
    s_current = 1;
    plat_thread_create("timer", timer_thread, NULL, 64, 0);
#if 1
    plat_thread_create("prof", fnprof_thread, NULL, 64, 0);
#endif
    GuestFn f = guest_fn(entry);
    if (!f)
        rt_fatal("no recompiled code at the entry point %08x", entry);
    f(&t->cpu, g_ram);
    rt_log("the main thread returned from the entry point");
}
