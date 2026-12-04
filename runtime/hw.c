/*
 * Everything the recompiled code reaches through an address that is not plain main memory: memory mirrors,
 * the scratchpad, VU memory, the EE's hardware registers (timers, DMA controller, interrupt controller,
 * VIF / GIF / IPU) and the GS's privileged registers. DMA transfers run to completion when started.
 */
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "rt.h"
#include "pc_debug.h"

/* IW_IPU_TRACE=n: the first n accesses to the IPU and its DMA channels, logged (movie debugging) */
static int ipu_trace(void) {
    static int left = -1;
    if (left < 0)
        left = getenv("IW_IPU_TRACE") ? atoi(getenv("IW_IPU_TRACE")) : 0;
    return left > 0 ? left-- : 0;
}
#define IPU_TRACED(a) ((((a) & 0xFFFFFFC0u) == 0x10002000u) || ((a) & 0xFFFFF800u) == 0x1000B000u)

#include "target.h"

uint32_t g_intc_stat, g_intc_mask;

/* ------------------------------------------------------------------------------------------------ registers */

static uint32_t s_regs[0x10000 / 4];       /* plain storage for 0x10000000-0x1000FFFF */
#define REG(a) s_regs[((a) & 0xFFFF) >> 2]

/* timers: Tn_COUNT counts from host time since the last write, at the rate MODE selects */
typedef struct Timer {
    uint64_t base_us;
    uint32_t base_count;
} Timer;
static Timer s_timer[4];

uint64_t iw_clock_us(void);   /* (kernel.c: the host's time, or the steps' with IW_DET_CLOCK) */
static uint32_t timer_count(int n) {
    uint32_t mode = REG(0x10000010 + n * 0x800);
    uint64_t us = iw_clock_us() - s_timer[n].base_us;
    uint64_t ticks;
    /* (multiplied by the rate as a double: the Vita has no integer divide, a 64-bit one is a slow library call) */
    switch (mode & 3) {
    case 0: ticks = (uint64_t)((double)us * 147.456); break;           /* BUSCLK 147.456 MHz */
    case 1: ticks = (uint64_t)((double)us * (147.456 / 16.0)); break;
    case 2: ticks = (uint64_t)((double)us * (147.456 / 256.0)); break;
    default: ticks = (uint64_t)((double)us * (IW_NTSC ? 0.015734 : 0.015625)); break;   /* HBLANK */
    }
    if (!(mode & 0x80))
        ticks = 0;   /* not counting */
    return (uint32_t)(s_timer[n].base_count + ticks) & 0xFFFF;
}

static void timer_write(int n, uint32_t reg, uint32_t v) {
    if (reg == 0) {   /* COUNT */
        s_timer[n].base_count = v & 0xFFFF;
        s_timer[n].base_us = iw_clock_us();
    } else if (reg == 0x10) {   /* MODE */
        uint32_t c = timer_count(n);
        REG(0x10000010 + n * 0x800) = v & 0x3FF;
        s_timer[n].base_count = c;
        s_timer[n].base_us = iw_clock_us();
    } else {
        REG(0x10000000 + n * 0x800 + reg) = v;
    }
}

/* ------------------------------------------------------------------------------------------------ DMA */

#define D_CHCR 0x00
#define D_MADR 0x10
#define D_QWC 0x20
#define D_TADR 0x30
#define D_ASR0 0x40
#define D_ASR1 0x50
#define D_SADR 0x80

static const uint32_t s_dma_base[10] = {0x10008000, 0x10009000, 0x1000A000, 0x1000B000, 0x1000B400,
                                        0x1000C000, 0x1000C400, 0x1000C800, 0x1000D000, 0x1000D400};

/* ---- the scratchpad's lazy image (IW_SPR_LAZY=0: off). A fight's step swaps the whole scratchpad twice through two
   16 KB save areas (0x18b7d0 / 0x18b860: ch8 out to one, ch9 in from the other, and back at the step's end) while
   nothing else touches it (host: no CPU access to it in a fight): four 16 KB copies a step, ~130 us each on the
   Vita, at the step's start and end. A whole-scratchpad load from RAM only notes where its image is; a whole save
   to that same place is then nothing to do (to another, a RAM to RAM copy); anything else that looks at the
   scratchpad (the CPU's slow path, a DMA from or into it, gptr, the IPU) makes the image real first. (It differs
   only if the game wrote the save area in RAM in between, which the host's IW_SPR_CHECK=1 looks for) ---- */
volatile int g_spr_lazy_src = -1;
static int s_spr_lazy = -1;
volatile uint32_t g_spr_skips, g_spr_mats;   /* (the perf report) */
#ifndef PLATFORM_VITA
static int s_spr_check = -1;
static uint8_t s_spr_shadow[0x4000];   /* (IW_SPR_CHECK: what the scratchpad would hold with the copies made) */
static uint32_t s_spr_bad;
static void spr_check(const uint8_t *p, const char *what) {
    if (s_spr_check && memcmp(p, s_spr_shadow, 0x4000) && s_spr_bad++ < 30)
        rt_log("scratchpad lazy image: %s differs from what the copies would have made (%u so far)", what, s_spr_bad);
}
#endif
void spr_materialize(void) {
    int x = g_spr_lazy_src;
    if (x < 0)
        return;
    g_spr_lazy_src = -1;
#ifndef PLATFORM_VITA
    spr_check(g_ram + x, "the image made real");
#endif
    memcpy(g_spr, g_ram + x, 0x4000);
    g_spr_mats++;
}
static int spr_lazy_on(void) {
    if (s_spr_lazy < 0) {
        s_spr_lazy = !(getenv("IW_SPR_LAZY") && atoi(getenv("IW_SPR_LAZY")) == 0);
#ifndef PLATFORM_VITA
        s_spr_check = getenv("IW_SPR_CHECK") && atoi(getenv("IW_SPR_CHECK"));
#endif
        rt_log("scratchpad: whole loads and saves %s", s_spr_lazy ? "kept as where the image is (IW_SPR_LAZY=0: copied)" : "copied (IW_SPR_LAZY=0)");
    }
    return s_spr_lazy;
}

static uint8_t *dma_ptr(uint32_t addr, uint32_t qwc) {
    if (addr & 0x80000000u) {
        spr_touch();
        return g_spr + (addr & 0x3FF0);
    }
    addr &= 0x01FFFFF0u;
    if (addr + qwc * 16u > IW_RAM_SIZE)
        return NULL;
    return g_ram + addr;
}

