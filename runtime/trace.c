/* The timeline (trace.h). Events: W n the EE given to thread n, I the EE idle, H c a DMAC handler for channel c
   run, h l an INTC one for line l, V the vertical blank, K c a DMA kick of channel c, E c (b: references) its end
   on the game's side, r k (b: bytes) the draw thread taking a queue entry of kind k, D c the draw thread ending a
   transfer of channel c, F s a frame end at the draw thread (s: skipped), G s at the GS thread, P s a picture
   started on the game's side (s: to be skipped), S / A the draw thread asleep / awake in its queue, L / l a render
   list begun / ended; T s a step of the game's begun (s: 2 drawn, 1 undrawn, 0 not decimated), t its last task done. */
#include "trace.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "rt.h"

volatile int g_tr_on;
typedef struct { uint32_t t; uint8_t type, a; uint16_t pad; uint32_t b; } TrEv;
#define TR_MAX 32768
static TrEv *s_ev;
static volatile uint32_t s_n;
static uint64_t s_t0, s_t1, s_start;
static int s_ms, s_next;
static uint32_t s_at[8];
static int s_nat = -1;

void tr_ev_(uint8_t type, uint8_t a, uint32_t b) {
    uint32_t i = __atomic_fetch_add(&s_n, 1, __ATOMIC_RELAXED);
    if (i >= TR_MAX)
        return;
    TrEv *e = &s_ev[i];
    e->t = (uint32_t)(rt_now_us() - s_t0);
    e->type = type;
    e->a = a;
    e->b = b;
}

static int cmp_ev(const void *x, const void *y) {
    const TrEv *a = x, *b = y;
    return a->t < b->t ? -1 : a->t > b->t;
}

void tr_tick(void) {
    uint64_t now = rt_now_us();
    if (s_nat < 0) {
        s_nat = 0;
        s_start = now;
        const char *e = getenv("IW_TRACE_AT");
        while (e && *e && s_nat < 8) {
            s_at[s_nat++] = (uint32_t)atoi(e);
            e = strchr(e, ',');
            if (e) e++;
        }
        e = getenv("IW_TRACE_MS");
        s_ms = e ? atoi(e) : 300;
        if (s_nat)
            s_ev = malloc(sizeof(TrEv) * TR_MAX);
        if (!s_ev)
            s_nat = 0;
    }
    if (!s_nat)
        return;
    if (g_tr_on) {
        if (now < s_t1)
            return;
        g_tr_on = 0;
        s_t1 = now;   /* (the writers that saw it on finish within a moment: written out at the next tick) */
        return;
    }
    if (s_t1 && now >= s_t1 + 2000) {
        uint32_t n = s_n < TR_MAX ? s_n : TR_MAX;
        qsort(s_ev, n, sizeof *s_ev, cmp_ev);
        rt_log("tr: window %d: %u events in %d ms%s", s_next, (unsigned)n, s_ms, s_n > TR_MAX ? " (full)" : "");
        char line[1024];
        int k = 0;
        for (uint32_t i = 0; i < n; i++) {
            const TrEv *v = &s_ev[i];
            k += snprintf(line + k, sizeof line - k, " %u %c%u %u", (unsigned)v->t, v->type, (unsigned)v->a, (unsigned)v->b);
            if (k > 900 || i + 1 == n) {
                rt_log("tr:%s", line);
                k = 0;
            }
        }
        s_t1 = 0;
        s_next++;
    }
    if (!s_t1 && s_next < s_nat && now - s_start >= (uint64_t)s_at[s_next] * 1000000u) {
        s_n = 0;
        s_t0 = now;
        s_t1 = now + (uint64_t)s_ms * 1000u;
        __atomic_store_n(&g_tr_on, 1, __ATOMIC_SEQ_CST);
    }
}
