/* The game's task list. Everything the game does in a step is a task: 0x140200 runs each task's function (+0x1c,
   called with the task in a0) in priority order (+0x18), once a step, from the list at 0x4acd58 (sentinel 0x4acd70,
   next at +0x28). iw_call hands each of those calls (from 0x14023c) to task_call, which keeps each function's time
   (IW_TASKS: the perf report's "tasks:" line, every 8th step timed) and, for tests (host), writes a hash of the fight's
   state each step (IW_STEP_HASH=file) and leaves out chosen tasks every other step (IW_TASK_SKIP=hex,hex,...;
   IW_TASK_SKIP_EVERY=n: n-1 steps in n left out). */
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "rt.h"
#include "trace.h"
#include "pc_debug.h"
#include "target.h"

/* ---- the render decimation (IW_DECIMATE=1, the default; 0: off). The game's logic takes one step per picture, 60
   a second on the PS2; on the Vita a fight's picture takes 3-4 refreshes to draw, so the fight ran at a quarter to a
   third of its speed. Each step's tasks come in two bands: the draw tasks (priorities 0x3000-0x3fff: "[BTL] PRE
   DRAW", "BG DRAW", "[PLY] DRAW", "[PLY] SHDW DRAW", "FIX DRAW", ...; three quarters of the game thread's time on
   the Vita, the skinning among them) and the logic after them ("[PLY] MAIN", "[CAM] MAIN", "AR UPDATE", ...). In a
   fight (the battle's player blocks there), a step the game starts behind its 60-a-second clock leaves the draw
   band out (all but tasks named MAIN), so nothing is drawn and the step takes a few milliseconds, and its vertical
   blank comes as soon as it is done (kernel.c's catch-up): the logic keeps 60 steps a second, the screen shows the
   pictures of the steps that were drawn. At most IW_DECIMATE_MAX (5) steps in a row are left undrawn. ---- */
int g_dec_active;                         /* (kernel.c, gs.c) a fight being decimated */
int g_in_fight;                           /* (tests) a fight on */
int g_dec_step_draw = 1;                  /* (tests, hw.c) this step draws */
extern volatile int g_dec_drop;           /* (hw.c) an undrawn step's transfers ended at once, not drawn: its
                                             own and its flip's (the vertical blank handler's copy of the picture into
                                             the displayed buffer, and the clear of the other one in some scenes) */
uint32_t g_cur_task;                      /* (tests) the task running */
volatile uint32_t g_dec_drawn, g_dec_undrawn;
volatile uint32_t g_md_dropped, g_md_drawn, g_md_even, g_md_waits;   /* (the perf report) character select's steps dropped / drawn */
int g_menu_async;                             /* (gs.c) character select's transfers ending at once */
volatile uint32_t g_ma_steps;                 /* (the perf report) its steps so */
static uint32_t s_md_scene_step, s_ss_scene_step;
static int s_ma_drop;                         /* character select's step decimated: its transfers dropped */              /* the last step its "# MODEL #" task ran */
static int s_dec_on = -1, s_dec_max = 5, s_step_draw = 1, s_dec_run, s_dec_async = 1, s_dec_waited;
void gs_dec_frame_end(void);
void gs_dec_hybrid(int on);
uint32_t gs_dq_mark(void);
int gs_dq_reached(uint32_t mark);
void gs_dq_wait(uint32_t mark);
int gs_dq_shadow(uint32_t mark);
int gs_dq_progress(uint32_t start, uint32_t mark);
static uint32_t s_dec_start, s_dec_start_next;   /* the draw queue where the last drawn picture begins */
static int s_dec_frac = -1;
static uint32_t s_dec_mark;               /* the draw queue's end after the last drawn step's picture */
static uint32_t s_dec_mark0;              /* and after the one before it (two pictures in flight: IW_DEC_SHADOW) */
static int s_dec_shadow = -1;
static uint32_t s_gap_hist[8], s_why_busy, s_why_behind, s_why_gap, s_lat_n;   /* (the report's) */
static uint64_t s_lat_us, s_dec_t_drawn;
static int s_dec_reached_seen = 1;
static uint64_t s_st_t0, s_st_tend, s_st_len[2], s_st_work[2];   /* (step timing: undrawn [0], drawn [1]) */
static uint64_t s_st_idle[2], s_st_other[2], s_st_dqw[2], s_st_idle0, s_st_other0, s_st_dqw_cur;
static uint32_t s_st_cost[2];   /* (build 208: a step's tasks less its waits for the draw thread, averaged: us) */
static int s_even_gap = -1;     /* (IW_DEC_EVEN: the undrawn steps between drawn ones now) */
static uint32_t s_even_miss, s_even_changes, s_even_hist[4];
extern volatile uint64_t g_ee_idle_total_us, g_ee_other_us;   /* (kernel.c) the EE idle, the game's other threads */
static uint32_t s_st_n[2];
/* (build 242) the game thread's A/B by steps: IW_AB_STEP=<name> runs a native replacement's two ways step by step in
   turn (g_ab_step: 1 the recompiled code), the steps' tasks' time kept apart for each half (drawn and undrawn), in
   the decimation's report. Names: skel (hle_skel.c), skinpf (build 244, hle_skin.c: the vertices' prefetch distance). */
volatile int g_ab_step;
int g_ab_step_on = -1;   /* (the feature's number: 1 skel; 0 none) */
static uint64_t s_ab_w[2][2];
void hle_skin_ab_report(void);   /* (hle_skin.c, IW_AB_STEP=skinpf) */
static uint32_t s_ab_n[2][2];
static volatile int s_dec_async_now;
static int s_dec_prev_draw;
extern volatile uint32_t g_ab_mask;
int kernel_dec_step_start(int active);   /* kernel.c: steps the game is behind its clock as this one starts */

#define TASK_HEAD 0x4acd58u
/* (1024: the game has ~190 task functions by the time a fight begins - the boot, the logos, the title, the menus,
   character select - and with 128 the table was full before the fight's later tasks came: "FIX PREDRAW" / "FIX
   DRAW" / "FIX POSTDRAW" (0x243090 / 0x243030 / 0x242f80: the fight's HUD, priority 3a00-3af0) had no entry, so
   they were neither timed (the tasks line never showed them) nor left out of undrawn steps: the HUD's sprites built
   and their transfers kicked, scanned and dropped in every step, ~2 ms of each on the Vita (r167a: an undrawn
   step's tasks 7.2 ms, 4.7 of them the tasks the line listed; host callgrind: FIX DRAW 18% of the game thread, as
   much as the players' update). With them left out an undrawn step is that much shorter: at 60 steps a second
   every millisecond of it is ~3 more pictures. Host check (IW_TASK_SKIP=those nine IW_TASK_SKIP_EVERY=3
   IW_TASK_SKIP_FROM=4500 against a run with them every step, the two begun alike, IW_STEP_HASH_ALL): the players'
   blocks the same at every one of 7000 steps. The whole band left out the same way parts them from the next step:
   the camera the drawn steps' PRE DRAW computes, as the decimation has always had it.) */
#define TS_N 1024
typedef struct { uint32_t fn, prio, calls, timed; uint64_t us; char name[16]; int8_t skippable; } TaskStat;
static TaskStat s_ts[TS_N];
volatile uint32_t g_task_untracked;   /* (the tasks line: calls of tasks the table had no room for) */
volatile uint32_t g_task_steps;
static int s_on = -1, s_timing;
static uint32_t s_skip[32];
static int s_nskip, s_skip_every = 2, s_skip_band;
static uint32_t s_skip_from;
static FILE *s_hash;

static inline uint32_t gw(const uint8_t *m, uint32_t a) {
    uint32_t v;
    memcpy(&v, m + (a & (IW_RAM_SIZE - 1)), 4);
    return v;
}

static TaskStat *ts_get(uint32_t fn) {
    uint32_t h = (fn >> 3) * 2654435761u;
    for (int i = 0; i < TS_N; i++) {
        TaskStat *t = &s_ts[(h + i) & (TS_N - 1)];
        if (t->fn == fn) return t;
        if (!t->fn) { t->fn = fn; return t; }
    }
    return NULL;
}

static void tasks_init(void) {
    const char *e = getenv("IW_TASKS");
    s_on = e ? atoi(e) : 1;
    e = getenv("IW_DECIMATE");
    s_dec_on = e ? atoi(e) != 0 : 1;
    e = getenv("IW_DECIMATE_ASYNC");
    s_dec_async = e ? atoi(e) != 0 : 1;
    e = getenv("IW_DECIMATE_MAX");
    if (e) s_dec_max = atoi(e) > 0 ? atoi(e) : 1;
    rt_log("tasks: render decimation %s%s", s_dec_on ? "on (a fight's steps behind the clock leave their draw tasks out)" : "off (IW_DECIMATE=0)",
           s_dec_on && s_dec_async ? ", async (the game goes on while the draw thread draws)" : "");
#ifndef PLATFORM_VITA
    e = getenv("IW_STEP_HASH");
    if (e && *e) s_hash = fopen(e, "w");
    e = getenv("IW_TASK_SKIP");
    if (e && !strcmp(e, "band")) { s_skip_band = 1; e = NULL; }   /* (all an undrawn step leaves out) */
    for (const char *p = e; p && *p && s_nskip < 32;) {
        s_skip[s_nskip++] = (uint32_t)strtoul(p, (char **)&p, 16);
        while (*p == ',' || *p == ' ') p++;
    }
    e = getenv("IW_TASK_SKIP_FROM");   /* (from that step on: two runs alike till then) */
    if (e) s_skip_from = (uint32_t)strtoul(e, NULL, 10);
    e = getenv("IW_TASK_SKIP_EVERY");
    if (e) s_skip_every = atoi(e) > 1 ? atoi(e) : 2;
    if (s_nskip) rt_log("tasks: %d task function(s) left out %d steps in %d (IW_TASK_SKIP)", s_nskip, s_skip_every - 1, s_skip_every);
#endif
}