#ifdef IW_PC_DEBUG
typedef struct { uint32_t step, tadr, t0, t1, x0, x1, d0, d1, d2, d3, chcr; uint8_t drop, mix; } ChRing;
#define CHR_N (1u << 20)
static ChRing *s_chr;
static volatile unsigned s_chn;
void hw_chain_put(uint32_t step, uint32_t tadr, uint64_t tag, const uint8_t *tp, const uint8_t *dp, uint32_t chcr, int ch, int drop, int mix) {
    (void)ch;
    if (!s_chr) s_chr = calloc(CHR_N, sizeof *s_chr);
    if (!s_chr) return;
    ChRing *r = &s_chr[s_chn % CHR_N];
    r->step = step; r->tadr = tadr; r->t0 = (uint32_t)tag; r->t1 = (uint32_t)(tag >> 32);
    r->x0 = r->x1 = 0;
    if (tp) { memcpy(&r->x0, tp + 8, 4); memcpy(&r->x1, tp + 12, 4); }
    r->d0 = r->d1 = r->d2 = r->d3 = 0;
    if (dp) { memcpy(&r->d0, dp, 4); memcpy(&r->d1, dp + 4, 4); memcpy(&r->d2, dp + 8, 4); memcpy(&r->d3, dp + 12, 4); }
    r->chcr = chcr; r->drop = (uint8_t)drop; r->mix = (uint8_t)mix;
    s_chn++;
}
/* (the draw thread, a piece read out of step: the tags whose data began with d0 d1, each with the 24 before it) */
void hw_chain_find(uint32_t d0, uint32_t d1) {
    if (!s_chr) return;
    unsigned n = s_chn, found = 0;
    for (unsigned k = n; k-- > (n > CHR_N ? n - CHR_N : 0) && found < 2;) {
        const ChRing *r = &s_chr[k % CHR_N];
        if (r->d0 != d0 || r->d1 != d1) continue;
        found++;
        rt_log("chain: the piece's data from the tag at %08x (step %u, %u tags ago); the tags before and after:", r->tadr, r->step, n - k);
        for (unsigned j = k > 24 ? k - 24 : 0; j <= k + 6 && j < n; j++) {
            const ChRing *q = &s_chr[j % CHR_N];
            static const char *nm[8] = {"refe", "cnt", "next", "ref", "refs", "call", "ret", "end"};
            rt_log("  %c %u tag %08x: %08x %08x (%s qwc %u addr %08x) tte %08x %08x, data %08x %08x %08x %08x, chcr %08x%s%s", j == k ? '>' : ' ',
                   q->step, q->tadr, q->t0, q->t1, nm[(q->t0 >> 28) & 7], q->t0 & 0xFFFF, q->t1, q->x0, q->x1, q->d0, q->d1, q->d2, q->d3, q->chcr,
                   q->drop ? " dropped" : "", q->mix ? " mixed" : "");
        }
    }
    if (!found) rt_log("chain: no tag's data began with %08x %08x", d0, d1);
}
#endif
extern volatile uint64_t g_dma_bytes[10];
static void dma_to(int ch, const uint8_t *p, uint32_t qwc) {
    if (ch >= 0 && ch < 10) g_dma_bytes[ch] += qwc * 16u;
    switch (ch) {
    case 0:
        vif0_transfer((const uint32_t *)p, qwc);
        break;
    case 1:
        vif1_transfer((const uint32_t *)p, qwc);
        break;
    case 2:
        gs_gif_packet(p, qwc, 3);
        break;
    case 9: { /* to scratchpad (in at most a few pieces: the scratchpad's 16 KB wrap) */
        uint32_t sadr = REG(s_dma_base[9] + D_SADR) & 0x3FF0, left = qwc * 16u;
        if (sadr == 0 && qwc == 0x400 && p >= g_ram && p + 0x4000 <= g_ram + IW_RAM_SIZE && spr_lazy_on()) {
            g_spr_lazy_src = (int)(p - g_ram);   /* (the whole of it: where its image is) */
#ifdef IW_PC_DEBUG
            if (s_spr_check) memcpy(s_spr_shadow, p, 0x4000);
#endif
            g_spr_skips++;
            break;
        }
        spr_touch();
        while (left) {
            uint32_t n = 0x4000u - sadr;
            if (n > left) n = left;
            memcpy(g_spr + sadr, p, n);
            p += n;
            left -= n;
            sadr = (sadr + n) & 0x3FF0;
        }
        REG(s_dma_base[9] + D_SADR) = sadr;
        break;
    }
    default:
        rt_log_once("dmato", "DMA to channel %d not handled", ch);
        break;
    }
}

static int s_dma_depth;
static int s_kick_hold, s_kick_done;   /* (hw_dma_start, below: a kick whose end's DMAC interrupt its caller stands in for) */

static void dma_kick_body(int ch);
volatile uint64_t g_dma_kick_us[10];   /* (the perf report: the game's thread's time in its DMA kicks, by channel) */
volatile uint32_t g_dma_kicks[10];
volatile uint64_t g_dma_bytes[10];   /* (the perf report: data moved, by channel) */
void dma_kick(int ch) {
    EEW_PUSH(EEW_DMA);
    /* (one kick in 8 timed: the clock is a system call, 0.7 us, and a fight kicks ~2500 a second) */
    static unsigned n[10];   /* (by channel: one counter for all timed the same few kicks of a step's pattern) */
    int timed = ch >= 0 && ch < 10 ? (n[ch]++ & 7) == 0 : 0;
    uint64_t t0 = timed ? rt_now_us() : 0;
#ifdef IW_PC_DEBUG
    {   /* (tests) the transfers of the decimation's undrawn steps (there should be none of the GS's) */
        extern int g_dec_active, g_dec_step_draw;
        static int logged;
        if (g_dec_active && !g_dec_step_draw && (ch == 1 || ch == 2) && logged < 40) {
            logged++;
            CPU *k = kernel_current();
            extern uint32_t g_cur_task;
            rt_log("decimation: an undrawn step's DMA: channel %d, MADR %08x QWC %x TADR %08x CHCR %08x (pc %08x, ra %08x, task %x)", ch,
                   REG(s_dma_base[ch] + D_MADR), REG(s_dma_base[ch] + D_QWC), REG(s_dma_base[ch] + D_TADR),
                   REG(s_dma_base[ch] + D_CHCR), k ? k->pc : 0, k ? k->r[31].w[0] : 0, g_cur_task);
        }
        /* IW_DMA_LOG=a-b (tests): the GS channels' kicks in those logic steps (the game's packet buffers) */
        static int lo = -1, hi;
        if (lo < 0) { lo = 0; hi = 0; if (getenv("IW_DMA_LOG")) sscanf(getenv("IW_DMA_LOG"), "%d-%d", &lo, &hi); }
        extern volatile uint32_t g_task_steps;
        if (hi && (ch == 1 || ch == 2) && (int)g_task_steps >= lo && (int)g_task_steps <= hi) {
            extern uint32_t g_cur_task;
            rt_log("dma: step %u channel %d MADR %08x QWC %x TADR %08x CHCR %08x task %x", g_task_steps, ch, REG(s_dma_base[ch] + D_MADR),
                   REG(s_dma_base[ch] + D_QWC), REG(s_dma_base[ch] + D_TADR), REG(s_dma_base[ch] + D_CHCR), g_cur_task);
        }
    }
#endif
    static int slow_us = -1;
    if (slow_us < 0) slow_us = getenv("IW_DMA_SLOW_US") ? atoi(getenv("IW_DMA_SLOW_US")) : 0;
    extern volatile uint64_t g_dma_ref_bytes, g_dma_inline_bytes;
    uint64_t rb0 = g_dma_ref_bytes, ib0 = g_dma_inline_bytes, ts = slow_us ? rt_now_us() : 0;
    uint32_t madr0 = REG(s_dma_base[ch] + D_MADR), tadr0 = REG(s_dma_base[ch] + D_TADR), chcr0 = REG(s_dma_base[ch] + D_CHCR), qwc0 = REG(s_dma_base[ch] + D_QWC);
    dma_kick_body(ch);
    if (slow_us) {   /* IW_DMA_SLOW_US=n: the kicks that took longer, logged */
        uint64_t dt = rt_now_us() - ts;
        static unsigned nlog;
        if (dt >= (uint64_t)slow_us && nlog++ < 400) {
            extern uint32_t g_cur_task;
            extern int g_dec_active, g_dec_step_draw;
            rt_log("slow DMA kick: %llu us, channel %d, MADR %08x QWC %x TADR %08x CHCR %08x, %llu bytes by reference, %llu inline, task %x, %s",
                   (unsigned long long)dt, ch, madr0, qwc0, tadr0, chcr0, (unsigned long long)(g_dma_ref_bytes - rb0),
                   (unsigned long long)(g_dma_inline_bytes - ib0), g_cur_task, !g_dec_active ? "no decimation" : g_dec_step_draw ? "drawn step" : "undrawn step");
        }
    }
    if (ch >= 0 && ch < 10) {
        if (timed)
            g_dma_kick_us[ch] += (rt_now_us() - t0) * 8;
        g_dma_kicks[ch]++;
    }
    EEW_POP();
}
/* (tasks.c) the decimation's undrawn step and the flip after it: their VIF1 / GIF transfers (the fade's, the
   effects' and the title's overlays: system tasks that draw every step; the flip's copy of the picture into the
   displayed buffer, and in some scenes its clear of the other one) end at once without reaching the GS. Drawn
   again and again on a picture that is not redrawn, a half-transparent overlay would pile up, and a cleared buffer
   copied would show black; the GS sees the drawn steps and their flips only */
volatile int g_dec_drop;
/* A dropped transfer's SIGNAL / FINISH register writes still happen: the game may wait for them (a fight on the
   Plains stage sends a packet ending in FINISH and loops on CSR till it comes, 0x128b90). Its GIF packets (the GIF
   channel's data, VIF1's DIRECT / DIRECTHL) are scanned for A+D writes to 0x60 / 0x61. (Packets a VU1 program
   would kick are not seen; none such found.) */
