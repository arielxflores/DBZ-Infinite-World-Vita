/* (build 238) Extras and cheats, switched on and off in the port's settings screen (ux.c: hold SELECT) and kept in
 * settings.txt. They are Grognougnou's PCSX2 codes for the USA version (SLUS-21842: his E90DC5C9.pnach,
 * grognougnou.com/dragonballz-infinite-world-cheats.html) made into the port's own:
 *
 * - A code that writes a word each frame: the port writes it each step of the game's while the choice is on (the
 *   fighters' words only in a fight), and puts back the word as it was when the choice goes off. The fighters' words
 *   are kept as they were the first time they were written in a fight (put back if switched off during it; a fight's
 *   start sets them again for the next one). The game's tables (stages, costumes) are kept from the first write.
 * - The one code that changes an instruction (the missions' clock: 0x2f3a6c, the store of the time gone by) is a hook
 *   of its function (GroundMinigameTimer 0x2f39d0, config/hle.txt): the time gone by kept as it was.
 * - Not taken: his widescreen code (the port's own is wide.c: 0x49c054 for the Vita's 16:9) and his unlock code (the
 *   port's Unlock All, ux.c).
 *
 * Player 1's fighter's words (player 2's are 0x20d0 after each): the health 0x5306e0 (a bar is 1000.0; 3000.0 three
 * bars), the bars it can fill 0x5306e4, 0x5306e8; the ki 0x5306ec, its most 0x5306f0 (7000.0); the fatigue 0x5306f8
 * (its most 1000.0 at 0x5306fc: his player 2 code, 0x5327cc, wrote that one, a slip; seen with IW_CHEAT_PROBE=1, the
 * gauge rising with the hits taken and falling slowly, both players at +0x18); Ultimate Body 0x530720 (0, 10000.0
 * after the first exchanges); the ki's drain 0x530770; the Aura Burst's glow 0x530784; the fusion's and Aura Burst's
 * time 0x530948 (-1.0 without); the speed 0x52fb3c (1.0, and 0 while the game holds the fighter still). The PC build's
 * IW_CHEAT_PROBE=1 logs these words each second of a fight. */
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "target.h"

/* ------------------------------------------------------------------ the choices */
enum {
    CH_AURA, CH_STAGES, CH_COSTUMES, CH_MCLOCK,
    CH_P1, /* six for each player: health, ki, fatigue, Ultimate Body, speed, fusion */
    CH_N = CH_P1 + 12
};
enum { PF_HEALTH, PF_KI, PF_FATIGUE, PF_BODY, PF_SPEED, PF_FUSION, PF_N };

static const char *const w_game_off[] = {"game", "off"}, *const l_game_off[] = {"On", "Off"};   /* (build 255: "On" for "As in the game", asked by the user) */
static const char *const w_off_on[] = {"off", "on"}, *const l_off_on[] = {"Off", "On"};
static const char *const w_clock[] = {"runs", "stopped"}, *const l_clock[] = {"On", "Off"};   /* (build 255: for "Runs" / "Stopped", asked by the user) */
static const char *const w_health[] = {"normal", "infinite", "onehit", "sevenbars"},
                         *const l_health[] = {"Normal", "Infinite", "One hit KOs", "Up to 7 bars"};
static const char *const w_ki[] = {"normal", "infinite", "none", "nodrain"},
                         *const l_ki[] = {"Normal", "Infinite", "None", "Never drains"};
static const char *const w_fatigue[] = {"normal", "never", "onehit"},
                         *const l_fatigue[] = {"Normal", "Never tired", "Tired after a hit"};
static const char *const w_speed[] = {"normal", "fast", "veryfast", "ultrafast"},
                         *const l_speed[] = {"Normal", "Fast", "Very fast", "Ultra fast"};
static const char *const w_unl[] = {"normal", "unlimited"}, *const l_unl[] = {"Normal", "Unlimited"};

typedef struct {
    const char *key, *name;
    int n;
    const char *const *words, *const *labels;
    const char *help;
} CheatDef;

