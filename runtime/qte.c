/*
 * Rapid stick rotation, or Square mashing (as the Tenkaichi 3 port does it).
 *
 * The fight's quick-time inputs go through one function, Player_QTEInputs (0x203470, a0 the player, a1 the mask of
 * inputs the script asks for): bits 0x0f the face buttons, 0xf0 the directions held, 0x300 a full turn of the left
 * stick one way or the other (Pad_CheckRotationGesture 0x201220: four quadrants in a row in the ring at player+0x450,
 * the ring emptied when one is seen). With Square mashing on (the default; the options' setting switches back), a
 * press of Square (the pad's buttons newly pressed this step, 0x4ad6c0 + 0xbc * pad + 0x0e, bit 0x8000) is a turn as
 * well: the first of the two the script asks for, once a step for a player, for a player with a pad (the AI's inputs
 * come from elsewhere). The stick still turns as before.
 *
 * The setting: the Controller options' vibration (the Vita has none), labelled "Square Mash" there
 * (upload_replace_paint.h): each pad's options record at 0x5c4cac + 0xa * pad, +9 the setting (0 ON: Square, 1 OFF:
 * the stick alone; the game's vibration enable at the pad record's +0xb4 bit 0 follows it). IW_SQUARE_MASH=1/0
 * (env.txt) forces it on / off.
 *
 * Linked with -Wl,--wrap=F_00203470: the callers in other files come here.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"

void __real_F_00203470(CPU *restrict c, uint8_t *restrict m);
extern volatile uint32_t g_task_steps;

int g_square_mash = -1;                /* IW_SQUARE_MASH: 1 / 0 forced on / off, -1 the options' setting */
volatile uint32_t g_square_turns;      /* (the perf report / tests) turns given for Square */

#define PAD_REC 0x4ad6c0u
#define OPT_REC 0x5c4cacu
#define PAD_REC_SIZE 0xbcu

static inline uint16_t rd16(const uint8_t *m, uint32_t a) {
    uint16_t v;
    memcpy(&v, m + (a & (IW_RAM_SIZE - 1u)), 2);
    return v;
}

void __wrap_F_00203470(CPU *restrict c, uint8_t *restrict m) {
    uint32_t player = c->r[4].w[0];
    uint32_t mask = c->r[5].w[0] & 0xffffu;
    __real_F_00203470(c, m);
    if (!(mask & 0x300u) || (c->r[2].w[0] & 0x300u))
        return;
    int16_t pad = (int16_t)rd16(m, player + 0x44u);
    if (pad < 0 || pad > 1)
        return;
    if (g_square_mash == -1) {
        const char *e = getenv("IW_SQUARE_MASH");
        g_square_mash = e ? (atoi(e) != 0) : -2;
    }
    if (g_square_mash == 0 || (g_square_mash == -2 && m[(OPT_REC + 0xau * (uint32_t)pad + 9u) & (IW_RAM_SIZE - 1u)] != 0))
        return;
    if (!(rd16(m, PAD_REC + PAD_REC_SIZE * (uint32_t)pad + 0x0eu) & 0x8000u))
        return;
    static uint32_t given_step[2] = {~0u, ~0u};
    if (given_step[pad] == g_task_steps)
        return;
    given_step[pad] = g_task_steps;
    uint32_t r = (c->r[2].w[0] | ((mask & 0x100u) ? 0x100u : 0x200u)) & 0xffffu;
    r = (uint32_t)(int32_t)(int16_t)r;
    c->r[2].w[0] = r;
    c->r[2].w[1] = (r & 0x80000000u) ? ~0u : 0u;
    g_square_turns++;
}

#ifndef PLATFORM_VITA
/* IW_TEST_LEVER=step,kind (PC): at that step of a fight, the stick prompt shown as the scripts show it (kind 0: the
   still one, ScriptCmd_LeverSpriteDisplay with 0; 1: the turning one; 2..4: LeverSpriteDraw_ kind 0..2 for the
   first player's side), to see it. Called from the players' update (plyworker.c), the game's thread. */