volatile uint32_t g_drop_events;   /* (the perf report) */
static uint32_t gif_scan_events(const uint8_t *p, uint32_t bytes) {
    uint32_t ev = 0, o = 0;
    while (o + 16 <= bytes) {
        uint64_t lo, hi;
        memcpy(&lo, p + o, 8);
        memcpy(&hi, p + o + 8, 8);
        o += 16;
        uint32_t nloop = (uint32_t)lo & 0x7FFF, flg = (uint32_t)(lo >> 58) & 3, nreg = (uint32_t)(lo >> 60) & 15;
        if (!nreg) nreg = 16;
        if (flg == 0) {
            for (uint32_t i = 0; i < nloop; i++)
                for (uint32_t r = 0; r < nreg; r++) {
                    if (o + 16 > bytes) return ev;
                    if (((hi >> (4 * r)) & 15) == 0xE) {
                        uint8_t a = p[o + 8];
                        if (a == 0x60) ev |= 1;
                        else if (a == 0x61) ev |= 2;
                    }
                    o += 16;
                }
        } else if (flg == 1) {
            o += ((nloop * nreg + 1) & ~1u) * 8;
        } else {
            o += nloop * 16;
        }
    }
    return ev;
}
static struct { uint32_t cmd, left, cl, wl; } s_dvif;   /* (a dropped VIF1 stream's state across its tags) */
/* ---- An undrawn step's VU1 program uploads (build 206). The game uploads a VU1 program (VIF1 MPG) when it changes
   programs and calls it again in later steps while it holds that the program is there. Dropping an undrawn step's
   transfers dropped its uploads too: the next drawn step called programs that micro memory never got (Vita3K, the
   play build idle at the title: the attract fight's programs all uploaded in undrawn steps, its drawn ones calling
   address 0 with zeros there, "VU1: program at 0 did not end", garbage to the GS, everything stuck; any fight could
   draw a picture or a few with the wrong program after one). The scan of a dropped transfer copies its MPGs' words
   into an image of micro memory (s_dmp, the instructions written marked); at the transfer's end those go to the draw
   thread as MPGs of their own (gs_vif1_keep: copied into the queue, in order with the drawn steps' transfers): what
   the undrawn step left in micro memory, each instruction once however often the step wrote it. IW_DROP_MPG=0: not
   (tests). ---- */
static uint8_t s_dmp[0x4000];
static uint32_t s_dmp_dirty[0x800 / 32];
static uint32_t s_dmp_pos;           /* (the byte the MPG being scanned writes next) */
static int s_dmp_any, s_dmp_on = -1;
volatile uint32_t g_dmp_instr, g_dmp_scanned;   /* (the perf report: instructions sent, and scanned) */
static void dmp_write(const uint8_t *p, uint32_t n) {
    g_dmp_scanned += n >> 3;
    while (n) {
        uint32_t a = s_dmp_pos & 0x3FFF, k = 0x4000u - a;
        if (k > n) k = n;
        memcpy(s_dmp + a, p, k);
        for (uint32_t q = a >> 3; q <= (a + k - 1) >> 3; q++)
            s_dmp_dirty[q >> 5] |= 1u << (q & 31);
        s_dmp_pos += k;
        p += k;
        n -= k;
    }
    s_dmp_any = 1;
}
int gs_vif1_keep(const uint32_t *w, uint32_t nwords);
static void dmp_flush(void) {
    if (!s_dmp_any)
        return;
    s_dmp_any = 0;
    static uint32_t buf[2 + 256 * 2 + 2];
    for (uint32_t q = 0; q < 0x800;) {
        if (!s_dmp_dirty[q >> 5]) { q = (q | 31) + 1; continue; }
        if (!(s_dmp_dirty[q >> 5] & (1u << (q & 31)))) { q++; continue; }
        uint32_t s0 = q;
        while (q < 0x800 && q - s0 < 256 && (s_dmp_dirty[q >> 5] & (1u << (q & 31))))
            q++;
        uint32_t n = q - s0, words = 2 + n * 2;
        buf[0] = 0;                                              /* NOP: the MPG's words begin at a doubleword */
        buf[1] = (0x4Au << 24) | ((n & 0xFFu) << 16) | s0;      /* MPG n instructions at s0 */
        memcpy(&buf[2], s_dmp + s0 * 8, n * 8);
        while (words & 3)
            buf[words++] = 0;                                    /* NOPs to a whole quadword */
        if (!gs_vif1_keep(buf, words))
            vif1_transfer(buf, words / 4);
        g_dmp_instr += n;
    }
    memset(s_dmp_dirty, 0, sizeof s_dmp_dirty);
}
static uint32_t vif_scan_events(const uint8_t *p, uint32_t bytes) {
    uint32_t ev = 0, o = 0;
    if (s_dvif.left) {   /* (the rest of a command's data from the last piece) */
        uint32_t n = s_dvif.left < bytes ? s_dvif.left : bytes;
        if (s_dvif.cmd == 0x50 || s_dvif.cmd == 0x51) ev |= gif_scan_events(p, n);
        else if (s_dvif.cmd == 0x4A && s_dmp_on > 0) dmp_write(p, n);
        s_dvif.left -= n;
        o = n;
    }
    while (o + 4 <= bytes) {
        uint32_t code;
        memcpy(&code, p + o, 4);
        o += 4;
        uint32_t cmd = (code >> 24) & 0x7F, imm = code & 0xFFFF, num = (code >> 16) & 0xFF, len = 0;
        if (cmd == 0x01) { s_dvif.cl = imm & 0xFF; s_dvif.wl = (imm >> 8) & 0xFF; }
        else if (cmd == 0x20) len = 4;
        else if (cmd == 0x30 || cmd == 0x31) len = 16;
        else if (cmd == 0x4A) { len = (num ? num : 256) * 8; s_dmp_pos = (imm & 0x7FFu) * 8; }
        else if (cmd == 0x50 || cmd == 0x51) len = (imm ? imm : 65536) * 16;
        else if (cmd >= 0x60) {
            uint32_t vn = (cmd >> 2) & 3, vl = cmd & 3, n = num ? num : 256, cl = s_dvif.cl, wl = s_dvif.wl;
            if (wl > cl && cl) n = n / wl * cl + (n % wl < cl ? n % wl : cl);
            uint32_t bits = (vn == 3 && vl == 3) ? 16 : (32u >> vl) * (vn + 1);
            len = (n * bits + 31) / 32 * 4;
        }
        if (!len) continue;
        uint32_t have = bytes - o < len ? bytes - o : len;
        if (cmd == 0x50 || cmd == 0x51) ev |= gif_scan_events(p + o, have);
        else if (cmd == 0x4A && s_dmp_on > 0 && have) dmp_write(p + o, have);
        o += have;
        if (have < len) { s_dvif.cmd = cmd; s_dvif.left = len - have; }
    }
    return ev;
}
void gs_csr_event(uint32_t bits);
static void drop_scan(int ch, const uint8_t *p, uint32_t qwc) {
    if (!p || !qwc) return;
    uint32_t ev = ch == 2 ? gif_scan_events(p, qwc * 16) : vif_scan_events(p, qwc * 16);
    if (ev) {
        g_drop_events++;
        gs_csr_event(ev);
    }
}
static void drop_scan_tte(const uint32_t *w) {   /* (a tag's two VIF codes: in the stream as the VIF has it, the
                                                    rest of a command's data if one is not done (build 206)) */
    uint8_t b[8];
    memcpy(b, w, 8);
    uint32_t ev = vif_scan_events(b, 8);
    if (ev) { void gs_csr_event(uint32_t bits); g_drop_events++; gs_csr_event(ev); }
}
/* ---- Reads back, fast (IW_RB_FAST=1, the default with the GPU back end): the game reads GS memory back a few times
   a second (the lens flare: 8x8 of the depth buffer where the sun is, BG PRE DRAW; the fight's end blur: the whole
   picture). It first sends a packet ending in FINISH and loops on CSR till the GS has done it (0x128b90): till the
   draw and GS threads had worked through everything queued before it, a picture's worth or more on the Vita (the
   mountains' BG PRE DRAW, 200-340 ms a second of it). What it reads is GS memory as the GS thread keeps it, which
   the GPU's drawing never reaches: nothing there for those pages but zeros. So the VIF1 / GIF transfers are scanned
   as they are kicked: a FINISH is signalled then (the GS thread's own later is not), and the transfer's setting up
   (BITBLTBUF / TRXPOS / TRXREG / TRXDIR) noted; a read of pages with nothing in them (no upload, every word 0) is
   zeros without waiting for the threads (gs.c gs_readback), any other waits and reads as before. ---- */
