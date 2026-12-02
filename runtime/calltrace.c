/* The call tree of chosen steps (PC, build 206; make host HOST_EXTRA=-DIW_CALLTRACE). IW_CALLTRACE=from:n: from the
   fight's `from`th step, n steps: every recompiled function's calls on the game's thread (iwcpu.h IW_FN_ENTER /
   IW_FN_LEAVE) as a tree by call path, with counts and inclusive time, drawn and undrawn steps apart; logged as
   "ct:" lines at the end (tools/prof/ctree.py names and prints them). For seeing what a step's drawing is made of. */
#include "rt.h"
#ifdef IW_CALLTRACE
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdio.h>
typedef struct { uint32_t fn, parent, child, sib, n; uint64_t ns; } CtNode;
#define CT_MAX (1u << 21)
static CtNode *s_nd;
static uint32_t s_nn;
static uint32_t s_root[2];          /* (the trees: 0 undrawn steps, 1 drawn) */
static uint32_t s_stk[4096];
static uint64_t s_t0[4096];
static int s_sp;
static uint32_t s_cur;
static CPU *s_cpu;
static int s_on, s_from = -1, s_n, s_steps[2], s_fight_step, s_done;
static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static uint32_t child(uint32_t p, uint32_t fn) {
    for (uint32_t k = s_nd[p].child; k; k = s_nd[k].sib)
        if (s_nd[k].fn == fn) return k;
    if (s_nn >= CT_MAX) return 0;
    uint32_t k = s_nn++;
    s_nd[k] = (CtNode){fn, p, 0, s_nd[p].child, 0, 0};
    s_nd[p].child = k;
    return k;
}
void ct_enter(CPU *c, uint32_t a) {
    if (!s_on || c != s_cpu || s_sp >= 4096) return;
    uint32_t k = child(s_cur, a);
    if (!k) return;
    s_stk[s_sp] = s_cur;
    s_t0[s_sp++] = now_ns();
    s_cur = k;
    s_nd[k].n++;
}
void ct_leave(CPU *c) {
    if (!s_on || c != s_cpu || s_sp <= 0) return;
    uint64_t t = now_ns();
    s_sp--;
    s_nd[s_cur].ns += t - s_t0[s_sp];
    s_cur = s_stk[s_sp];
}
static void dump(uint32_t k, int depth, const char *tag, uint64_t div) {
    if (k != s_root[0] && k != s_root[1]) {
        if (s_nd[k].ns / div < 20000) return;   /* (under 0.02 ms a step: left out) */
        rt_log("ct: %s %d %06x %.3f %.2f", tag, depth, s_nd[k].fn, s_nd[k].ns / 1e6 / div, (double)s_nd[k].n / div);
    }
    /* (children by time, most first) */
    uint32_t kids[4096]; int nk = 0;
    for (uint32_t c = s_nd[k].child; c && nk < 4096; c = s_nd[c].sib) kids[nk++] = c;
    for (int i = 1; i < nk; i++) { uint32_t x = kids[i]; int j = i; while (j > 0 && s_nd[kids[j - 1]].ns < s_nd[x].ns) { kids[j] = kids[j - 1]; j--; } kids[j] = x; }
    for (int i = 0; i < nk; i++) dump(kids[i], depth + 1, tag, div);
}
/* tasks.c, each step's start (after the decimation's choice) */
void ct_step(CPU *c, int fight, int drawn) {
    if (s_from == -1) {
        const char *e = getenv("IW_CALLTRACE");
        s_from = e ? atoi(e) : -2;
        s_n = e && strchr(e, ':') ? atoi(strchr(e, ':') + 1) : 20;
        if (s_from >= 0) {
            s_nd = calloc(CT_MAX, sizeof *s_nd);
            s_nn = 2; s_root[0] = 0; s_root[1] = 1;
        }
    }
    if (s_from < 0 || s_done) return;
    /* (the step before: its unwound calls closed at its end) */
    while (s_on && s_sp > 0) ct_leave(s_cpu);
    s_on = 0;
    if (!fight) return;
    s_fight_step++;
    if (s_fight_step >= s_from + s_n) {
        s_done = 1;
        rt_log("ct: steps traced: %d drawn, %d undrawn (from the fight's step %d)", s_steps[1], s_steps[0], s_from);
        if (s_steps[1]) dump(s_root[1], 0, "D", (uint64_t)s_steps[1]);
        if (s_steps[0]) dump(s_root[0], 0, "U", (uint64_t)s_steps[0]);
        return;
    }
    if (s_fight_step < s_from) return;
    s_cpu = c;
    s_cur = s_root[drawn ? 1 : 0];
    s_sp = 0;
    s_steps[drawn ? 1 : 0]++;
    s_on = 1;
}
#endif