void F_0025e3c0(CPU *restrict c, uint8_t *restrict m);
void F_0025c9a0(CPU *restrict c, uint8_t *restrict m);
int qte_square_shown(void);
void qte_test_hook(CPU *restrict c, uint8_t *restrict m) {
    static int step = -2, kind;
    static uint32_t done_step;
    if (step == -2) {
        step = -1;
        const char *e = getenv("IW_TEST_LEVER");
        if (e) sscanf(e, "%d,%d", &step, &kind);
    }
    if (step < 0 || g_task_steps < (uint32_t)step || done_step)
        return;
    done_step = g_task_steps;
    CPU save = *c;
    uint32_t sp = (c->r[29].w[0] - 0x200u) & ~15u;
    uint32_t arg = sp + 0x100u;
    uint32_t w[2] = {0xffffffffu, kind == 1 ? 1u : 0u};
    memcpy(m + (arg & (IW_RAM_SIZE - 1u)), w, 8);
    c->r[29].w[0] = sp;
    if (kind == 9) {   /* 9: Player_QTEInputs asked for a turn (0x300) with Square newly pressed, then without */
        uint32_t b, p0;
        memcpy(&b, m + ((c->r[28].w[0] - 0x7380u) & (IW_RAM_SIZE - 1u)), 4);
        memcpy(&p0, m + ((b + 0x8b6cu) & (IW_RAM_SIZE - 1u)), 4);
        int16_t pad = (int16_t)rd16(m, p0 + 0x44u);
        uint32_t trig = PAD_REC + 0x0eu;
        uint16_t was = rd16(m, trig), sq = 0x8000;
        uint32_t got[2];
        for (int k = 0; k < 2; k++) {
            memcpy(m + trig, k == 0 ? &sq : &was, 2);
            c->r[4].w[0] = p0; c->r[4].w[1] = 0;
            c->r[5].w[0] = 0x300; c->r[5].w[1] = 0;
            c->r[29].w[0] = sp;
            uint32_t st = g_task_steps;
            if (k) g_task_steps++;   /* (another step: once a step) */
            __wrap_F_00203470(c, m);
            g_task_steps = st;
            got[k] = c->r[2].w[0];
        }
        memcpy(m + trig, &was, 2);
        rt_log("test: Player_QTEInputs(player %08x, pad %d, 0x300): with Square %08x, without %08x (Square turns %u, setting %d)",
               p0, pad, got[0], got[1], g_square_turns, qte_square_shown());
        *c = save;
        return;
    }
    if (kind <= 1) {
        c->r[4].w[0] = arg; c->r[4].w[1] = 0;
        F_0025e3c0(c, m);
    } else {
        c->r[4].w[0] = 0; c->r[4].w[1] = 0;
        c->r[5].w[0] = (uint32_t)(kind - 2); c->r[5].w[1] = 0;
        F_0025c9a0(c, m);
    }
    rt_log("test: the stick prompt shown (kind %d) at step %u, returned %08x", kind, g_task_steps, c->r[2].w[0]);
    *c = save;
}
/* IW_TEST_PLANET=step,kind (PC, build 259): at that step of a fight, the planet seen from space started as the
   ultimates' scripts start it (s_Planet 0x1dea10, the script command at 0x4578f8: its task "Planet", the planet's
   model and texture, files 0x7c / 0x7d, and its effect, file 0x6e + kind), to see what it draws: players saw the
   screen go black and the Vita crash there (Frieza's Death Ball, the planets destroyed). Again every 600 steps. */
void F_001dea10(CPU *restrict c, uint8_t *restrict m);
void planet_test_hook(CPU *restrict c, uint8_t *restrict m) {
    static int step = -2, kind, n;
    static uint32_t last;
    if (step == -2) {
        step = -1;
        const char *e = getenv("IW_TEST_PLANET");
        if (e) sscanf(e, "%d,%d", &step, &kind);
    }
    if (step < 0 || g_task_steps < (uint32_t)step || (last && g_task_steps - last < 600u) || n >= 4)
        return;
    last = g_task_steps;
    n++;
    CPU save = *c;
    c->r[29].w[0] = (c->r[29].w[0] - 0x200u) & ~15u;
    c->r[4].w[0] = (uint32_t)kind; c->r[4].w[1] = 0;
    F_001dea10(c, m);
    rt_log("test: the planet seen from space started (kind %d) at step %u", kind, g_task_steps);
    *c = save;
}
#endif

/* (tex_patch.c) the stick prompt drawn as a Square button: the first player's setting */
int qte_square_shown(void) {
    if (g_square_mash == -1) {
        const char *e = getenv("IW_SQUARE_MASH");
        g_square_mash = e ? (atoi(e) != 0) : -2;
    }
    if (g_square_mash >= 0)
        return g_square_mash;
    return g_ram[OPT_REC + 9u] == 0;
}