/* (host tests) the fight's state: the players' blocks (battle work at gp-0x7380: count at +0x8b68, 0x20d0 bytes each
   from +0x800) */
static void step_hash(const uint8_t *m, uint32_t gp) {
    uint32_t base = gw(m, gp - 0x7380u);
    if (!base || base >= IW_RAM_SIZE) return;
    int32_t n = (int32_t)gw(m, base + 0x8b68u);
    if (n < 1 || n > 4) return;
    fprintf(s_hash, "%u", g_task_steps);
    for (int p = 0; p < n; p++) {
        const uint8_t *b = m + base + 0x800u + (uint32_t)p * 0x20d0u;
        uint64_t h = 1469598103934665603ull;
        for (uint32_t i = 0; i < 0x20d0u; i++) h = (h ^ b[i]) * 1099511628211ull;
        fprintf(s_hash, " %016llx", (unsigned long long)h);
    }
    {   /* (IW_STEP_HASH_ALL=1: every 64 KB of main memory from 0x400000 too, to see where two runs part) */
        static int all = -1;
        if (all < 0) all = getenv("IW_STEP_HASH_ALL") && atoi(getenv("IW_STEP_HASH_ALL"));
        if (all)
            for (uint32_t a = 0x400000u; a < IW_RAM_SIZE; a += 0x10000u) {
                uint64_t h = 1469598103934665603ull, w;
                for (uint32_t i = 0; i < 0x10000u; i += 8) { memcpy(&w, m + a + i, 8); h = (h ^ w) * 1099511628211ull; h ^= h >> 29; }
                fprintf(s_hash, " %08x", (uint32_t)(h ^ (h >> 32)));
            }
    }
    fputc('\n', s_hash);
}

/* (host tests) IW_TASK_WRITES=n: n steps into the fight (players' blocks there), what each task writes in main memory
   that step and the next (runs of written words, gaps under 256 bytes merged): which tasks only draw */
#ifndef PLATFORM_VITA
static int s_wr_at = -1, s_wr_left;
static uint32_t s_fight_steps;
static uint8_t *s_wr_snap;
static void writes_report(const uint8_t *m, uint32_t fn, const char *name, uint32_t node) {
    char buf[1400];
    int o = snprintf(buf, sizeof buf, "writes %x %s (prio %x):", fn, name, gw(m, node + 0x18u));
    uint32_t a = 0, total = 0, runs = 0;
    while (a < IW_RAM_SIZE) {
        if (memcmp(m + a, s_wr_snap + a, 4) == 0) { a += 4; continue; }
        uint32_t b = a, last = a;
        for (; b < IW_RAM_SIZE && b < last + 256; b += 4)
            if (memcmp(m + b, s_wr_snap + b, 4) != 0) { last = b; total += 4; }
        runs++;
        if (o < (int)sizeof buf - 40) o += snprintf(buf + o, sizeof buf - o, " %x+%x", a, last + 4 - a);
        a = last + 4;
    }
    rt_log("%s  (%u bytes in %u runs)", buf, total, runs);
}
#endif

/* (host tests) IW_SHADOW=n: from n steps into the fight, every 97th step is run twice: first with its draw tasks
   (priorities 0x3000-0x3fff) left out, main memory kept, then put back as it was and run as usual; at its end the two
   are compared, outside the guest stack: what the draw tasks' absence changed (theirs, and anything the later tasks
   made of it) */
#ifndef PLATFORM_VITA
static int s_sh_at = -1, s_sh_pending;
static uint8_t *s_sh_snap, *s_sh_b;
static void shadow_compare(const uint8_t *m) {
    char buf[2000];
    int o = snprintf(buf, sizeof buf, "shadow: step %u, differences:", s_fight_steps);
    uint32_t a = 0, total = 0, runs = 0;
    uint32_t bucket[32] = {0};
    while (a < 0x1ff0000u) {
        if (memcmp(m + a, s_sh_b + a, 4) == 0) { a += 4; continue; }
        uint32_t b = a, last = a;
        for (; b < 0x1ff0000u && b < last + 64; b += 4)
            if (memcmp(m + b, s_sh_b + b, 4) != 0) { last = b; total += 4; bucket[b >> 20]++; }
        runs++;
        if (o < (int)sizeof buf - 40 && !(a >= 0x5d9700u && a < 0x800000u))
            o += snprintf(buf + o, sizeof buf - o, " %x+%x", a, last + 4 - a);
        a = last + 4;
    }
    rt_log("%s  (%u bytes in %u runs; the packet area 0x5d9700-0x800000 not listed)", buf, total, runs);
    {   /* the values, A (with the draw tasks) / B (without), of short runs in the game's object areas */
        int shown = 0;
        for (a = 0x520000u; a < 0x8c0000u && shown < 14; a += 4) {
            if ((a >= 0x5d9700u && a < 0x8a0000u) || (a >= 0x52e000u && a < 0x53a000u) || (a >= 0x5501f0u && a < 0x550230u) ||
                memcmp(m + a, s_sh_b + a, 4) == 0) continue;
            uint32_t e = a;
            while (e < a + 0x20 && memcmp(m + e, s_sh_b + e, 4) != 0) e += 4;
            o = snprintf(buf, sizeof buf, "shadow:   %x:", a);
            for (uint32_t w = a & ~15u; w < ((e + 15) & ~15u) && o < 1800; w += 4) {
                uint32_t va, vb; float fa, fb;
                memcpy(&va, m + w, 4); memcpy(&vb, s_sh_b + w, 4); memcpy(&fa, &va, 4); memcpy(&fb, &vb, 4);
                o += snprintf(buf + o, sizeof buf - o, " [%x] %08x/%08x (%g/%g)", w & 0xff, va, vb, fa, fb);
            }
            rt_log("%s", buf);
            shown++;
            a = (e + 15) & ~15u;
        }
    }
    {   /* (IW_SHADOW_VALS=lo-hi in hex: the differing words there, with / without the tasks left out) */
        const char *e = getenv("IW_SHADOW_VALS");
        if (e) {
            char *q;
            uint32_t lo = (uint32_t)strtoul(e, &q, 16), hi = *q ? (uint32_t)strtoul(q + 1, NULL, 16) : lo + 0x100u;
            o = snprintf(buf, sizeof buf, "shadow: vals:");
            for (a = lo & ~3u; a < hi && a < IW_RAM_SIZE && o < 1900; a += 4) {
                uint32_t va, vb;
                memcpy(&va, m + a, 4); memcpy(&vb, s_sh_b + a, 4);
                if (va != vb) o += snprintf(buf + o, sizeof buf - o, " %x:%08x/%08x", a, va, vb);
            }
            rt_log("%s", buf);
        }
    }
    o = snprintf(buf, sizeof buf, "shadow: words by MB:");
    for (int i = 0; i < 32; i++) if (bucket[i]) o += snprintf(buf + o, sizeof buf - o, " %x:%u", i, bucket[i]);
    rt_log("%s", buf);
}
static void shadow_pass(CPU *c, uint8_t *m) {
    static CPU c0;
    if (!s_sh_snap) { s_sh_snap = malloc(IW_RAM_SIZE); s_sh_b = malloc(IW_RAM_SIZE); }
    memcpy(s_sh_snap, m, IW_RAM_SIZE);
    memcpy(&c0, c, sizeof c0);
    for (uint32_t n = gw(m, TASK_HEAD); n != 0x4acd70u; n = gw(m, n + 0x28u)) {
        uint32_t fn = gw(m, n + 0x1cu), prio = gw(m, n + 0x18u);
        if ((int32_t)fn <= 0) continue;
        {   /* (IW_SHADOW_ONLY=hex,hex,...: only those tasks left out, to see what each one's absence changes) */
            static int n_ = -1;
            static uint32_t only[16];
            if (n_ < 0) {
                n_ = 0;
                for (const char *e = getenv("IW_SHADOW_ONLY"); e && *e && n_ < 16;) {
                    only[n_++] = (uint32_t)strtoul(e, (char **)&e, 16);
                    while (*e == ',' || *e == ' ') e++;
                }
            }
            int skip = n_ ? 0 : (prio >= 0x3000u && prio < 0x4000u);
            for (int k = 0; k < n_; k++) skip |= only[k] == fn;
            if (skip) continue;
        }
        GuestFn g = guest_fn(fn);
        if (!g) continue;
        c->r[4].w[0] = n; c->r[4].w[1] = 0;
        c->r[31].w[0] = 0x140244u; c->r[31].w[1] = 0;
        g(c, m);
    }
    memcpy(s_sh_b, m, IW_RAM_SIZE);
    memcpy(m, s_sh_snap, IW_RAM_SIZE);
    memcpy(c, &c0, sizeof c0);
    s_sh_pending = 1;
}
#endif