int g_rb_fast = -1;                  /* (gs.c sets it at its start) */
volatile uint32_t g_finish_early;    /* FINISHes signalled at the kick the GS thread has not reached yet */
volatile uint32_t g_finish_early_n;  /* (the perf report) */
RbTrx g_rb_trx;                      /* the last transfer setting seen (the game's thread) */
RbTrx g_rb_last;                     /* the last read's setting, kept when the scan gives up (gs.c: GPU pages) */
typedef struct {
    uint32_t cmd, left, cl, wl;          /* VIF: the command whose data goes on, how many bytes of it are left */
    uint32_t gleft, gpacked, gnreg, gr;  /* GIF: the packet's quadwords left, PACKED, its registers, which is next */
    uint64_t gregs;
    uint8_t part[16];                    /* a quadword split between two pieces */
    uint32_t partn;
} LiveScan;
static LiveScan s_lvif, s_lgif;
static uint64_t s_bitbltbuf, s_trxpos, s_trxreg;   /* (the registers as the transfers set them) */
static inline void trx_note(uint32_t a, uint64_t d) {
    if (a == 0x50) s_bitbltbuf = d;
    else if (a == 0x51) s_trxpos = d;
    else if (a == 0x52) s_trxreg = d;
    else if ((d & 3) == 1) {   /* TRXDIR: local -> host (the read's setting taken now, as the GS does; another
                                  direction leaves a read begun as it is, as there) */
        g_rb_trx.bitbltbuf = s_bitbltbuf;
        g_rb_trx.trxpos = s_trxpos;
        g_rb_trx.trxreg = s_trxreg;
        uint32_t w = (uint32_t)g_rb_trx.trxreg & 0xFFF, h = (uint32_t)(g_rb_trx.trxreg >> 32) & 0xFFF;
        uint32_t psm = (uint32_t)(g_rb_trx.bitbltbuf >> 24) & 0x3F, bits;
        switch ((psm & 0x30) == 0x30 ? psm & 0x0F : psm) {
        case 0x01: bits = 24; break;
        case 0x02: case 0x0A: bits = 16; break;
        case 0x13: case 0x1B: bits = 8; break;
        case 0x14: case 0x24: case 0x2C: bits = 4; break;
        default: bits = 32; break;
        }
        g_rb_trx.left = (uint32_t)(((uint64_t)w * h * bits + 7) / 8);
        g_rb_trx.active = 1;
        g_rb_trx.seq++;
        g_rb_last = g_rb_trx;
    }
}
/* one GIF quadword */
static inline uint32_t live_gif_qw(LiveScan *g, const uint8_t *q) {
    if (!g->gleft) {   /* a tag */
        uint64_t lo, hi;
        memcpy(&lo, q, 8);
        memcpy(&hi, q + 8, 8);
        uint32_t nloop = (uint32_t)lo & 0x7FFF, flg = (uint32_t)(lo >> 58) & 3, nreg = (uint32_t)(lo >> 60) & 15;
        if (!nreg) nreg = 16;
        g->gpacked = flg == 0;
        g->gnreg = nreg;
        g->gr = 0;
        g->gregs = hi;
        g->gleft = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
        return 0;
    }
    uint32_t ev = 0;
    if (g->gpacked) {
        if (((g->gregs >> (4 * g->gr)) & 15) == 0xE) {   /* A+D */
            uint8_t a = q[8];
            if (a == 0x61) ev = 2;
            else if (a == 0x60) ev = 1;
            else if (a >= 0x50 && a <= 0x53) {
                uint64_t d;
                memcpy(&d, q, 8);
                trx_note(a, d);
            }
        }
        if (++g->gr == g->gnreg) g->gr = 0;
    }
    g->gleft--;
    return ev;
}
/* GIF bytes (whole quadwords, a split one carried) */
static uint32_t live_gif(LiveScan *g, const uint8_t *p, uint32_t n) {
    uint32_t ev = 0;
    if (g->partn) {
        uint32_t k = 16 - g->partn < n ? 16 - g->partn : n;
        memcpy(g->part + g->partn, p, k);
        g->partn += k;
        p += k;
        n -= k;
        if (g->partn < 16) return 0;
        g->partn = 0;
        ev |= live_gif_qw(g, g->part);
    }
    for (; n >= 16; p += 16, n -= 16) {
        if (g->gleft && !g->gpacked) {   /* REGLIST / IMAGE data: skipped whole */
            uint32_t k = n / 16 < g->gleft ? n / 16 : g->gleft;
            g->gleft -= k;
            p += (k - 1) * 16;
            n -= (k - 1) * 16;
            continue;
        }
        ev |= live_gif_qw(g, p);
    }
    if (n) {
        memcpy(g->part, p, n);
        g->partn = n;
    }
    return ev;
}
/* VIF1 bytes: the codes, the DIRECT / DIRECTHL data to the GIF scan, the rest skipped */
static uint32_t live_vif(LiveScan *s, const uint8_t *p, uint32_t bytes) {
    uint32_t ev = 0, o = 0;
    if (s->left) {
        uint32_t n = s->left < bytes ? s->left : bytes;
        if (s->cmd == 0x50 || s->cmd == 0x51) ev |= live_gif(s, p, n);
        s->left -= n;
        o = n;
    }
    while (o + 4 <= bytes) {
        uint32_t code;
        memcpy(&code, p + o, 4);
        o += 4;
        uint32_t cmd = (code >> 24) & 0x7F, imm = code & 0xFFFF, num = (code >> 16) & 0xFF, len = 0;
        if (cmd >= 0x60) {
            uint32_t vn = (cmd >> 2) & 3, vl = cmd & 3, n = num ? num : 256, cl = s->cl, wl = s->wl;
            if (wl > cl && cl) n = n / wl * cl + (n % wl < cl ? n % wl : cl);
            uint32_t bits = (vn == 3 && vl == 3) ? 16 : (32u >> vl) * (vn + 1);
            len = (n * bits + 31) / 32 * 4;
        } else if (cmd == 0x01) { s->cl = imm & 0xFF; s->wl = (imm >> 8) & 0xFF; }
        else if (cmd == 0x20) len = 4;
        else if (cmd == 0x30 || cmd == 0x31) len = 16;
        else if (cmd == 0x4A) len = (num ? num : 256) * 8;
        else if (cmd == 0x50 || cmd == 0x51) { len = (imm ? imm : 65536) * 16; s->gleft = 0; s->partn = 0; }
        if (!len) continue;
        uint32_t have = bytes - o < len ? bytes - o : len;
        if (cmd == 0x50 || cmd == 0x51) ev |= live_gif(s, p + o, have);
        o += have;
        if (have < len) { s->cmd = cmd; s->left = len - have; }
    }
    return ev;
}
/* (only a transfer's first IW_RB_SCAN bytes, 1024: the reads back's FINISH and setting packets are a few quadwords
   of their own; scanning every transfer whole was ~25 ms/s of the game's thread, r130b. A transfer longer than that
   leaves the setting unknown: its reads wait for the GS, as before) */
static uint32_t s_live_left, s_live_budget = 1024;
void hw_rb_scan_budget(uint32_t bytes) { s_live_budget = bytes; }
static void live_scan_body(int ch, const uint8_t *p, uint32_t bytes);
/* (the budget's check inline: a fight's VIF1 chains are past their 1 KB after a few tags, and the call for each of the
   rest cost ~50 instructions: 2% of the game's thread on the host) */
