/*
 * The players' animation update (0x2383a0, called by "[PLY] POST EXEC" 0x2270e0 once for each player, ~1 ms each on
 * the Vita) and whether the two calls can run at once (as Grarak's MH3 port runs guest code on a worker thread).
 * Linked with -Wl,--wrap=F_002383a0: the callers in other files come here.
 *
 * IW_PLY_CHECK=n (PC): every n-th step of a fight, at the first player's call, both orders are run from the same
 * state and compared (p0 then p1 against p1 then p0), and the memory each call writes is compared with the other's
 * (outside the guest stack): words both write are scratch the two would share at once. Logged, then the normal
 * order's result stands and the second call is skipped.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"

void __real_F_002383a0(CPU *restrict c, uint8_t *restrict m);
extern uint32_t g_cur_task;
extern int g_in_fight;
extern volatile uint32_t g_task_steps;

#ifndef PLATFORM_VITA
static int s_chk = -1;
static uint8_t *s_s0, *s_a, *s_b, *s_w0;
static int s_skip_next;
static uint32_t s_skip_r4;
static uint32_t s_done, s_order_diff, s_shared_words;

static uint32_t battle_player(uint8_t *m, uint32_t gp, int k) {
    uint32_t b;
    memcpy(&b, m + ((gp - 0x7380u) & (IW_RAM_SIZE - 1u)), 4);
    uint32_t p;
    memcpy(&p, m + ((b + 0x8b6cu + 4u * (uint32_t)k) & (IW_RAM_SIZE - 1u)), 4);
    return p;
}
static void run_one(CPU *c, uint8_t *m, const CPU *base, uint32_t player) {
    *c = *base;
    c->r[4].w[0] = player;
    c->r[4].w[1] = (player & 0x80000000u) ? ~0u : 0u;
    __real_F_002383a0(c, m);
}
#endif

void qte_test_hook(CPU *restrict c, uint8_t *restrict m);
void planet_test_hook(CPU *restrict c, uint8_t *restrict m);
void __wrap_F_002383a0(CPU *restrict c, uint8_t *restrict m) {
#ifndef PLATFORM_VITA
    {
        if (g_in_fight) qte_test_hook(c, m);
        if (g_in_fight) planet_test_hook(c, m);
    }
    if (s_chk < 0) {
        s_chk = getenv("IW_PLY_CHECK") ? atoi(getenv("IW_PLY_CHECK")) : 0;
        if (s_chk > 0) {
            s_s0 = malloc(IW_RAM_SIZE); s_a = malloc(IW_RAM_SIZE); s_b = malloc(IW_RAM_SIZE); s_w0 = malloc(IW_RAM_SIZE);
            if (!s_s0 || !s_a || !s_b || !s_w0) s_chk = 0;
        }
    }
    if (s_skip_next && g_cur_task == 0x2270e0u && c->r[4].w[0] == s_skip_r4) {
        s_skip_next = 0;   /* (the second player's call: done already, in the normal order) */
        return;
    }
    s_skip_next = 0;
    uint32_t gp = c->r[28].w[0];
    if (s_chk > 0 && g_in_fight && g_cur_task == 0x2270e0u && g_task_steps % (uint32_t)s_chk == 0) {
        uint32_t p0 = battle_player(m, gp, 0), p1 = battle_player(m, gp, 1);
        if (c->r[4].w[0] == p0 && p1 && p1 != p0) {
            CPU base = *c, ca, cb;
            uint32_t sp = c->r[29].w[0] & (IW_RAM_SIZE - 1u);
            memcpy(s_s0, m, IW_RAM_SIZE);
            /* the normal order, with p0's writes kept apart */
            run_one(c, m, &base, p0);
            memcpy(s_w0, m, IW_RAM_SIZE);
            CPU mid = *c;
            CPU base1 = base;   /* (the caller sets up the second call from memory, the registers as after the first) */
            base1.r[28] = mid.r[28];
            base1.r[29] = mid.r[29];
            run_one(c, m, &base1, p1);
            ca = *c;
            memcpy(s_a, m, IW_RAM_SIZE);
            /* the other order */
            memcpy(m, s_s0, IW_RAM_SIZE);
            run_one(c, m, &base, p1);
            run_one(c, m, &base1, p0);
            cb = *c;
            memcpy(s_b, m, IW_RAM_SIZE);
            /* compare, outside the guest stack (the 64 KB below the caller's sp) */
            uint32_t lo = sp > 0x10000u ? sp - 0x10000u : 0, diff = 0, shared = 0;
            char where[512];
            int wl = 0;
            for (uint32_t a = 0; a < IW_RAM_SIZE; a += 4) {
                if (a >= lo && a < sp + 0x100u) continue;
                uint32_t x, y;
                memcpy(&x, s_a + a, 4);
                memcpy(&y, s_b + a, 4);
                if (x != y) {
                    if (diff < 16 && wl < 400) wl += snprintf(where + wl, sizeof where - wl, " %08x:%08x/%08x", a, x, y);
                    diff++;
                }
            }
            where[wl] = 0;
            char sw[512];
            int sl = 0;
            for (uint32_t a = 0; a < IW_RAM_SIZE; a += 4) {
                if (a >= lo && a < sp + 0x100u) continue;
                uint32_t s0, w0, w1;
                memcpy(&s0, s_s0 + a, 4);
                memcpy(&w0, s_w0 + a, 4);
                memcpy(&w1, s_a + a, 4);
                if (w0 != s0 && w1 != w0) {   /* written by p0, then by p1 again */
                    if (shared < 16 && sl < 400) sl += snprintf(sw + sl, sizeof sw - sl, " %08x", a);
                    shared++;
                }
            }
            sw[sl] = 0;
            s_done++;
            if (diff) s_order_diff++;
            s_shared_words += shared;
            rt_log("ply check %u (step %u): players %08x %08x; the orders differ in %u words%s; %u words written by both%s; registers %s",
                   s_done, g_task_steps, p0, p1, diff, where, shared, sw, memcmp(&ca.r[2], &cb.r[2], 16) ? "differ" : "the same");
            /* the normal order stands; the second call is skipped */
            memcpy(m, s_a, IW_RAM_SIZE);
            *c = ca;
            s_skip_next = 1;
            s_skip_r4 = p1;
            return;
        }
    }
#endif
    __real_F_002383a0(c, m);
}