/* (kernel.c's timer thread) the step under way is undrawn and the draw thread is done with the last picture: the
   next step may begin at once to be drawn (its blank given up to a step early: no idle draw thread till the next
   due blank) */
int ux_fight_even(void);   /* (ux.c) */
uint32_t tasks_dec_mark(void) { return s_dec_mark; }   /* (build 247: kernel.c's timer, woken by the draw thread there) */
int dec_draw_ready(void) {
    return g_dec_active && s_dec_async_now && !s_step_draw && gs_dq_reached(s_dec_mark);   /* (not s_dec_mark0: the
                                             mirror's copy is cheaper the further the draw thread is) */
}

/* a draw-band task that an undrawn step leaves out (not one named MAIN).
   (build 260) Nor "WAVE AFTERDRAW" (0x1d1210): the screen's distortion waves and ring shockwaves (Frieza's Death
   Ball, the planets destroyed, some ultimates) share one packet that copies the screen into a texture, made once a
   step by the first wave drawn (Effect_CaptureScreenIfNeeded 0x1efbb0 / Effect_RenderDistortionWave 0x1edeb0, through
   0x129840) in the step's packet buffer, its place kept at *(gp-0x7f28)+0x70 and sent again by each wave
   (Effect_RenderRingShockwaveExpanding 0x1ef100: a normal transfer of its 6 quadwords to VIF1); WAVE AFTERDRAW puts
   the place back to 0 at the step's end. "WAVE MAIN" (0x1d1250) draws waves too and runs in every step: an undrawn
   step made the packet and left the place set, the next step's packets were built over it, and the next drawn
   step's waves sent what lay there (a matrix's floats) to VIF1 as its commands: an MPG of vertex floats, programs
   called that were never uploaded, the GS given floats as its registers, frames 4032 pixels wide: the screen black
   and the Vita out of video memory (players' crash C2-12828-1). Reproduced on the PC: Dragon Mission's Goku vs Frieza
   (IW_DM_FORCE=36, IW_CHEATS=p2_health=onehit). */
#define WAVE_AFTERDRAW 0x1d1210u
static int task_skippable(const uint8_t *m, uint32_t fn, uint32_t node) {
    TaskStat *t = ts_get(fn);
    if (IW_UNLIKELY(!t)) {   /* (no room in the table: worked out each time, never taken for one that is not) */
        char nm[16];
        memcpy(nm, m + (node & (IW_RAM_SIZE - 1)), 15);
        nm[15] = 0;
        uint32_t prio = gw(m, node + 0x18u);
        g_task_untracked++;
        return prio >= 0x3000u && prio < 0x4000u && !strstr(nm, "MAIN") && fn != WAVE_AFTERDRAW;
    }
    if (!t->skippable) {
        char nm[16];
        memcpy(nm, m + (node & (IW_RAM_SIZE - 1)), 15);
        nm[15] = 0;
        uint32_t prio = gw(m, node + 0x18u);
        t->skippable = prio >= 0x3000u && prio < 0x4000u && !strstr(nm, "MAIN") && fn != WAVE_AFTERDRAW ? 1 : -1;
    }
    return t->skippable > 0;
}

/* (a fight: the battle work's player blocks, as step_hash) */
static int in_fight(const uint8_t *m, uint32_t gp) {
    uint32_t base = gw(m, gp - 0x7380u);
    if (!base || base >= IW_RAM_SIZE) return 0;
    int32_t n = (int32_t)gw(m, base + 0x8b68u);
    return n >= 2 && n <= 4;
}

/* ---- The boot's loading picture left out. The transition task ("# FADE #", 0x27d360) draws the loading picture
   (Transition_UpdateFloatingSpriteEffect_ 0x27b450: the Korin tower, Goku climbing) once the screen has stayed
   covered 20 steps while the game loads, fading it in. The boot's first load (BOOT UP's 0x2b7e20) ends just past
   that here, so the picture faded in for a third of a second and was cut off: a flash before the first logo. Until
   the logos' task first runs it is not drawn (the screen stays black, as it is between the logos); every load
   after that has it as before. ---- */
static int s_logos_seen;
void __real_F_0027b450(CPU *restrict c, uint8_t *restrict m);
void __wrap_F_0027b450(CPU *restrict c, uint8_t *restrict m) {
    if (s_logos_seen)
        __real_F_0027b450(c, m);
}

/* ---- The start, quicker (build 194).
   - The dark start runs fast: from the game's first step until its first logo the screen is black while the game
     starts up (its first load, the memory card's check, its fades: 160 steps, 2.7 s at the video rate). There the
     vertical blank that ends a step comes as soon as the game waits for it (kernel.c's timer thread) and those
     steps' pictures are not drawn (gs.c's picture skip; nothing but black in them): the logos come as soon as the
     game is ready for them. IW_START_FAST=0: at the video rate. At most 8 s.
   - (build 255) Cross or START skips one piece of the start at a time, as the Tenkaichi 3 port does (pad.c:
     intro_pad); the title's own intro (the fighters coming in) always plays:
     a logo or notice ("# LOGO #", Splash_Update 0x2c50f0, its work at node+0x30: state +0x44, 1 fading in, 2 shown,
     3 fading out, 4 done; the logo +0x48, its alpha +0x4c (0 to 1) and alpha step +0x50 (host: 1/60 or 1/50 a
     step, set from the logo's table entry when it starts; fading out the same, negative); their count at
     *(node+0x30)+0x10; the table at 0x47cb50, whose first word lets START end a logo: none has it in this version)
     fades out from where it is at twice its own fade's speed, then the next one comes as usual;
     the opening movie ("# OPENING #" 0x2df060): START given to the game (its own skip) every other read while it
     runs, as the game's own START does; the title comes next as after the movie, its intro played.
     (build 194-254: one press skipped the logos, the movie and the title's intro together, the steps between them
     fast and black.)
   - The opening movie later (the title left alone plays it again): Cross skips it as START does.
   - "start:" lines in the log: the milestones in ms after the launch (the Vita's process clock).
   IW_INTRO_SKIP=0: none of the skipping. ---- */
volatile int g_start_fast;          /* (kernel.c, gs.c) the dark start's steps fast */
static int s_title_seen;            /* the title's "Press Start" screen came up once */
static uint32_t s_open_step;        /* the last step the opening movie ran */
static uint32_t s_logo_step;        /* the last step the logos' task ran */
static int s_logo_press;            /* Cross or START pressed while a logo shows (intro_pad, for intro_task) */
static int s_skip_on = -1;
uint64_t g_launch_us;               /* (plat_*.c) when the process began, plat_time_us's clock */
void rt_start_mark(const char *what) {
    rt_log("start: %s at %u ms after the launch (step %u)", what, (unsigned)((plat_time_us() - g_launch_us) / 1000u), g_task_steps);
}
/* the logo on the screen fades out now, at twice its fade's speed (once a logo) */
static void intro_logo_fade(uint8_t *m, uint32_t node) {
    static uint32_t sped = ~0u;   /* (the logo already sped up) */
    uint32_t st = gw(m, node + 0x44u), logo = gw(m, node + 0x48u);
    if (st < 1 || st > 3 || (st == 3 && logo == sped))
        return;
    float d;
    memcpy(&d, m + ((node + 0x50u) & (IW_RAM_SIZE - 1u)), 4);
    d = d != d || fabsf(d) < 0.004f || fabsf(d) > 0.5f ? -1.0f / 30.0f : -2.0f * fabsf(d);   /* (none sensible: half a second) */
    uint32_t three = 3;
    memcpy(m + ((node + 0x50u) & (IW_RAM_SIZE - 1u)), &d, 4);
    memcpy(m + ((node + 0x44u) & (IW_RAM_SIZE - 1u)), &three, 4);
    sped = logo;
    char what[64];
    snprintf(what, sizeof what, "logo %u fading out (Cross or START)", logo);
    rt_start_mark(what);
}
static void intro_task(uint8_t *m, uint32_t target, uint32_t node) {
    switch (target) {
    case 0x2c50f0u:   /* (the logos) */
#ifndef PLATFORM_VITA
        if (getenv("IW_LOGO_TRACE")) {
            float a, d;
            memcpy(&a, m + ((node + 0x4cu) & (IW_RAM_SIZE - 1u)), 4);
            memcpy(&d, m + ((node + 0x50u) & (IW_RAM_SIZE - 1u)), 4);
            rt_log("logo trace: step %u state %u logo %u alpha %.4f d %.4f", g_task_steps, gw(m, node + 0x44u),
                   gw(m, node + 0x48u), a, d);
        }
#endif
        if (s_logo_press) {
            s_logo_press = 0;
            intro_logo_fade(m, node);
        }
        s_logo_step = g_task_steps;
        break;
    case 0x2df060u:   /* (the opening movie) */
        if (!s_open_step || g_task_steps - s_open_step > 60u)
            rt_start_mark("the opening movie");
        s_open_step = g_task_steps;
        break;
    case 0x2da630u:   /* (the title's intro) */
        {
            static uint32_t last;
            if (!last || g_task_steps - last > 60u)
                rt_start_mark("the title's intro");
            last = g_task_steps;
        }
        break;
    case 0x2da2e0u:   /* (the title's "Press Start") */
        if (!s_title_seen) {
            s_title_seen = 1;
            rt_start_mark("the title's Press Start");
        }
        break;
    }
}
/* (pad.c, each read of the pad: the Vita's buttons, active high, the PS2's order: START 0x0800, Cross 0x0040) */
uint32_t intro_pad(uint32_t b) {
    if (s_skip_on < 0)
        s_skip_on = !(getenv("IW_INTRO_SKIP") && atoi(getenv("IW_INTRO_SKIP")) == 0);
    static uint32_t last;
    static int give, open_skip;
    uint32_t pressed = b & ~last;
    last = b;
    if (!s_skip_on)
        return b;
    /* (the logos ran in this step or the last; the movie in this one) */
    int logo = s_logo_step && g_task_steps - s_logo_step <= 1u;
    int opening = s_open_step && s_open_step == g_task_steps;
    if (pressed & 0x0840u) {
        if (logo)
            s_logo_press = 1;
        else if (opening && !open_skip) {
            open_skip = 1;
            rt_start_mark("the opening movie skipped (Cross or START)");
        }
    }
    if (!opening)
        open_skip = 0;
    if (open_skip) {
        give ^= 1;   /* (START every other read: each a new press) */
        b = give ? (b | 0x0800u) : (b & ~0x0800u);
    }
    return b;
}
static uint64_t s_fast_t0;   /* (when the dark start's fast steps began: at most 8 s of them) */
static void start_fast_step(uint32_t target) {
    if (target == 0x2c5450u || target == 0x2c50f0u) {   /* ("# LOGO #") */
        s_logos_seen = 1;
        if (g_start_fast) {
            g_start_fast = 0;
            rt_start_mark("the dark start's fast steps end");
        }
        rt_start_mark("the first logo");
    } else if (g_task_steps == 1u && !g_start_fast) {
        static int fast = -1;
        if (fast < 0) {
            fast = !(getenv("IW_START_FAST") && atoi(getenv("IW_START_FAST")) == 0);
            rt_start_mark(fast ? "the game's first step, its dark start fast (IW_START_FAST=0: not)" : "the game's first step");
            s_fast_t0 = rt_now_us();
        }
        g_start_fast = fast;
    } else if (g_start_fast && (g_task_steps > 20000u || rt_now_us() - s_fast_t0 > 8000000u)) {
        g_start_fast = 0;
        rt_start_mark("no logo after 8 s: the fast steps end");
    }
}