static inline __attribute__((always_inline)) void live_scan(int ch, const uint8_t *p, uint32_t bytes) {
    if (ch == 1 && bytes > s_live_left) {   /* (the GIF channel's whole: its IMAGE data is skipped at no cost) */
        if (s_live_left) {
            s_live_left = 0;
            g_rb_trx.active = 0;
            g_rb_trx.seq = 0;
        }
        return;
    }
    live_scan_body(ch, p, bytes);
}
void gs_csr_event(uint32_t bits);
static void live_scan_body(int ch, const uint8_t *p, uint32_t bytes) {
    if (ch == 1)
        s_live_left -= bytes;
    EEW_PUSH(EEW_SCAN);
    uint32_t ev = ch == 2 ? live_gif(&s_lgif, p, bytes) : live_vif(&s_lvif, p, bytes);
    EEW_POP();
    if (ev & 2) {
        __atomic_fetch_add(&g_finish_early, 1, __ATOMIC_ACQ_REL);
        g_finish_early_n++;
        gs_csr_event(2);
    }
}
/* (build 219) the kick is a model's chain (kernel.c's native queue send from FUN_00138900 / FUN_00138830) */
extern int g_kick_model;
int gs_vif1_defer(uint32_t tadr, int tte);
static inline int hw_vif1_defer(uint32_t tadr, int tte) {
    return gs_vif1_defer(tadr, tte);
}
void gs_dma_begin(int ch);
int gs_dma_end(int ch);
int gs_vif1_mix_on(void);
void gs_vif1_mix_tag(const uint32_t *tte, const uint8_t *p, uint32_t bytes);
int gs_vif1_tte(const uint32_t *w);
static void dma_kick_body(int ch) {
    uint32_t base = s_dma_base[ch];
    uint32_t chcr = REG(base + D_CHCR);
    uint32_t mode = (chcr >> 2) & 3;
    int tte = (chcr >> 6) & 1;
    if (s_dma_depth > 4)
        return;
    int drop = (ch == 1 || ch == 2) && g_dec_drop && (chcr & 1);
    if (IW_UNLIKELY(s_dmp_on < 0)) {
        s_dmp_on = !(getenv("IW_DROP_MPG") && atoi(getenv("IW_DROP_MPG")) == 0);
        rt_log("DMA: an undrawn step's VU1 program uploads %s", s_dmp_on ? "kept (IW_DROP_MPG=0: dropped with the rest)" : "dropped with the rest (IW_DROP_MPG=0)");
    }
    if (ch == 3 || ch == 4) {   /* the IPU's channels: the IPU moves the data as it goes (ipu.c) */
        ipu_dma_start(ch, chcr, REG(base + D_MADR), REG(base + D_QWC), REG(base + D_TADR));
        return;
    }
    s_dma_depth++;
    if ((ch == 1 || ch == 2) && !drop)
        gs_dma_begin(ch);
    /* (a decimated fight's VIF1 chain: each tag's codes and data to gs.c's mixed queue entry, IW_DMA_MIX) */
    int mix = ch == 1 && !drop && (chcr & 1) && gs_vif1_mix_on();
    extern volatile uint32_t g_ab_mask;
    extern int g_dec_active;
    /* (the fast reads back's scan, in a decimated fight only: there the game's only FINISHes are its reads back's;
       IW_AB=rbfast) */
    int live = g_rb_fast > 0 && g_dec_active && !(g_ab_mask & (1u << 25)) && !drop && (ch == 2 || (ch == 1 && (chcr & 1)));
    if (live) {
        LiveScan *ls = ch == 2 ? &s_lgif : &s_lvif;
        ls->left = ls->gleft = ls->partn = 0;
        s_live_left = s_live_budget;
    }
    if (ch == 8) {   /* from scratchpad: normal mode */
        uint32_t qwc = REG(base + D_QWC) & 0xFFFF;
        uint32_t madr = REG(base + D_MADR);
        uint32_t sadr = REG(base + D_SADR) & 0x3FF0;
        uint8_t *dst = dma_ptr(madr, qwc);
        int lazy = g_spr_lazy_src;
        if (dst && lazy >= 0 && sadr == 0 && qwc == 0x400 && dst >= g_ram && dst + 0x4000 <= g_ram + IW_RAM_SIZE) {
            /* (the whole of it, its image in RAM: there already, or a RAM to RAM copy) */
#ifndef PLATFORM_VITA
            spr_check(g_ram + lazy, "a save's image");
#endif
            if (dst != g_ram + lazy)
                memmove(dst, g_ram + lazy, 0x4000);
            g_spr_skips++;
            dst = NULL;
        } else
            spr_touch();
        for (uint32_t left = dst ? qwc * 16u : 0; left;) {   /* (in pieces at the scratchpad's wrap) */
            uint32_t n = 0x4000u - sadr;
            if (n > left) n = left;
            memcpy(dst, g_spr + sadr, n);
            dst += n;
            left -= n;
            sadr = (sadr + n) & 0x3FF0;
        }
        g_dma_bytes[8] += qwc * 16u;
        REG(base + D_MADR) = madr + qwc * 16;
        REG(base + D_SADR) = sadr;
        REG(base + D_QWC) = 0;
    } else if (ch == 1 && !(chcr & 1)) {   /* VIF1 towards memory: a GS -> EE picture transfer */
        uint32_t qwc = REG(base + D_QWC) & 0xFFFF;
        uint32_t madr = REG(base + D_MADR);
        uint8_t *p = dma_ptr(madr, qwc);
        if (p)
            gs_readback(p, qwc * 16);
        REG(base + D_MADR) = madr + qwc * 16;
        REG(base + D_QWC) = 0;
    } else if (mode == 0 || ch == 3 || ch == 5) {   /* normal */
        uint32_t qwc = REG(base + D_QWC) & 0xFFFF;
        uint32_t madr = REG(base + D_MADR);
        const uint8_t *p = dma_ptr(madr, qwc);
#ifdef IW_PC_DEBUG
        if (ch == 1) {   /* (build 260, PC: a normal transfer to VIF1, in the tags' ring as fffffff2, the caller's ra as its chcr) */
            extern volatile uint32_t g_task_steps;
            extern uint32_t g_cur_task;
            CPU *k = kernel_current();
            hw_chain_put(g_task_steps, 0xfffffff2u, ((uint64_t)madr << 32) | qwc, NULL, p, k ? k->r[31].w[0] : 0, ch, drop, mix);
            hw_chain_put(g_task_steps, 0xfffffff3u, ((uint64_t)chcr << 32) | g_cur_task, NULL, NULL, k ? k->pc : 0, ch, drop, mix);
        }
#endif
        if (ch == 3 || ch == 5) {
            rt_log_once("dmafrom", "DMA from channel %d (normal) not handled", ch);
        } else if (p && mix) {
            if (live) live_scan(ch, p, qwc * 16);
            { g_dma_bytes[1] += qwc * 16u; gs_vif1_mix_tag(NULL, p, qwc * 16); }
        } else if (p && !drop) {
            if (live) live_scan(ch, p, qwc * 16);
            dma_to(ch, p, qwc);
        } else if (p && drop) {
            s_dvif.left = 0;
            drop_scan(ch, p, qwc);
        }
        REG(base + D_MADR) = madr + qwc * 16;
        REG(base + D_QWC) = 0;
    } else if (mode == 1 && mix && g_kick_model && !(REG(base + D_QWC) & 0xFFFF) && hw_vif1_defer(REG(base + D_TADR), tte)) {
        /* (build 219, gs.c gs_vif1_defer: a model's chain walked beside the game; for the reads back's scan, as a long
           transfer: the setting unknown after it) */
        if (live && s_live_left) {
            s_live_left = 0;
            g_rb_trx.active = 0;
            g_rb_trx.seq = 0;
        }
        REG(base + D_QWC) = 0;
    } else if (mode == 1) {   /* source chain */
        uint32_t qwc = REG(base + D_QWC) & 0xFFFF;
        uint32_t madr = REG(base + D_MADR);
        uint32_t tadr = REG(base + D_TADR);
        uint32_t asr[2] = {REG(base + D_ASR0), REG(base + D_ASR1)};
        int sp = (chcr >> 4) & 3;
        /* a QWC left from before the chain started (refe ...): send it first */
        if (drop)
            s_dvif.left = 0;
#ifdef IW_PC_DEBUG
        if (qwc && ch == 1) {   /* (build 260, PC: such a start, logged; in the tags' ring with tag address ffffffff) */
            extern volatile uint32_t g_task_steps;
            extern uint32_t g_cur_task;
            const uint8_t *dp = dma_ptr(madr, 1);
            hw_chain_put(g_task_steps, 0xffffffffu, ((uint64_t)madr << 32) | qwc, NULL, dp, chcr, ch, drop, mix);
            static unsigned nq;
            if (nq++ < 40) {
                uint32_t d[4] = {0, 0, 0, 0};
                if (dp) memcpy(d, dp, 16);
                CPU *k = kernel_current();
                rt_log("dma: channel 1's chain started with QWC %x at MADR %08x (%08x %08x %08x %08x), TADR %08x, CHCR %08x, step %u, task %x, pc %08x ra %08x%s",
                       qwc, madr, d[0], d[1], d[2], d[3], tadr, chcr, g_task_steps, g_cur_task, k ? k->pc : 0, k ? k->r[31].w[0] : 0, drop ? " (dropped)" : "");
            }
        }
#endif
        if (qwc && drop)
            drop_scan(ch, dma_ptr(madr, qwc), qwc);
        if (qwc && !drop) {
            const uint8_t *p = dma_ptr(madr, qwc);
            if (p && live)
                live_scan(ch, p, qwc * 16);
            if (p && mix)
                { g_dma_bytes[1] += qwc * 16u; gs_vif1_mix_tag(NULL, p, qwc * 16); }
            else if (p)
                dma_to(ch, p, qwc);
        }
        int guard = 0;
        uint32_t ref_b = 0, inl_b = 0;
        for (;;) {
            if (++guard > 100000) {
                rt_log("DMA %d: chain does not end (tadr %08x)", ch, tadr);
                break;
            }
            const uint8_t *tp = dma_ptr(tadr, 1);
            if (!tp) {
                rt_log("DMA %d: bad tag address %08x", ch, tadr);
                break;
            }
            uint64_t tag;
            memcpy(&tag, tp, 8);
            uint32_t tqwc = (uint32_t)(tag & 0xFFFF);
            uint32_t id = (uint32_t)(tag >> 28) & 7;
            uint32_t addr = (uint32_t)(tag >> 32);
            int irq = (tag >> 31) & 1;
            uint32_t mtte[2];
            int has_mtte = 0;
            if (tte && ch == 1 && drop) {
                uint32_t w[2];
                memcpy(w, tp + 8, 8);
                drop_scan_tte(w);
            }
            if (tte && (ch == 0 || ch == 1) && !drop) {
                /* the tag's upper 64 bits go to the VIF as two VIF codes */
                uint32_t w[4];
                memcpy(w, tp + 8, 8);
                w[2] = w[3] = 0;
                if (live && ch == 1)
                    live_scan(ch, (const uint8_t *)w, 8);
                if (mix) {
                    mtte[0] = w[0];
                    mtte[1] = w[1];
                    has_mtte = 1;
                } else if (ch == 1) {
                    if (!gs_vif1_tte(w))   /* (kept to go with the data's reference: one queue entry for both) */
                        vif1_transfer(w, 0);   /* 0: only the two words of the tag */
                } else
                    vif0_transfer(w, 0);
            }
            uint32_t data_addr = 0, next = tadr;
            int end = 0;
            switch (id) {
            case 0: data_addr = addr; end = 1; break;                       /* refe */
            case 1: data_addr = tadr + 16; next = tadr + 16 + tqwc * 16; break; /* cnt */
            case 2: data_addr = tadr + 16; next = addr; break;              /* next */
            case 3: data_addr = addr; next = tadr + 16; break;              /* ref */
            case 4: data_addr = addr; next = tadr + 16; break;              /* refs */
            case 5:                                                          /* call */
                data_addr = tadr + 16;
                if (sp < 2)
                    asr[sp++] = tadr + 16 + tqwc * 16;
                next = addr;
                break;
            case 6:                                                          /* ret */
                data_addr = tadr + 16;
                if (sp > 0)
                    next = asr[--sp];
                else
                    end = 1;
                break;
            case 7: data_addr = tadr + 16; end = 1; break;                  /* end */
            }
#ifdef IW_PC_DEBUG
#ifdef IW_PC_DEBUG
            {   /* (build 260, PC: the last VIF1 tags walked, for gs_core.c's vr_dump: hw_chain_find) */
                extern volatile uint32_t g_task_steps;
                if (ch == 1)
                    hw_chain_put(g_task_steps, tadr, tag, tte ? tp : NULL, tqwc ? dma_ptr(data_addr, 1) : NULL, chcr, ch, drop, mix);
            }
#endif
            {   /* IW_CHAIN_LOG=step (PC, build 206): that logic step's VIF1 chains, tag by tag (stderr, "CL" lines) */
                static int cl_step = -2, cl_end;
                if (cl_step == -2) { cl_step = -1; if (getenv("IW_CHAIN_LOG")) { cl_end = cl_step = atoi(getenv("IW_CHAIN_LOG")); const char *e = strchr(getenv("IW_CHAIN_LOG"), '-'); if (e) cl_end = atoi(e + 1); } }
                extern volatile uint32_t g_task_steps;
                if (cl_step >= 0 && ch == 1 && (int)g_task_steps >= cl_step && (int)g_task_steps <= cl_end) {
                    uint32_t w0 = 0, w1 = 0, d0 = 0, d1 = 0;
                    memcpy(&w0, tp + 8, 4); memcpy(&w1, tp + 12, 4);
                    const uint8_t *dp = tqwc ? dma_ptr(data_addr, 1) : NULL;
                    if (dp) { memcpy(&d0, dp, 4); memcpy(&d1, dp + 4, 4); }
                    fprintf(stderr, "CL tag %08x id %u qwc %u addr %08x data %08x tte %08x %08x data0 %08x %08x%s\n", tadr, id, tqwc, addr,
                            data_addr, w0, w1, d0, d1, drop ? " dropped" : "");
                }
            }
#endif
            if (tqwc && drop)
                drop_scan(ch, dma_ptr(data_addr, tqwc), tqwc);
            if (tqwc && !drop) {
                const uint8_t *p = dma_ptr(data_addr, tqwc);
                if (id == 0 || id == 3 || id == 4)   /* (counted here, added to the report's counters once a chain) */
                    ref_b += tqwc * 16u;
                else
                    inl_b += tqwc * 16u;
                {
                    extern int g_dma_tag_id;
                    g_dma_tag_id = (int)id;
                }
                if (p && live)
                    live_scan(ch, p, tqwc * 16);
                if (p && mix) {
                    gs_vif1_mix_tag(has_mtte ? mtte : NULL, p, tqwc * 16);
                    has_mtte = 0;
                } else if (p)
                    dma_to(ch, p, tqwc);
                else
                    rt_log_once("dmabad", "DMA %d: bad data address %08x", ch, data_addr);
            }
            if (has_mtte)   /* (codes without data) */
                gs_vif1_mix_tag(mtte, NULL, 0);
            tadr = next;
            if (end || (irq && (chcr & 0x80)))
                break;
        }
        if (ch == 1 || ch == 2) {
            extern volatile uint64_t g_dma_ref_bytes, g_dma_inline_bytes;
            g_dma_ref_bytes += ref_b;
            g_dma_inline_bytes += inl_b;
        }
        if (mix)
            g_dma_bytes[1] += ref_b + inl_b;
        REG(base + D_TADR) = tadr;
        REG(base + D_QWC) = 0;
        REG(base + D_ASR0) = asr[0];
        REG(base + D_ASR1) = asr[1];
    } else {
        rt_log_once("dmamode", "DMA %d: mode %u not handled", ch, mode);
    }
    if (drop && ch == 1)
        dmp_flush();
    s_dma_depth--;
    {
        EEW_PUSH(EEW_DMAEND);
        int later = (ch == 1 || ch == 2) && !drop && gs_dma_end(ch);
        EEW_POP();
        if (later)
            return;   /* the draw thread ends it (dma_done) when it has had the data, which is still where it was */
    }
    REG(base + D_CHCR) = chcr & ~0x100u;   /* done */
    /* D_STAT channel bit; the DMAC interrupt (INTC line 1) when unmasked */
    uint32_t stat = REG(0x1000E010) | (1u << ch);
    REG(0x1000E010) = stat;
    EEW_PUSH(EEW_RAISE);
    if (stat & (1u << (ch + 16)))
        kernel_raise_intc(1);
    if (s_kick_hold)
        s_kick_done = 1;   /* (hw_dma_start: its caller runs the channel's handlers itself) */
    else
        kernel_raise_dmac(ch);
    EEW_POP();
}