#define PLAYER_DEFS(p)                                                                                                 \
    {"p" #p "_health", "Health", 4, w_health, l_health,                                                                \
     "Infinite: the bars always full (7 of them). One hit KOs: the first hit ends the bout. Up to 7 bars: healing "    \
     "items and comebacks fill up to 7."},                                                                             \
    {"p" #p "_ki", "Ki", 4, w_ki, l_ki,                                                                                \
     "Infinite: always full. None: no ki, and none charged. Never drains: it stays where it is until a ki attack or "  \
     "an escape uses it."},                                                                                            \
    {"p" #p "_fatigue", "Fatigue", 3, w_fatigue, l_fatigue,                                                            \
     "Never tired: the fatigue gauge stays empty. Tired after a hit: a single hit fills it."},                         \
    {"p" #p "_body", "Ultimate Body", 2, w_off_on, l_off_on,                                                           \
     "Normal hits do not stagger: the Aura Burst's toughness all the time."},                                          \
    {"p" #p "_speed", "Speed", 4, w_speed, l_speed,                                                                    \
     "How fast the fighter moves: 1.5, 2 or 2.5 times. Hits still connect at all three."},                             \
    {"p" #p "_fusion", "Fusion, Aura Burst", 2, w_unl, l_unl,                                                          \
     "A fusion (Gogeta, Gotenks) lasts to the end of the fight, and the Aura Burst until the fighter tires; ki "       \
     "stays full meanwhile."},

static const CheatDef k_defs[CH_N] = {
    {"aura_glow", "Aura Burst glow", 2, w_game_off, l_game_off,
     "On: the dark glow over a fighter in Aura Burst, as in the game. Off: no glow, only the aura (both fighters)."},
    {"destroyed_stages", "Destroyed stages", 2, w_off_on, l_off_on,
     "Namek, the Island, the City and the Rocky Desert are fought in their destroyed versions, as Budokai 3 had them."},
    {"hidden_characters", "Hidden characters", 2, w_off_on, l_off_on,
     "Seven costumes become characters the game hides: Bubbles, Giru, Babidi, Goku with a scouter, ghost Gotenks (two) "
     "and Buuhan's ghost."},
    {"mission_clock", "Mission clock", 2, w_clock, l_clock,
     "On: Dragon Mission's timed missions run on their clock, as in the game. Off: they never run out of time."},
    PLAYER_DEFS(1) PLAYER_DEFS(2)
};
int g_cheat[CH_N];

int cheats_count(void) { return CH_N; }
const char *cheats_key(int i) { return k_defs[i].key; }
const char *cheats_name(int i) { return k_defs[i].name; }
int cheats_values(int i) { return k_defs[i].n; }
const char *cheats_label(int i, int v) { return k_defs[i].labels[v < 0 || v >= k_defs[i].n ? 0 : v]; }
const char *cheats_word(int i, int v) { return k_defs[i].words[v < 0 || v >= k_defs[i].n ? 0 : v]; }
const char *cheats_help(int i) { return k_defs[i].help; }
int *cheats_var(int i) { return &g_cheat[i]; }
/* settings.txt's key = word (or number); 0 when the key is not one of these */
int cheats_setting(const char *k, const char *v) {
    for (int i = 0; i < CH_N; i++) {
        if (strcmp(k, k_defs[i].key)) continue;
        while (*v == ' ' || *v == '\t') v++;
        g_cheat[i] = 0;
        for (int w = 0; w < k_defs[i].n; w++) {
            size_t l = strlen(k_defs[i].words[w]);
            if (!strncmp(v, k_defs[i].words[w], l) && (v[l] == 0 || v[l] == '\n' || v[l] == '\r' || v[l] == ' ')) {
                g_cheat[i] = w;
                return 1;
            }
        }
        if (*v >= '0' && *v <= '9' && atoi(v) < k_defs[i].n) g_cheat[i] = atoi(v);
        return 1;
    }
    return 0;
}
/* the ones not as the game has them, for the log */
void cheats_describe(char *out, size_t n) {
    size_t o = 0;
    out[0] = 0;
    for (int i = 0; i < CH_N && o + 1 < n; i++)
        if (g_cheat[i]) o += (size_t)snprintf(out + o, n - o, "%s%s=%s", o ? ", " : "", k_defs[i].key, cheats_word(i, g_cheat[i]));
    if (!o) snprintf(out, n, "none");
}

/* ------------------------------------------------------------------ the words */
static inline uint32_t rd(const uint8_t *m, uint32_t a) { uint32_t v; memcpy(&v, m + a, 4); return v; }
static inline void wr(uint8_t *m, uint32_t a, uint32_t v) { memcpy(m + a, &v, 4); }