/* ---- Character select's fighters slid out of the wider screen (build 194). A chosen fighter's model slides away
   (Menu_CharPreview_Draw, "# MODEL #" 0x2be530; its work at *(node+0x30): the state +0xb0, 4 sliding out, 2 sliding
   back in, the slide +0xb8, 0 to 20 at 2 a step (gp-0x7614's rate), the side +0xb2, 0 left): at 20 the 4:3 picture
   has it out of sight, but the 16:9 one shows more at its sides (wide.c) and the left one's back foot stayed there,
   at the screen's edge, until stage select. In 16:9 the slide goes on to 32 at the same speed, and one coming back
   starts from 32. ---- */
extern int iw_wide_now(void);
static void model_slide_wide(uint8_t *m, uint32_t node) {
    if (!iw_wide_now())   /* (build 232: not with the menus in 4:3, ux.c) */
        return;
    uint32_t w = gw(m, node + 0x30u) & (IW_RAM_SIZE - 1u);
    if (!w)
        return;
    uint16_t st;
    float off, rate;
    memcpy(&st, m + w + 0xb0u, 2);
    memcpy(&off, m + w + 0xb8u, 4);
    memcpy(&rate, m + ((IW_GP - 0x7614u) & (IW_RAM_SIZE - 1u)), 4);
    if (!(rate > 0.0f && rate < 8.0f))
        rate = 1.0f;
    if (st == 4 && off >= 20.0f && off < 32.0f)
        off = off + 2.0f * rate < 32.0f ? off + 2.0f * rate : 32.0f;
    else if (st == 2 && off == 20.0f)
        off = 32.0f;
    else
        return;
    memcpy(m + w + 0xb8u, &off, 4);
}