#ifdef IW_DQPLAY_BUILD
/* (make armrep, build 206) IW_ARMGATE=from:n: the fight's steps from..from+n-1 measured by QEMU's iwcache plugin (the
   markers armrep_on / armrep_off, gs.c) on the game's thread: drawn steps (IW_ARMGATE_WHICH=1, the default), undrawn
   (0) or both (2); after them the process ends (the plugin reports at the exit). tools/prof/armgame.sh. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
void armrep_on(void);
void armrep_off(void);
void armgate_step(int fight, int drawn) {
    static int from = -1, n, which, k, done, counted[2];
    if (from == -1) {
        const char *e = getenv("IW_ARMGATE");
        from = e ? atoi(e) : -2;
        n = e && strchr(e, ':') ? atoi(strchr(e, ':') + 1) : 60;
        which = getenv("IW_ARMGATE_WHICH") ? atoi(getenv("IW_ARMGATE_WHICH")) : 1;
    }
    if (from < 0 || done) return;
    armrep_off();
    if (!fight) return;
    k++;
    if (k >= from + n) {
        done = 1;
        rt_log("armgate: measured %d drawn and %d undrawn steps of the fight (from its step %d)", counted[1], counted[0], from);
        fflush(NULL);
        exit(0);
    }
    if (k >= from && (which == 2 || which == drawn)) {
        counted[drawn ? 1 : 0]++;
        armrep_on();
    }
}
#endif

/* (build 226, PC) the callee-saved registers' elision checked (tools/iwrecomp/emit.py --cs-elide-check): at each restore
   the elision would leave out, c's copy of the register against its slot in the frame (w bytes: 8, or 16 with the
   upper half). A difference is a function the elision would get wrong: logged (the first 40, then a count every
   2^20 checks). */
#include <string.h>
static uint64_t s_csn, s_csbad;
void iw_cs_check(CPU *c, uint8_t *m, uint32_t fn, int r, uint32_t a, int w) {
    s_csn++;
    if (a + 16u > IW_RAM_SIZE)
        return;
    int bad = memcmp(&c->r[r], m + a, (size_t)w) != 0;
    if (bad) {
        s_csbad++;
        /* (each function and register once, whatever the count) */
        static uint32_t seen[4096];
        uint32_t key = fn << 5 | (uint32_t)r, h = (key * 0x9E3779B1u) >> 20;
        int fresh = 0;
        for (uint32_t k = 0; k < 4096; k++) {
            uint32_t *sl = &seen[(h + k) & 4095];
            if (*sl == key + 1) break;
            if (!*sl) { *sl = key + 1; fresh = 1; break; }
        }
        if (fresh || s_csbad <= 40) {
            uint32_t sv[4], cv[4];
            memcpy(sv, m + a, 16);
            memcpy(cv, &c->r[r], 16);
            rt_log("cs check: F_%08x r%d: c %08x %08x %08x %08x, slot %08x %08x %08x %08x (%d bytes, check %llu)", fn, r,
                   cv[0], cv[1], cv[2], cv[3], sv[0], sv[1], sv[2], sv[3], w, (unsigned long long)s_csn);
        }
    }
    if ((s_csn & ((1u << 20) - 1)) == 0)
        rt_log("cs check: %llu restores checked, %llu wrong", (unsigned long long)s_csn, (unsigned long long)s_csbad);
}