/* a word the choices write: kept as it was the first time, put back when let go */
typedef struct {
    uint32_t addr, orig;
    uint8_t held;
} Kept;
static void kept_write(uint8_t *m, Kept *k, uint32_t a, uint32_t v) {
    if (!k->held || k->addr != a) {
        k->addr = a;
        k->orig = rd(m, a);
        k->held = 1;
    }
    wr(m, a, v);
}
static void kept_release(uint8_t *m, Kept *k, int put_back) {
    if (k->held && put_back) wr(m, k->addr, k->orig);
    k->held = 0;
}

#define F_HEALTH 0x5306e0u
#define F_SPEED 0x52fb3cu
#define F_STRIDE 0x20d0u
#define V_7BARS 0x45dac000u    /* 7000.0 */
#define V_FATIGUED 0x447a0000u /* 1000.0 */
#define V_KI_HOLD 0x42b40000u  /* 90.0 */
#define V_FUSION 0x44e10000u   /* 1800.0 */
static const uint32_t k_speed[4] = {0, 0x3fc00000u, 0x40000000u, 0x40200000u};

/* each fighter's words that are settings rather than gauges: put back when the choice goes off */
enum { K_MAXBARS, K_BARS2, K_KIMAX, K_KIDRAIN, K_BODY, K_GLOW, K_N };
static Kept s_pk[2][K_N];

/* the game's tables: the stages' destroyed versions, the costumes' hidden characters */
static const struct { uint32_t a, v; } k_stage_words[] = {
    {0x44a64cu, 1}, {0x44a480u, 1}, {0x44a4d4u, 0x46}, {0x44a4d8u, 0x47}, {0x44a538u, 1}};
static const struct { uint32_t a, v; } k_costume_words[] = {
    {0x46efe0u, 0x076}, {0x46efe4u, 0x077},   /* Bubbles for Kid Buu's second */
    {0x46ecb0u, 0x197}, {0x46ecb4u, 0x198},   /* Goku with a scouter for Ginyu's second */
    {0x46f190u, 0x152}, {0x46f194u, 0x153},   /* Giru for the Saibaiman's second */
    {0x46f400u, 0x073}, {0x46f404u, 0x074},   /* Babidi for Pan's second */
    {0x46e6d0u, 0x20c}, {0x46e6d4u, 0x20d},   /* ghost Gotenks for Kid Gohan's third */
    {0x46ef80u, 0x08b}, {0x46ef84u, 0x08c},   /* Buuhan's ghost for Fat Buu's second */
    {0x46ec50u, 0x20e}, {0x46ec54u, 0x20f}};  /* ghost Gotenks SSJ3 with a scouter for Raditz's second */
#define N_STAGE_WORDS (int)(sizeof k_stage_words / sizeof k_stage_words[0])
#define N_COSTUME_WORDS (int)(sizeof k_costume_words / sizeof k_costume_words[0])
static Kept s_stage[N_STAGE_WORDS], s_costume[N_COSTUME_WORDS];

volatile uint32_t g_cheat_writes;