void hle_skin_sync(void);
void GsVu1_SkaReset(void);
void gs_fight_end_sync(void);
void gs_frame_stamp(uint64_t us);
uint64_t kernel_dec_nominal_us(void);
extern void ctrl_lines_patch(uint8_t *m);
volatile uint32_t g_task_cur;   /* (ux.c) the task being run */
void ux_step(uint8_t *m, int fight);              /* (ux.c) */
void ux_task_start(uint8_t *m, uint32_t target);
void GsGpu_MemInfo(char *buf, int n);   /* (gs_gles.c: the GPU's memory left, for the planet scene's log line) */
void task_call(CPU *c, uint8_t *m, uint32_t target, GuestFn f) {
    if (IW_UNLIKELY(s_on < 0)) tasks_init();
    g_task_cur = target;
    ux_task_start(m, target);   /* (ux.c: the fight's popups) */
    uint32_t node = c->r[4].w[0];
    if (node == gw(m, TASK_HEAD)) {   /* a new step */
        if (s_hash) step_hash(m, c->r[28].w[0]);
#ifdef IW_PC_DEBUG
        {   /* (IW_RAM_DUMP=step,step,...: main memory at those steps' starts, ram_<step>.bin, to compare two runs) */
            static int n_ = -1;
            static uint32_t at[16];
            if (n_ < 0) {
                n_ = 0;
                for (const char *e = getenv("IW_RAM_DUMP"); e && *e && n_ < 16;) {
                    at[n_++] = (uint32_t)strtoul(e, (char **)&e, 10);
                    while (*e == ',' || *e == ' ') e++;
                }
            }
            for (int k = 0; k < n_; k++)
                if (at[k] == g_task_steps) {
                    char fn_[64];
                    snprintf(fn_, sizeof fn_, "ram_%u.bin", g_task_steps);
                    FILE *f_ = fopen(fn_, "wb");
                    if (f_) { fwrite(m, 1, IW_RAM_SIZE, f_); fclose(f_); }
                    rt_log("tasks: memory written to %s (gp %x, battle work %x)", fn_, c->r[28].w[0], gw(m, c->r[28].w[0] - 0x7380u));
                }
        }
#endif
#ifdef IW_PC_DEBUG
        if (s_wr_at < 0) s_wr_at = getenv("IW_TASK_WRITES") ? atoi(getenv("IW_TASK_WRITES")) : 0;
        if (s_wr_at > 0) {
            uint32_t gp = c->r[28].w[0], base = gw(m, gp - 0x7380u);
            int32_t np = base && base < IW_RAM_SIZE ? (int32_t)gw(m, base + 0x8b68u) : 0;
            if (np >= 2 && np <= 4) s_fight_steps++;
            if (s_fight_steps == (uint32_t)s_wr_at) { s_wr_left = 2; rt_log("writes: step %u of the fight", s_fight_steps); }
            else if (s_wr_left) s_wr_left--;
        }
        if (s_sh_at < 0) {
            s_sh_at = getenv("IW_SHADOW") ? atoi(getenv("IW_SHADOW")) : 0;
            if (s_sh_at > 0 && s_wr_at <= 0) s_wr_at = 1000000000;   /* (the fight's steps counted) */
        }
        static uint32_t sh_last;
        if (s_sh_at > 0 && s_fight_steps >= (uint32_t)s_sh_at && (s_fight_steps - s_sh_at) % 97 == 0 && sh_last != s_fight_steps) {
            sh_last = s_fight_steps;
            GuestFn g0 = f;
            shadow_pass(c, m);
            (void)g0;
        }
#endif
        {   /* (the decimation's report: each step's length and its tasks' part, drawn and undrawn apart) */
            uint64_t now = rt_now_us();
            uint64_t idle = g_ee_idle_total_us, other = g_ee_other_us;
            if (s_st_t0 && g_dec_active) {
                int k = s_step_draw ? 1 : 0;
                s_st_len[k] += now - s_st_t0;
                s_st_work[k] += s_st_tend - s_st_t0;
                s_st_idle[k] += idle - s_st_idle0;
                s_st_other[k] += other - s_st_other0;
                s_st_dqw[k] += s_st_dqw_cur;
                s_st_n[k]++;
                uint64_t w = s_st_tend - s_st_t0;
                if (g_ab_step_on > 0) {
                    s_ab_w[g_ab_step][k] += w;
                    s_ab_n[g_ab_step][k]++;
                }
                uint32_t c = (uint32_t)(w > s_st_dqw_cur ? w - s_st_dqw_cur : 0);
                if (c > 200000u) c = 200000u;
                s_st_cost[k] = s_st_cost[k] ? (s_st_cost[k] * 15u + c) / 16u : c;
            }
            if (IW_UNLIKELY(g_ab_step_on < 0)) {
                const char *e = getenv("IW_AB_STEP");
                g_ab_step_on = !e ? 0 : !strcmp(e, "skel") ? 1 : !strcmp(e, "skinpf") ? 2 : 0;
                if (g_ab_step_on == 1) rt_log("A/B by steps: %s, the recompiled code every other step", e);
                if (g_ab_step_on == 2) rt_log("A/B by steps: %s, the skinning's prefetch distance IW_SKIN_PF_B every other step", e);
            }
            if (g_ab_step_on > 0) g_ab_step ^= 1;
            s_st_t0 = now;
            s_st_tend = now;
            s_st_idle0 = idle;
            s_st_other0 = other;
            s_st_dqw_cur = 0;
        }
        g_task_steps++;
        s_timing = s_on && !(g_task_steps & 7);
        {   /* the decimation's choice for this step */
            g_in_fight = in_fight(m, c->r[28].w[0]);
            ux_step(m, g_in_fight);   /* (ux.c: the menus' 4:3, Unlock All) */
            int active = s_dec_on && g_in_fight;
            int async = active && s_dec_async && !(g_ab_mask & 8192u);   /* (IW_AB=dasync: sync every other period) */
            if (active || g_dec_active)
                gs_dec_frame_end();   /* (the last drawn step's picture ends here) */
            if (s_dec_prev_draw || (active && !g_dec_active)) {
                s_dec_mark0 = active && !g_dec_active ? gs_dq_mark() : s_dec_mark;
                s_dec_mark = gs_dq_mark();   /* (the draw thread is done with that picture once past here) */
                s_dec_start = active && !g_dec_active ? s_dec_mark : s_dec_start_next;
            }
            if (s_dec_frac < 0)   /* (IW_DEC_SHADOW_FRAC: how far into the last picture the draw thread must be, /1000) */
                s_dec_frac = getenv("IW_DEC_SHADOW_FRAC") ? atoi(getenv("IW_DEC_SHADOW_FRAC")) : 500;
            if (s_dec_shadow < 0)
                s_dec_shadow = !(getenv("IW_DEC_SHADOW") && atoi(getenv("IW_DEC_SHADOW")) == 0);
            int behind = kernel_dec_step_start(active);
            if (g_dec_active && !active) {
                hle_skin_sync();            /* (build 217: the skinning's groups left done too) */
                gs_dq_wait(gs_dq_mark());   /* (the decimation ends: the draw thread done with what it referenced) */
                {   /* (build 218: the skinned strips' arena's places forgotten, the draw thread and the skinning idle) */
                    GsVu1_SkaReset();
                }
                g_rb_trx.active = 0;        /* (hw.c's notes of the reads back's setting, kept in a fight only) */
                g_rb_trx.seq = 0;
                if (g_finish_early)
                    gs_fight_end_sync();
            }
            g_dec_active = active;
            /* Character select (its "# MODEL #" task seen last step), in step with the draw thread: its transfers
               end at once as a decimated fight's do (gs.c dma_ref: what lies in the game's packet buffer copied, the
               rest by reference), and as each step begins what the draw thread has not read yet of the last one is
               copied to the mirror (gs_dq_shadow: the one before it waited for), so the game goes on with its next
               step while the draw thread works the last one. r152a: nothing there was saturated (the draw thread
               64%, the game 39%, the EE idle 75%), each step waiting for the draw thread to be through its
               transfers before its flip: a picture's draw thread time and the step's own in series, 38 steps a
               second. IW_MENU_ASYNC=0: not; IW_AB=masync: not every other period. */
            {
                static int ma_on = -1, ma_was;
                if (ma_on < 0) ma_on = getenv("IW_MENU_ASYNC") ? atoi(getenv("IW_MENU_ASYNC")) : 1;
                extern volatile uint32_t g_ab_mask2;
                /* (and stage select, IW_MENU_STAGE=1 default: its wheel's tasks seen last step; r152a: 42 steps a
                   second there, the GS thread 88% busy with its 600x450 pictures) */
                static int mstage_on = -1;
                if (mstage_on < 0) mstage_on = getenv("IW_MENU_STAGE") ? atoi(getenv("IW_MENU_STAGE")) : 1;
                int scene_cs = s_md_scene_step && g_task_steps - s_md_scene_step <= 1u;
                int scene_ss = mstage_on > 0 && s_ss_scene_step && g_task_steps - s_ss_scene_step <= 1u;
                int ma = ma_on && !active && (scene_cs || scene_ss) && !(g_ab_mask2 & 256u);
                if (ma_was && !ma)
                    gs_dq_wait(gs_dq_mark());   /* (the draw thread done with what it referenced: the game writes as it likes again) */
                /* Its steps' pictures decimated (as a fight's: IW_MENU_DEC=1, the default; IW_AB=mdec: not every
                   other period): the game steps at its own pace (its wheels and cursor move by the step), a step
                   drawn when the draw thread is through the last drawn picture, or past the one before it and
                   IW_MENU_FRAC thousandths (500) into the last (one picture ahead, its rest in the mirror), else
                   its transfers dropped (the screen keeps the last picture), at most IW_MENU_RUN (4) in a row.
                   Without it (in step), the game waited for the draw thread a picture ahead: 30 steps a second on
                   the host with the draw thread made 20 ms slower a picture, everything at half speed. */
                static int mdec_on = -1, mfrac = -1, mrun_max = -1, m_prev_draw = 1, m_run, meven_on = -1, m_even, m_fast, mwait_us;
                static uint32_t m_mark, m_mark0, m_start, m_start_next;
                if (mdec_on < 0) {
                    mdec_on = getenv("IW_MENU_DEC") ? atoi(getenv("IW_MENU_DEC")) : 1;
                    mfrac = getenv("IW_MENU_FRAC") ? atoi(getenv("IW_MENU_FRAC")) : 500;
                    mrun_max = getenv("IW_MENU_RUN") ? atoi(getenv("IW_MENU_RUN")) : 4;
                    meven_on = getenv("IW_MENU_EVEN") ? atoi(getenv("IW_MENU_EVEN")) : 1;
                    mwait_us = getenv("IW_MENU_WAIT_US") ? atoi(getenv("IW_MENU_WAIT_US")) : 3000;
                }
                s_ma_drop = 0;
                if (ma) {
                    uint32_t mk = gs_dq_mark();
                    if (!ma_was) { m_mark0 = m_mark = m_start = m_start_next = mk; m_prev_draw = 1; m_run = 0; m_even = m_fast = 0; }
                    else if (m_prev_draw) { m_mark0 = m_mark; m_mark = mk; m_start = m_start_next; }
                    /* (a drawn step's picture not done: what the draw thread has still to read of it into the mirror;
                       after a dropped step nothing new references main memory, the mirror's stretch stands) */
                    if (m_prev_draw && !gs_dq_reached(mk)) {
                        /* (the draw thread on that picture, its time a picture minus its time on it so far under
                           IW_MENU_WAIT_US (3000): waited for, instead of copying what it has still to read into the
                           mirror, ~1.5 MB each time: the copy is the game thread's, and its memory traffic slows the
                           draw thread down too. IW_AB=mwait: not every other period) */
                        extern volatile uint32_t g_draw_pic_us;
                        extern volatile uint64_t g_draw_pic_start_us;
                        int64_t left = (int64_t)g_draw_pic_us - (int64_t)(rt_now_us() - g_draw_pic_start_us);
                        if (mwait_us > 0 && !(g_ab_mask2 & 2048u) && gs_dq_reached(m_mark0) && left < mwait_us) {
                            gs_dq_wait(mk);
                            g_md_waits++;
                        } else if (!gs_dq_shadow(mk))
                            gs_dq_wait(mk);
                    }
                    if (mdec_on > 0 && !(g_ab_mask2 & 512u) && m_run < mrun_max) {
                        int reached = gs_dq_reached(m_mark) || (mfrac < 1000 && gs_dq_reached(m_mark0) && gs_dq_progress(m_start, m_mark) >= mfrac);
                        /* (an even pace, IW_MENU_EVEN=1 default, IW_AB=meven: not every other period: once a step had
                           to be dropped with the draw thread's pictures taking 14.5 ms or more (gs.c g_draw_pic_us,
                           its waits for work left out), the one after each drawn step is, so the pictures come
                           every other step instead of now one step apart and now two, the wheels turning unevenly;
                           until they take under 15.5 ms for 60 drawn steps in a row) */
                        extern volatile uint32_t g_draw_pic_us;
                        if (m_even && m_run == 0) {
                            s_ma_drop = 1;
                            m_fast = g_draw_pic_us < 15500u ? m_fast + 1 : 0;
                            if (m_fast >= 60) m_even = m_fast = 0;
                            g_md_even++;
                        } else {
                            s_ma_drop = !reached;
                            if (s_ma_drop && meven_on > 0 && !(g_ab_mask2 & 1024u) && g_draw_pic_us >= 14500u) m_even = 1, m_fast = 0;
                        }
                        if (g_ab_mask2 & 1024u) m_even = 0;
                    }
                    m_prev_draw = !s_ma_drop;
                    m_run = s_ma_drop ? m_run + 1 : 0;
                    if (!s_ma_drop) m_start_next = mk;   /* (this step's picture begins here) */
                    g_ma_steps++;
                }
                ma_was = ma;
                g_menu_async = ma;
                async |= ma;
            }
            gs_dec_hybrid(async);
            s_dec_async_now = async && active;
            /* (async: the draw thread done with the last picture; with the mirror, with the one before it, the last
               one's rest copied when this step's draw tasks begin, IW_AB=dshadow: not every other period) */
            int sh = async && s_dec_shadow && !(g_ab_mask & 32768u);
            static int frac2 = -1;   /* (IW_AB=dfrac: IW_DEC_SHADOW_FRAC2, 250 by default, every other period) */
            if (frac2 < 0) frac2 = getenv("IW_DEC_SHADOW_FRAC2") ? atoi(getenv("IW_DEC_SHADOW_FRAC2")) : 250;
            int frac = (g_ab_mask & (1u << 26)) ? frac2 : s_dec_frac;
            int draw, reached = !async || gs_dq_reached(s_dec_mark) ||
                                (sh && gs_dq_reached(s_dec_mark0) && gs_dq_progress(s_dec_start, s_dec_mark) >= frac);
            if (!active || s_dec_run >= s_dec_max) draw = 1;
            else if (async) draw = behind <= 1 && reached;   /* (the draw thread done with the last picture) */
            else draw = behind <= 0;
            {   /* IW_DEC_MIN_GAP=n (or IW_AB=dgap every other period, n 2 by default): at least n undrawn steps between
                   drawn ones, so that the pictures come at an even pace instead of two at once now and then */
                static int gap = -1, gap_on;
                if (gap < 0) {
                    const char *e = getenv("IW_DEC_MIN_GAP");
                    gap_on = e && atoi(e) > 0;
                    gap = e && atoi(e) > 0 ? atoi(e) : 2;
                }
                int g_on = gap_on ^ ((g_ab_mask & 1048576u) != 0);
                if (draw && active && async && g_on && s_dec_run < gap && s_dec_run < s_dec_max) {
                    draw = 0;
                    s_why_gap++;
                }
            }
            {   /* IW_DEC_EVEN=1 (build 208; IW_AB=deven: flipped every other period): an even pace in fights, the drawn
                   steps the same number of steps apart, the fewest the threads keep up with: 0 (every step, 60 pictures
                   a second), 1 (30), 2 (20), 3 (15). Without it a picture is drawn whenever the draw thread is through
                   the last, one step after it now and two or three after it then: the motion uneven. The gap is the
                   smallest at which both the game's thread (a drawn step's work and the undrawn ones', their waits
                   for the draw thread left out, averaged) and the draw thread (its time a picture) fit into the gap's
                   steps with a twentieth to spare; it goes up at once when they do not, or when a step due to be drawn
                   could not be twice in 60 steps (the GS or render thread or the GPU behind, or the game behind the clock), and down
                   only after 240 steps of the lower gap's fitting (longer after each miss the averages did not foresee). */
                static int even_on = -1;
                static uint32_t esteps, efit, ehold = 240, ecalm;
                (void)even_on;
                even_on = ux_fight_even();   /* (build 254: the Vita Settings' "Fight frame rate", Even; IW_DEC_EVEN for tests) */
                extern volatile uint32_t g_ab_mask3, g_draw_pic_us;
                int e_on = even_on ^ ((g_ab_mask3 & 2u) != 0);
                if (e_on && active && async) {
                    if (s_even_gap < 0) s_even_gap = 1;
                    int g = s_even_gap;
                    if (s_dec_run < g && s_dec_run < s_dec_max) {
                        if (draw) { draw = 0; s_why_gap++; }
                    } else if (!draw && s_dec_run == g)
                        s_even_miss++;
                    if (draw || s_dec_run >= s_dec_max) {   /* (at each drawn step: the gap for the next) */
                        uint32_t d = s_st_cost[1], u = s_st_cost[0], pic = g_draw_pic_us;
                        #define EVEN_FITS(k) (d + (uint32_t)(k) * u <= ((uint32_t)(k) + 1u) * 15800u && pic <= ((uint32_t)(k) + 1u) * 15800u)
                        int ng = g;
                        if (!EVEN_FITS(g) || s_even_miss >= 2) {
                            for (ng = g + 1; ng < 3 && !EVEN_FITS(ng); ng++)
                                ;
                            if (ng > 3) ng = 3;
                            /* (missed though the averages said it fitted: the lower gap tried again only after twice as
                               long each time, up to 1920 steps; 3600 steps without a rise and it is 240 again) */
                            if (EVEN_FITS(g) && ehold < 1920) ehold *= 2;
                            efit = 0;
                            ecalm = 0;
                        } else if (g > 0 && EVEN_FITS(g - 1)) {
                            efit += (uint32_t)g + 1u;
                            if (efit >= ehold) { ng = g - 1; efit = 0; }
                        } else
                            efit = 0;
                        ecalm += (uint32_t)g + 1u;
                        if (ecalm >= 3600) { ecalm = 0; ehold = 240; }
                        #undef EVEN_FITS
                        esteps += (uint32_t)g + 1u;
                        if (esteps >= 60) { esteps = 0; s_even_miss = 0; }
                        if (ng != g) { s_even_gap = ng; s_even_changes++; s_even_miss = 0; esteps = 0; }
                    }
                    if (draw) s_even_hist[s_even_gap & 3]++;
                }
            }
            if (active) {   /* (the report: the steps between drawn ones, and what held a step back) */
                if (draw) s_gap_hist[s_dec_run < 7 ? s_dec_run : 7]++;
                else if (!reached) s_why_busy++;
                else s_why_behind++;
                if (reached && !s_dec_reached_seen) {
                    s_dec_reached_seen = 1;
                    s_lat_us += rt_now_us() - s_dec_t_drawn;
                    s_lat_n++;
                }
                if (draw) { s_dec_t_drawn = rt_now_us(); s_dec_reached_seen = 0; }
            }
            s_dec_run = draw ? 0 : s_dec_run + 1;
            s_dec_prev_draw = active && draw;
            tr_ev('T', (uint8_t)(active ? 1 + draw : 0), g_task_steps);   /* (the timeline: a step begun, 2 drawn, 1 not) */
            if (active && draw)
                s_dec_start_next = gs_dq_mark();   /* (this step's picture begins here) */
            {   /* (the picture's step time for the render thread's pace: in the frame gs_dec_frame_end queues) */
                if (!active) gs_frame_stamp(0);
                else if (draw) gs_frame_stamp(kernel_dec_nominal_us());
            }
            s_step_draw = draw;
            g_dec_step_draw = draw;
#ifdef IW_CALLTRACE
            { void ct_step(CPU *c, int fight, int drawn); ct_step(c, active, active ? draw : 1); }
#endif
#ifdef IW_DQPLAY_BUILD
            { void armgate_step(int fight, int drawn); armgate_step(active, active ? draw : 1); }
#endif
            g_dec_drop = active && !draw;
            s_dec_waited = !async;
            if (active) { if (draw) g_dec_drawn++; else g_dec_undrawn++; }
            if (g_menu_async) {   /* (character select decimated, above) */
                g_dec_drop = s_ma_drop;
                if (s_ma_drop) g_md_dropped++;
                else g_md_drawn++;
            }
            /* Character select (its "# MODEL #" task seen last step): a step that begins with the draw thread not done
               with the last one's picture has its transfers dropped (ended at once, as an undrawn fight step's: hw.c,
               their FINISH / SIGNAL still signalled). Its tasks all run (they mix the logic and the drawing), the
               screen keeps the last picture. The game waits for a step's transfers to end before it writes the next
               step's packets (one buffer, the same every step) and drops at most one step in two, so nothing it
               writes is still being read. r150a / r151a: the draw thread 87% busy there, the game at 27-40 steps a
               second (the wheels and the cursor at half speed); its pictures 1.8 MB of uploads each, repeats.
               IW_MENU_DROP=1: on (off by default); IW_AB=mdrop: not every other period. */
            {
                static int md_on = -1, md_prev_drawn = 1;
                static uint32_t md_mark;
                if (md_on < 0) md_on = getenv("IW_MENU_DROP") ? atoi(getenv("IW_MENU_DROP")) : 0;   /* (2, tests: every other step; off by
                                                                                          default: r152a, 42.6 steps a second against 38.4, but 17 pictures drawn against 20.5) */
                extern volatile uint32_t g_ab_mask2;
                int scene = md_on && !active && !g_menu_async && s_md_scene_step && g_task_steps - s_md_scene_step <= 1u && !(g_ab_mask2 & 128u);
                if (scene) {
                    uint32_t mk = gs_dq_mark();
                    if (md_prev_drawn) md_mark = mk;   /* (the draw thread is done with the last step's once past here) */
                    int drop = md_prev_drawn && (md_on == 2 || !gs_dq_reached(md_mark));
                    g_dec_drop = drop;
                    md_prev_drawn = !drop;
                    if (drop) g_md_dropped++;
                    else g_md_drawn++;
                } else
                    md_prev_drawn = 1;
            }
        }
    }
    if (IW_UNLIKELY(!s_logos_seen))
        start_fast_step(target);
    if (IW_UNLIKELY(!s_title_seen || target == 0x2df060u))
        intro_task(m, target, node);
    g_cur_task = target;
    if (target == 0x2be530u) {   /* (character select's "# MODEL #") */
        s_md_scene_step = g_task_steps;
        model_slide_wide(m, node);
    } else if (target == 0x2d9420u || target == 0x2d9270u || target == 0x2d9a80u)   /* (stage select's wheel) */
        s_ss_scene_step = g_task_steps;
#ifdef IW_PC_DEBUG
    {   /* (tests) IW_TASK_NEW=1: each task function logged the first time it runs (its name, priority, the step and
           the picture), and again after IW_TASK_NEW steps without it */
        static int on = -1;
        static uint32_t seen_fn[1024], seen_step[1024];
        static int nseen;
        if (on < 0) on = getenv("IW_TASK_NEW") ? atoi(getenv("IW_TASK_NEW")) : 0;
        if (on) {
            int i;
            for (i = 0; i < nseen && seen_fn[i] != target; i++) {}
            if (i == nseen || g_task_steps - seen_step[i] > (uint32_t)(on > 1 ? on : 1000000000)) {
                char nm[16];
                memcpy(nm, m + (node & (IW_RAM_SIZE - 1)), 15);
                nm[15] = 0;
                for (int k = 0; k < 15 && nm[k]; k++) if ((unsigned char)nm[k] < 32 || (unsigned char)nm[k] > 126) nm[k] = '?';
                extern volatile uint32_t g_perf_pictures;
                rt_log("task new: %06x prio %04x \"%s\" node %08x at step %u (picture %u, vertical blank %u)", target,
                       gw(m, node + 0x18u) & 0xffffu, nm, node, g_task_steps, g_perf_pictures, g_frame_count);
                if (i == nseen && nseen < 1024) seen_fn[nseen++] = target;
            }
            if (i < nseen) seen_step[i] = g_task_steps;
        }
    }
    {   /* (tests) IW_WATCH_TASK=hex: the last step that task ran (gs_core.c's upload count by scene) */
        static uint32_t watch = 1;
        if (watch == 1) watch = getenv("IW_WATCH_TASK") ? (uint32_t)strtoul(getenv("IW_WATCH_TASK"), NULL, 16) : 0;
        extern volatile uint32_t g_watch_task_step;
        if (watch && target == watch) g_watch_task_step = g_task_steps;
    }
#endif
    /* The pause's picture: the step after Start (Battle_PauseLeave_ 0x209370 makes the task) the frame copy task
       (Gs_DrawFrameCopyQuadTimed_, priority 0, its countdown at +0x30 run out) draws the last picture, still in the
       draw buffer (070), into the buffer after it (0e0), which the pause menu then shows behind itself
       (Gs_DrawFrameCopyQuad). An undrawn step's transfers are dropped: the copy with them, and the pause showed
       whatever the stage intro had last left there (the stage, nobody in it). That step is drawn. */
    if (target == 0x27f5a0u && g_dec_active && !s_step_draw && (int32_t)gw(m, node + 0x30u) <= 0) {
        gs_dq_wait(s_dec_mark);   /* (the draw thread done with the last picture: its packets are written again) */
        s_step_draw = 1;
        g_dec_step_draw = 1;
        g_dec_drop = 0;
        s_dec_waited = 1;
        s_dec_run = 0;
        s_dec_prev_draw = 1;
        s_dec_start_next = gs_dq_mark();
        {
            gs_frame_stamp(kernel_dec_nominal_us());
        }
        g_dec_undrawn--;
        g_dec_drawn++;
        rt_log("tasks: the pause's frame copy at step %u: the step drawn", g_task_steps);
    }
    if (g_dec_active && task_skippable(m, target, node)) {
        if (!s_step_draw)
            return;
        if (!s_dec_waited) {   /* (async: the draw thread done with what the last drawn step gave it, or that copied) */
            s_dec_waited = 1;
            uint64_t w0 = rt_now_us();
            {   /* (build 217: the last drawn step's skinning done first: the mirror copies its vertices) */
                hle_skin_sync();
            }
            if (!(s_dec_shadow && !(g_ab_mask & 32768u) && gs_dq_shadow(s_dec_mark)))
                gs_dq_wait(s_dec_mark);
            s_st_dqw_cur += rt_now_us() - w0;
        }
    }
    if (IW_UNLIKELY(target == 0x1d9b50u)) {   /* (build 259: the planet seen from space, s_Planet's task "Planet" (the
                                                 ultimates' scripts start it: Frieza's Death Ball, the planets
                                                 destroyed). Players saw the screen go black there and the Vita crash:
                                                 logged with the GPU's memory, for the next reproduction) */
        static uint32_t seen;
        if (!seen || g_task_steps - seen > 300u) {
            char mi[160];
            GsGpu_MemInfo(mi, (int)sizeof mi);
            rt_log("planet seen from space: its task runs (step %u)%s", g_task_steps, mi);
        }
        seen = g_task_steps;
    }
    if (IW_UNLIKELY(target == 0x2d2e80u)) {   /* (the Options' Controller page: its label lines to the Vita's buttons,
                                                 after its task each step) */
        f(c, m);
        ctrl_lines_patch(m);
        return;
    }
#ifdef IW_PC_DEBUG
    if (s_nskip && g_task_steps >= s_skip_from && (g_task_steps % (uint32_t)s_skip_every) != 0)
        for (int i = 0; i < s_nskip; i++)
            if (s_skip[i] == target) return;
    if (s_skip_band && g_task_steps >= s_skip_from && (g_task_steps % (uint32_t)s_skip_every) != 0 && in_fight(m, c->r[28].w[0]) && task_skippable(m, target, node))
        return;
#endif
#ifdef IW_PC_DEBUG
    if (s_wr_left) {
        if (!s_wr_snap) s_wr_snap = malloc(IW_RAM_SIZE);
        memcpy(s_wr_snap, m, IW_RAM_SIZE);
        f(c, m);
        char nm[16];
        memcpy(nm, m + (node & (IW_RAM_SIZE - 1)), 15);
        nm[15] = 0;
        for (int i = 0; i < 15 && nm[i]; i++) if ((unsigned char)nm[i] < 32 || (unsigned char)nm[i] > 126) nm[i] = '?';
        writes_report(m, target, nm, node);
        return;
    }
#endif
#ifdef IW_PC_DEBUG
    if (s_sh_pending) {
        f(c, m);
        if (gw(m, node + 0x28u) == 0x4acd70u) { s_sh_pending = 0; shadow_compare(m); }
        return;
    }
#endif
    if (!s_timing) {
        f(c, m);
        if (g_dec_active && gw(m, node + 0x28u) == 0x4acd70u) {
            s_st_tend = rt_now_us();   /* (the step's last task done) */
            tr_ev('t', 0, 0);
        }
        return;
    }
    uint64_t t0 = rt_now_us();
    uint32_t prio = gw(m, node + 0x18u);
    f(c, m);
    uint64_t dt = rt_now_us() - t0;
    if (g_dec_active && gw(m, node + 0x28u) == 0x4acd70u)
        s_st_tend = t0 + dt;
    TaskStat *t = ts_get(target);
    if (t) {
        t->calls++; t->us += dt; t->prio = prio;
        if (!t->name[0]) {   /* (the task's name, at +0: 0x140300 copies it there) */
            memcpy(t->name, m + (node & (IW_RAM_SIZE - 1)), 15);
            t->name[15] = 0;
            for (int i = 0; i < 15 && t->name[i]; i++)
                if ((unsigned char)t->name[i] < 32 || (unsigned char)t->name[i] > 126) t->name[i] = '?';
        }
    }
}