/* (kernel.c's native DMA queue send: what the game's 0x13b920 writes to start a transfer, without the register
   writes' way in: the addresses, D_STAT's channel bit cleared, CHCR's low half with STR. 1: the transfer ended in
   the kick and its DMAC interrupt was not raised (the caller runs the handlers); 0: it goes on, its end raises the
   interrupt as ever) */
int hw_dma_idle(int ch) { return !(REG(s_dma_base[ch] + D_CHCR) & 0x100u); }
int hw_dma_start(int ch, uint32_t madr, uint32_t qwc, uint32_t tadr, uint32_t sadr, uint32_t chcr_low) {
    uint32_t base = s_dma_base[ch];
    REG(base + D_MADR) = madr;
    REG(base + D_QWC) = qwc;
    REG(base + D_TADR) = tadr;
    REG(base + D_SADR) = sadr;
    REG(0x1000E010) &= ~(1u << ch);
    REG(base + D_CHCR) = (REG(base + D_CHCR) & 0xFFFF0000u) | chcr_low;
    if (!(chcr_low & 0x100u))
        return 0;
    s_kick_hold = 1;
    s_kick_done = 0;
    dma_kick(ch);
    s_kick_hold = 0;
    return s_kick_done;
}

/* a transfer handed to the draw thread by reference ended (gs.c): D_STAT, the interrupts; STR off once the
   last of the channel's transfers is done */