static void player_step(uint8_t *m, int p, int fight) {
    const int *c = &g_cheat[CH_P1 + p * PF_N];
    uint32_t h = F_HEALTH + F_STRIDE * (uint32_t)p;
    Kept *k = s_pk[p];
    if (!fight) {   /* (the fighters' words are the next fight's again) */
        for (int i = 0; i < K_N; i++) kept_release(m, &k[i], 0);
        return;
    }
    /* health */
    if (c[PF_HEALTH] == 1) {
        wr(m, h, V_7BARS);
        kept_write(m, &k[K_MAXBARS], h + 4, V_7BARS);
        kept_write(m, &k[K_BARS2], h + 8, V_7BARS);
    } else {
        if (c[PF_HEALTH] == 2) wr(m, h, 0);
        if (c[PF_HEALTH] == 3) kept_write(m, &k[K_MAXBARS], h + 4, V_7BARS);
        else kept_release(m, &k[K_MAXBARS], 1);
        kept_release(m, &k[K_BARS2], 1);
    }
    /* ki */
    if (c[PF_KI] == 1) wr(m, h + 0xc, V_7BARS);
    if (c[PF_KI] == 2) {
        wr(m, h + 0xc, 0);
        kept_write(m, &k[K_KIMAX], h + 0x10, 0);
    } else kept_release(m, &k[K_KIMAX], 1);
    if (c[PF_KI] == 3) kept_write(m, &k[K_KIDRAIN], h + 0x90, V_KI_HOLD);
    else kept_release(m, &k[K_KIDRAIN], 1);
    /* fatigue */
    if (c[PF_FATIGUE]) wr(m, h + 0x18, c[PF_FATIGUE] == 1 ? 0 : V_FATIGUED);
    /* Ultimate Body */
    if (c[PF_BODY]) kept_write(m, &k[K_BODY], h + 0x40, 0);
    else kept_release(m, &k[K_BODY], 1);
    /* speed: the game's own 1.0 made the choice's (any of the choices', when it changes); its 0 while it holds the
       fighter still, or another speed of its own, left alone (his code wrote it over all of them); back to 1.0 when
       switched off */
    {
        static uint32_t written[2];   /* (the speed last written, 0 none) */
        uint32_t a = F_SPEED + F_STRIDE * (uint32_t)p, cur = rd(m, a);
        if (c[PF_SPEED] && (cur == 0x3f800000u || (written[p] && cur == written[p]))) {
            written[p] = k_speed[c[PF_SPEED] & 3];
            wr(m, a, written[p]);
        } else if (!c[PF_SPEED] && written[p]) {
            if (cur == written[p]) wr(m, a, 0x3f800000u);
            written[p] = 0;
        }
    }
    /* the fusion's and Aura Burst's time */
    if (c[PF_FUSION]) wr(m, h + 0x268, V_FUSION);
    /* the Aura Burst's glow (one choice for both) */
    if (g_cheat[CH_AURA]) kept_write(m, &k[K_GLOW], h + 0xa4, 0);
    else kept_release(m, &k[K_GLOW], 1);
}

static void probe(const uint8_t *m) {
    for (int p = 0; p < 2; p++) {
        uint32_t h = F_HEALTH + F_STRIDE * (uint32_t)p;
        float f[10];
        uint32_t a[10] = {h, h + 4, h + 8, h + 0xc, h + 0x10, h + 0x18, h + 0x1c, h + 0x40, h + 0x90, h + 0x268};
        for (int i = 0; i < 10; i++) { uint32_t v = rd(m, a[i]); memcpy(&f[i], &v, 4); }
        uint32_t sp = rd(m, F_SPEED + F_STRIDE * (uint32_t)p), gl = rd(m, h + 0xa4);
        float fs;
        memcpy(&fs, &sp, 4);
        rt_log("cheat probe: player %d: health %.1f, %.1f, %.1f; ki %.1f, %.1f; +18 %.1f, +1c %.1f; body %.1f; "
               "ki drain %.1f; fusion %.1f; speed %.3f; glow %08x", p + 1, f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7],
               f[8], f[9], fs, gl);
    }
}

/* (ux.c's ux_step) each step of the game's */
void cheats_step(uint8_t *m, int fight) {
    static int probe_on = -1;
    static uint32_t n;
    if (probe_on < 0) probe_on = getenv("IW_CHEAT_PROBE") && atoi(getenv("IW_CHEAT_PROBE")) != 0;
    n++;
    for (int i = 0; i < N_STAGE_WORDS; i++) {
        if (g_cheat[CH_STAGES]) kept_write(m, &s_stage[i], k_stage_words[i].a, k_stage_words[i].v);
        else kept_release(m, &s_stage[i], 1);
    }
    for (int i = 0; i < N_COSTUME_WORDS; i++) {
        if (g_cheat[CH_COSTUMES]) kept_write(m, &s_costume[i], k_costume_words[i].a, k_costume_words[i].v);
        else kept_release(m, &s_costume[i], 1);
    }
    for (int p = 0; p < 2; p++) player_step(m, p, fight);
    if (probe_on && fight && !(n % 60u)) probe(m);
}

/* (config/hle.txt) GroundMinigameTimer: with the clock stopped, the time gone by kept as it was (his code leaves out
   the instruction that stores it, 0x2f3a6c) */
void F_002f39d0(CPU *restrict c, uint8_t *restrict m);
void hle_mission_clock(CPU *restrict c, uint8_t *restrict m) {
    if (!g_cheat[CH_MCLOCK]) {
        F_002f39d0(c, m);
        return;
    }
    uint32_t base = rd(m, IW_GP - 0x7380u);
    if (!base || base + 0x8ba0u > IW_RAM_SIZE) {
        F_002f39d0(c, m);
        return;
    }
    uint32_t kept = rd(m, base + 0x8b9cu);
    F_002f39d0(c, m);
    wr(m, base + 0x8b9cu, kept);
}