/* the perf report's line: the tasks taking the most time, in ms a second (x8: one step in 8 timed) */
void tasks_report(double secs) {
    if (s_on <= 0) return;
    static uint32_t steps0;
    TaskStat top[12];
    int n = 0;
    uint64_t all = 0;
    for (int i = 0; i < TS_N; i++) {
        TaskStat t = s_ts[i];
        if (!t.fn || !t.us) continue;
        all += t.us;
        int j;
        if (n < 12) j = n++;
        else if (t.us > top[11].us) j = 11;
        else continue;
        top[j] = t;
        while (j > 0 && top[j - 1].us < top[j].us) { TaskStat x = top[j - 1]; top[j - 1] = top[j]; top[j] = x; j--; }
    }
    char buf[640];
    static uint32_t dd0, du0;
    int o = snprintf(buf, sizeof buf, "tasks: %.1f steps/s (decimation: %.1f/s drawn, %.1f/s not), %.1f ms/s in them; most:",
                     (g_task_steps - steps0) / secs, (g_dec_drawn - dd0) / secs, (g_dec_undrawn - du0) / secs, all * 8 / secs / 1000.0);
    dd0 = g_dec_drawn;
    du0 = g_dec_undrawn;
    {   /* (calls of tasks the stat table had no room for: worked out each time, not timed; 0 expected) */
        static uint32_t tu0;
        if (g_task_untracked != tu0)
            o += snprintf(buf + o, sizeof buf - o, " (%.0f/s calls untracked)", (g_task_untracked - tu0) / secs);
        tu0 = g_task_untracked;
    }
    {
        extern volatile uint64_t g_skin_us;
        extern volatile uint32_t g_skin_calls, g_skin_par_calls, g_skin_par_helped, g_skin_groups;
        static uint64_t sk0;
        static uint32_t skc0, spc0, sph0, sg0;
        uint32_t gr = g_skin_groups - sg0;
        extern volatile uint32_t g_skin_async_calls, g_skin_draw_helped, g_skin_game_helped, g_skin_draw_waits, g_skin_game_waits;
        extern volatile uint64_t g_skin_draw_wait_us, g_skin_game_wait_us;
        static uint32_t sac0, sdh0, sgh0, sdw0, sgw0;
        static uint64_t sdu0, sgu0;
        o += snprintf(buf + o, sizeof buf - o, " (the skinning %.1f ms/s, %.0f calls/s, %.0f of them on two cores, %.0f beside the game, %u%% of the groups by the helper, "
                      "%u%% by the draw thread in %.0f waits/s, %.1f ms/s, %u%% by the game in %.0f waits/s, %.1f ms/s)",
                      (g_skin_us - sk0) / secs / 1000.0, (g_skin_calls - skc0) / secs, (g_skin_par_calls - spc0) / secs, (g_skin_async_calls - sac0) / secs,
                      gr ? (unsigned)((uint64_t)(g_skin_par_helped - sph0) * 100 / gr) : 0,
                      gr ? (unsigned)((uint64_t)(g_skin_draw_helped - sdh0) * 100 / gr) : 0, (g_skin_draw_waits - sdw0) / secs, (g_skin_draw_wait_us - sdu0) / secs / 1000.0,
                      gr ? (unsigned)((uint64_t)(g_skin_game_helped - sgh0) * 100 / gr) : 0, (g_skin_game_waits - sgw0) / secs, (g_skin_game_wait_us - sgu0) / secs / 1000.0);
        sac0 = g_skin_async_calls; sdh0 = g_skin_draw_helped; sgh0 = g_skin_game_helped; sdw0 = g_skin_draw_waits; sgw0 = g_skin_game_waits;
        sdu0 = g_skin_draw_wait_us; sgu0 = g_skin_game_wait_us;
        sk0 = g_skin_us;
        skc0 = g_skin_calls;
        spc0 = g_skin_par_calls; sph0 = g_skin_par_helped; sg0 = g_skin_groups;
    }
    if (s_lat_n || s_why_busy || s_why_behind) {
        extern volatile uint64_t g_sh_bytes;
        extern volatile uint32_t g_sh_count;
        static uint64_t shb0;
        static uint32_t shc0;
        extern uint64_t g_pace_d_us;
        extern volatile uint32_t g_pace_n, g_pace_late, g_pace_waited_us, g_pace_judder_n, g_pace_judder_sum, g_pace_r_max, g_pace_r_min;
        extern volatile uint64_t g_pace_r_sum;
        static uint32_t pn0, pl0, pw0, pjn0, pjs0;
        static uint64_t prs0;
        rt_log("decimation: undrawn steps before each drawn one 0:%u 1:%u 2:%u 3:%u 4:%u 5:%u 6:%u 7+:%u; undrawn because the draw thread "
               "was busy %u, behind the clock %u, too soon after the last %u; the draw thread done with a picture %.1f ms after its step began; the mirror's copies %.1f/s, %.0f KB each; "
               "pace [%s]: %u pictures, %u late, swaps held %.1f ms/s, the delay %.1f ms, uneven by %.2f refreshes a picture, ready %.1f-%.1f ms after their steps' times (%.1f on average)",
               s_gap_hist[0], s_gap_hist[1], s_gap_hist[2], s_gap_hist[3], s_gap_hist[4], s_gap_hist[5], s_gap_hist[6], s_gap_hist[7],
               s_why_busy, s_why_behind, s_why_gap, s_lat_n ? s_lat_us / 1000.0 / s_lat_n : 0.0, (g_sh_count - shc0) / secs,
               g_sh_count - shc0 ? (g_sh_bytes - shb0) / 1024.0 / (g_sh_count - shc0) : 0.0,
               (g_ab_mask & 524288u) ? "pace flipped" : "pace as set", g_pace_n - pn0, g_pace_late - pl0, (g_pace_waited_us - pw0) / 1000.0 / secs,
               g_pace_d_us / 1000.0, g_pace_judder_n - pjn0 ? (double)(g_pace_judder_sum - pjs0) / (g_pace_judder_n - pjn0) : 0.0,
               g_pace_r_min == ~0u ? 0.0 : g_pace_r_min / 1000.0, g_pace_r_max / 1000.0, g_pace_n - pn0 ? (g_pace_r_sum - prs0) / 1000.0 / (g_pace_n - pn0) : 0.0);
        pn0 = g_pace_n; pl0 = g_pace_late; pw0 = g_pace_waited_us; pjn0 = g_pace_judder_n; pjs0 = g_pace_judder_sum;
        prs0 = g_pace_r_sum; g_pace_r_max = 0; g_pace_r_min = ~0u;
        s_why_gap = 0;
        shb0 = g_sh_bytes;
        shc0 = g_sh_count;
#define PER(a, k) (s_st_n[k] ? (a)[k] / 1000.0 / s_st_n[k] : 0.0)
        extern volatile uint64_t g_gpu_lat_sum;
        extern volatile uint32_t g_gpu_lat_n, g_gpu_lat_max;
        static uint64_t gls0;
        static uint32_t gln0;
        if (s_even_gap >= 0) {
            extern volatile uint32_t g_draw_pic_us;
            rt_log("decimation: an even pace (IW_DEC_EVEN): drawn at gaps 0:%u 1:%u 2:%u 3:%u, the gap now %d (changed %u times); a step's own work "
                   "drawn %.1f ms, undrawn %.1f; the draw thread %.1f ms a picture",
                   s_even_hist[0], s_even_hist[1], s_even_hist[2], s_even_hist[3], s_even_gap, s_even_changes, s_st_cost[1] / 1000.0,
                   s_st_cost[0] / 1000.0, g_draw_pic_us / 1000.0);
            memset(s_even_hist, 0, sizeof s_even_hist);
            s_even_changes = 0;
        }
        rt_log("decimation: steps drawn %.1f ms long, %.1f of it the tasks (%.1f waiting for the draw thread or copying for "
               "the mirror), %.1f the EE idle, %.1f the game's other threads; undrawn %.1f ms, %.1f the tasks, %.1f idle, %.1f other threads; "
               "pictures done %.1f ms after their swap (at most %.1f)",
               PER(s_st_len, 1), PER(s_st_work, 1), PER(s_st_dqw, 1), PER(s_st_idle, 1), PER(s_st_other, 1),
               PER(s_st_len, 0), PER(s_st_work, 0), PER(s_st_idle, 0), PER(s_st_other, 0),
               g_gpu_lat_n - gln0 ? (g_gpu_lat_sum - gls0) / 1000.0 / (g_gpu_lat_n - gln0) : 0.0, g_gpu_lat_max / 1000.0);
        if (g_ab_step_on > 0) {
            rt_log("decimation: A/B by steps (IW_AB_STEP): drawn steps' tasks native %.2f ms (%u), recompiled %.2f ms (%u); undrawn native %.2f (%u), recompiled %.2f (%u)",
                   s_ab_n[0][1] ? s_ab_w[0][1] / 1000.0 / s_ab_n[0][1] : 0.0, s_ab_n[0][1], s_ab_n[1][1] ? s_ab_w[1][1] / 1000.0 / s_ab_n[1][1] : 0.0, s_ab_n[1][1],
                   s_ab_n[0][0] ? s_ab_w[0][0] / 1000.0 / s_ab_n[0][0] : 0.0, s_ab_n[0][0], s_ab_n[1][0] ? s_ab_w[1][0] / 1000.0 / s_ab_n[1][0] : 0.0, s_ab_n[1][0]);
            memset(s_ab_w, 0, sizeof s_ab_w);
            memset(s_ab_n, 0, sizeof s_ab_n);
            if (g_ab_step_on == 2)
                hle_skin_ab_report();
        }
        gls0 = g_gpu_lat_sum;
        gln0 = g_gpu_lat_n;
        g_gpu_lat_max = 0;
#undef PER
        memset(s_st_len, 0, sizeof s_st_len);
        memset(s_st_work, 0, sizeof s_st_work);
        memset(s_st_idle, 0, sizeof s_st_idle);
        memset(s_st_other, 0, sizeof s_st_other);
        memset(s_st_dqw, 0, sizeof s_st_dqw);
        memset(s_st_n, 0, sizeof s_st_n);
        memset(s_gap_hist, 0, sizeof s_gap_hist);
        s_why_busy = s_why_behind = s_lat_n = 0;
        s_lat_us = 0;
    }
    for (int i = 0; i < n && o < (int)sizeof buf - 40; i++)
        o += snprintf(buf + o, sizeof buf - o, " %x(%x) %.1f", top[i].fn, top[i].prio, top[i].us * 8 / secs / 1000.0);
    rt_log("%s", buf);
    if (s_on >= 2) {   /* (IW_TASKS=2: all of them, by priority: fn(prio) ms/s calls/s) */
        static TaskStat all_[TS_N];
        int na = 0;
        for (int i = 0; i < TS_N; i++)
            if (s_ts[i].fn && s_ts[i].calls) all_[na++] = s_ts[i];
        for (int i = 1; i < na; i++)
            for (int j = i; j > 0 && all_[j - 1].prio > all_[j].prio; j--) { TaskStat x = all_[j - 1]; all_[j - 1] = all_[j]; all_[j] = x; }
        o = snprintf(buf, sizeof buf, "tasks (all):");
        for (int i = 0; i < na; i++) {
            if (o > (int)sizeof buf - 40) { rt_log("%s", buf); o = snprintf(buf, sizeof buf, "  "); }
            o += snprintf(buf + o, sizeof buf - o, " %x:%s(%x) %.2f/%.0f", all_[i].fn, all_[i].name, all_[i].prio,
                          all_[i].us * 8 / secs / 1000.0, all_[i].calls * 8 / secs);
        }
        rt_log("%s", buf);
    }
    for (int i = 0; i < TS_N; i++) { s_ts[i].us = 0; s_ts[i].calls = 0; }
    steps0 = g_task_steps;
}