void dma_end_signal(int ch, int str_off) {
    uint32_t base = s_dma_base[ch];
    if (str_off)
        __atomic_and_fetch(&REG(base + D_CHCR), ~0x100u, __ATOMIC_SEQ_CST);
    uint32_t stat = __atomic_or_fetch(&REG(0x1000E010), 1u << ch, __ATOMIC_SEQ_CST);
    if (stat & (1u << (ch + 16)))
        kernel_raise_intc(1);
    kernel_raise_dmac(ch);
}

/* a channel's transfer ended outside dma_kick (the IPU's): STR off, D_STAT, the interrupts */
void dma_done(int ch) {
    uint32_t base = s_dma_base[ch];
    REG(base + D_CHCR) &= ~0x100u;
    uint32_t stat = __atomic_or_fetch(&REG(0x1000E010), 1u << ch, __ATOMIC_SEQ_CST);
    if (stat & (1u << (ch + 16)))
        kernel_raise_intc(1);
    kernel_raise_dmac(ch);
}

/* ------------------------------------------------------------------------------------------------ register access */

uint32_t hw_read32(uint32_t a) {
    a &= 0x1000FFFF;
    a |= 0x10000000;
    if (a < 0x10002000) {
        int n = (a >> 11) & 3;
        uint32_t reg = a & 0x7F0;
        if (reg == 0)
            return timer_count(n);
        return REG(a);
    }
    if ((a & 0xFFFFFFC0u) == 0x10002000u) {   /* IPU registers */
        uint32_t v = (a & 4) ? (uint32_t)(ipu_read64(a & ~7u) >> 32) : (uint32_t)ipu_read64(a);
        if (ipu_trace())
            rt_log("ipu trace: read32 %08x -> %08x", a, v);
        return v;
    }
    if ((a & 0xFFFFF800u) == 0x1000B000u) {   /* DMA channels 3 and 4: the IPU keeps them */
        uint32_t v;
        if (ipu_dma_reg((a & 0x400) ? 4 : 3, a & 0xF0, &v)) {
            if (ipu_trace())
                rt_log("ipu trace: read32 %08x -> %08x", a, v);
            return v;
        }
    }
    switch (a) {
    case 0x1000F000: return g_intc_stat;
    case 0x1000F010: return g_intc_mask;
    case 0x1000E010: return REG(a);
    case 0x10003020: return 0;   /* GIF_STAT: idle */
    case 0x10003800: case 0x10003C00: return 0;   /* VIFn_STAT: idle */
    case 0x1000F520: return REG(a);
    case 0x1000F590: return REG(a);
    case 0x1000F200: case 0x1000F210: case 0x1000F220: case 0x1000F230: case 0x1000F240: case 0x1000F260:
        return REG(a);
    default:
        break;
    }
    if ((a & 0xFFFF0000) == 0x10000000 && ((a >= 0x10008000 && a < 0x1000E000)))
        return REG(a);
    LOGVV("hw read %08x", a);
    return REG(a);
}

void ipu_dma_write(int ch, uint32_t reg, uint32_t v);
void hw_write32(uint32_t a, uint32_t v) {
    a &= 0x1000FFFF;
    a |= 0x10000000;
    if (IPU_TRACED(a) && ipu_trace())
        rt_log("ipu trace: write %08x = %08x", a, v);
    if (a < 0x10002000) {
        timer_write((a >> 11) & 3, a & 0x7F0, v);
        return;
    }
    if ((a & 0xFFFFFFC0u) == 0x10002000u) {   /* IPU registers */
        if (!(a & 4))
            ipu_write32(a, v);
        return;
    }
    switch (a) {
    case 0x1000F000: __atomic_fetch_and(&g_intc_stat, ~v, __ATOMIC_ACQ_REL); return;
    case 0x1000F010: g_intc_mask ^= v; return;
    case 0x1000E010: {   /* D_STAT: 1 clears a status bit, 1 toggles a mask bit */
        uint32_t s = REG(a);
        s &= ~(v & 0xFFFF);
        s ^= v & 0xFFFF0000u;
        REG(a) = s;
        return;
    }
    case 0x1000F590: REG(0x1000F520) = v; REG(a) = v; return;   /* D_ENABLEW -> D_ENABLER */
    default:
        break;
    }
    if (a >= 0x10008000 && a < 0x1000E000) {
        REG(a) = v;
        if ((a & 0xFFFFF800u) == 0x1000B000u) {   /* the IPU's channels: it keeps their registers */
            ipu_dma_write((a & 0x400) ? 4 : 3, a & 0xF0, v);
        }
        if ((a & 0xFF) == 0) {   /* CHCR */
            for (int ch = 0; ch < 10; ch++)
                if (s_dma_base[ch] == a) {
                    if (v & 0x100)
                        dma_kick(ch);
                    else if (ch == 3 || ch == 4)
                        ipu_dma_stop(ch);
                    break;
                }
        }
        return;
    }
    if (a >= 0x10004000 && a < 0x10008000) {
        rt_log_once("fifo", "write to a FIFO %08x", a);
        return;
    }
    LOGVV("hw write %08x = %08x", a, v);
    REG(a) = v;
}

uint64_t hw_read64(uint32_t a) {
    if (((a & 0x1000FFFF) | 0x10000000) >> 6 == 0x10002000u >> 6) {
        uint64_t v = ipu_read64((a & 0xFFFF) | 0x10000000);
        if (ipu_trace())
            rt_log("ipu trace: read64 %08x -> %016llx", a, (unsigned long long)v);
        return v;
    }
    return hw_read32(a) | ((uint64_t)hw_read32(a + 4) << 32);
}

void hw_write64(uint32_t a, uint64_t v) {
    hw_write32(a, (uint32_t)v);
    if ((a & 0xF) == 0 && (a >= 0x10008000 && a < 0x1000E000))
        return;   /* upper half of a DMA register write: ignore */
    hw_write32(a + 4, (uint32_t)(v >> 32));
}

void hw_write128(uint32_t a, const Q *v) {
    if (a == 0x10006000) {   /* GIF FIFO (PATH3 through the FIFO) */
        gs_gif_packet((const uint8_t *)v, 1, 3);
        return;
    }
    if (a == 0x10005000) {
        vif1_transfer(v->w, 1);
        return;
    }
    if (a == 0x10004000) {
        vif0_transfer(v->w, 1);
        return;
    }
    if (a == 0x10007010) {
        if (ipu_trace())
            rt_log("ipu trace: FIFO write %016llx %016llx", (unsigned long long)v->d[0], (unsigned long long)v->d[1]);
        ipu_fifo_write(v);
        return;
    }
    hw_write64(a, v->d[0]);
}

void hw_read128(uint32_t a, Q *out) {
    if (a == 0x10007000) {
        ipu_fifo_read(out);
        return;
    }
    if (a == 0x10005000) {   /* VIF1 FIFO read: GS -> EE */
        gs_readback((uint8_t *)out, 16);
        return;
    }
    out->d[0] = hw_read64(a);
    out->d[1] = hw_read64(a + 8);
}

void hw_init(void) {
    REG(0x1000E000) = 1;   /* D_CTRL: DMA enabled */
    REG(0x1000F520) = 0x1201;
}

/* ------------------------------------------------------------------------------------------------ slow paths */

/* main memory through its uncached mirrors (0x20000000 / 0x30000000: the game writes its DMA packets at
   0x30000000, millions of times a second in a fight): checked first, in two instructions */
#define UCAB(a) (((a) & 0xEFFFFFFFu) ^ 0x20000000u)


static uint8_t *mirror(uint32_t a) {
    uint32_t seg = a >> 28;
    if (seg == 2 || seg == 3 || seg == 8 || seg == 9 || seg == 0xA || seg == 0xB) {
        uint32_t o = a & 0x0FFFFFFF;
        if (o < IW_RAM_SIZE)
            return g_ram + o;
    }
    if ((a & 0xFFFFC000u) == 0x70000000u) {
        spr_touch();
        return g_spr + (a & 0x3FFF);
    }
    if ((a & 0xFFFF0000u) == 0x11000000u) {
        uint32_t o = a & 0xFFFF;
        if (o < 0x1000) return g_vu0code + o;
        if (o >= 0x4000 && o < 0x5000) return g_vu0mem + (o - 0x4000);
        if (o >= 0x8000 && o < 0xC000) return g_vu1code + (o - 0x8000);
        if (o >= 0xC000) return g_vu1mem + (o - 0xC000);
    }
    return NULL;
}

static void bad(const char *what, uint32_t a) {
    char key[40];
    snprintf(key, sizeof key, "%s%08x", what, a & ~0xFu);
    CPU *c = kernel_current();
#ifdef IW_FNPROF
    rt_log_once(key, "%s at unmapped address %08x (pc near %08x, in %08x)", what, a, c ? c->pc : 0, c ? c->fn : 0);
#else
    rt_log_once(key, "%s at unmapped address %08x (pc near %08x)", what, a, c ? c->pc : 0);
#endif
}

uint32_t io_r8(uint32_t a) {
    if (UCAB(a) < IW_RAM_SIZE) return g_ram[UCAB(a)];
    uint8_t *p = mirror(a);
    if (p) return *p;
    if ((a & 0xFF000000u) == 0x10000000u) return (hw_read32(a & ~3u) >> ((a & 3) * 8)) & 0xFF;
    bad("read8", a);
    return 0;
}

uint32_t io_r16(uint32_t a) {
    if (UCAB(a) < IW_RAM_SIZE) { uint16_t v; memcpy(&v, g_ram + UCAB(a), 2); return v; }
    uint8_t *p = mirror(a);
    if (p) { uint16_t v; memcpy(&v, p, 2); return v; }
    if ((a & 0xFF000000u) == 0x10000000u) return (hw_read32(a & ~3u) >> ((a & 2) * 8)) & 0xFFFF;
    bad("read16", a);
    return 0;
}

uint32_t io_r32(uint32_t a) {
    if (UCAB(a) < IW_RAM_SIZE) { uint32_t v; memcpy(&v, g_ram + UCAB(a), 4); return v; }
    uint8_t *p = mirror(a);
    if (p) { uint32_t v; memcpy(&v, p, 4); return v; }
    if ((a & 0xFF000000u) == 0x10000000u) return hw_read32(a);
    if ((a & 0xFFFFE000u) == 0x12000000u) return gs_priv_read32(a);
    if ((a & 0xFFC00000u) == 0x1FC00000u) return 0;
    bad("read32", a);
    return 0;
}

uint64_t io_r64(uint32_t a) {
    if (UCAB(a) < IW_RAM_SIZE) { uint64_t v; memcpy(&v, g_ram + UCAB(a), 8); return v; }
    uint8_t *p = mirror(a);
    if (p) { uint64_t v; memcpy(&v, p, 8); return v; }
    if ((a & 0xFF000000u) == 0x10000000u) return hw_read64(a);
    if ((a & 0xFFFFE000u) == 0x12000000u) return gs_priv_read32(a) | ((uint64_t)gs_priv_read32(a + 4) << 32);
    bad("read64", a);
    return 0;
}

void io_r128(uint32_t a, Q *out) {
    if (UCAB(a) < IW_RAM_SIZE) { memcpy(out, g_ram + UCAB(a), 16); return; }
    uint8_t *p = mirror(a);
    if (p) { memcpy(out, p, 16); return; }
    if ((a & 0xFFFF0000u) == 0x10000000u) { hw_read128(a & ~15u, out); return; }
    out->d[0] = io_r64(a);
    out->d[1] = io_r64(a + 8);
}

void io_w8(uint32_t a, uint32_t v) {
    if (UCAB(a) < IW_RAM_SIZE) { g_ram[UCAB(a)] = (uint8_t)v; return; }
    uint8_t *p = mirror(a);
    if (p) { *p = (uint8_t)v; return; }
    if ((a & 0xFF000000u) == 0x10000000u) {
        uint32_t w = hw_read32(a & ~3u), sh = (a & 3) * 8;
        hw_write32(a & ~3u, (w & ~(0xFFu << sh)) | ((v & 0xFF) << sh));
        return;
    }
    bad("write8", a);
}

void io_w16(uint32_t a, uint32_t v) {
    if (UCAB(a) < IW_RAM_SIZE) { uint16_t h = (uint16_t)v; memcpy(g_ram + UCAB(a), &h, 2); return; }
    uint8_t *p = mirror(a);
    if (p) { uint16_t h = (uint16_t)v; memcpy(p, &h, 2); return; }
    if ((a & 0xFF000000u) == 0x10000000u) {
        uint32_t w = hw_read32(a & ~3u), sh = (a & 2) * 8;
        hw_write32(a & ~3u, (w & ~(0xFFFFu << sh)) | ((v & 0xFFFF) << sh));
        return;
    }
    bad("write16", a);
}

void io_w32(uint32_t a, uint32_t v) {
    if (UCAB(a) < IW_RAM_SIZE) { memcpy(g_ram + UCAB(a), &v, 4); return; }
    uint8_t *p = mirror(a);
    if (p) { memcpy(p, &v, 4); return; }
    if ((a & 0xFF000000u) == 0x10000000u) { hw_write32(a, v); return; }
    if ((a & 0xFFFFE000u) == 0x12000000u) {
        /* 32-bit writes to the GS registers: keep the other half */
        uint32_t base = a & ~7u;
        uint64_t old = gs_priv_read32(base) | ((uint64_t)gs_priv_read32(base + 4) << 32);
        if (a & 4) old = (old & 0xFFFFFFFFull) | ((uint64_t)v << 32);
        else old = (old & ~0xFFFFFFFFull) | v;
        gs_priv_write64(base, old);
        return;
    }
    bad("write32", a);
}

void io_w64(uint32_t a, uint64_t v) {
    if (UCAB(a) < IW_RAM_SIZE) { memcpy(g_ram + UCAB(a), &v, 8); return; }
    uint8_t *p = mirror(a);
    if (p) { memcpy(p, &v, 8); return; }
    if ((a & 0xFF000000u) == 0x10000000u) { hw_write64(a, v); return; }
    if ((a & 0xFFFFE000u) == 0x12000000u) { gs_priv_write64(a, v); return; }
    bad("write64", a);
}

void io_w128(uint32_t a, const Q *v) {
    if (UCAB(a) < IW_RAM_SIZE) { memcpy(g_ram + UCAB(a), v, 16); return; }
    uint8_t *p = mirror(a);
    if (p) { memcpy(p, v, 16); return; }
    if ((a & 0xFF000000u) == 0x10000000u) { hw_write128(a, v); return; }
    if ((a & 0xFFFFE000u) == 0x12000000u) { gs_priv_write64(a, v->d[0]); return; }
    bad("write128", a);
}
