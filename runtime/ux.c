/*
 * The port's own settings (build 232): what the player chooses, kept in ux0:data/iw/settings.txt (the PC build:
 * IW_DATA's settings.txt), changed in the game with the settings screen (hold SELECT: below).
 *
 *   menus=stretched | border | black   the menus (all but a fight, a Dragon Mission field and the films) across
 *                                       the 16:9 screen as before (the default), or 4:3 in the middle with a
 *                                       border or black bars at the sides (the border: bars.c, z3xox's gold from
 *                                       the PC Tenkaichi3Decomp, or the player's own bars/trim.png and fill.png)
 *   hud=edges | middle | stretched     a fight's HUD in 16:9: each piece its 4:3 shape, kept at its own side (the
 *                                       default); in the middle as in 4:3; or stretched as before
 *   unlock_all=0 | 1                   every fighter, stage and capsule and the most Zenni for each save loaded
 *                                       (below)
 *
 * The tests' environment overrides them (IW_MENUS, IW_HUD, IW_UNLOCK_ALL: the same words, or 0 / 1 / 2).
 *
 * The HUD. In 16:9 (wide.c) the game's 3D is projected for the wider screen but its 2D is still laid out in the
 * 640-pixel frame that the screen stretches by a third: the health bars, the gauges, the faces and the timer came
 * out a third too wide. The 2D goes through the game's immediate-mode packets (0x131350 / 0x130d80 begin a batch:
 * a DMA tag, a GIF tag and A+D register writes; 0x1319f0 and its kin add vertices; 0x132310 ends it, patching the
 * counts in, and sends it unless batches are being gathered). While the fight's HUD is drawn (Battle_HudDrawAll
 * 0x2562a0 and Battle_TimerDrawSprites 0x2428b0, both from "FIX DRAW" 0x243030), each batch's vertices are narrowed
 * as it ends, by the 4:3 width over the screen's (725.3 / 960), about the screen's left edge for a piece in its left
 * half and the right edge for one in its right half (hud=edges), or about its middle (the timer, and everything with
 * hud=middle). A piece three quarters of the screen wide or more is left as it is (a band, a fill).
 */
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "target.h"

/* ------------------------------------------------------------------ the settings */
/* (cheats.c) the extras and cheats */
int cheats_count(void);
const char *cheats_key(int i);
const char *cheats_name(int i);
int cheats_values(int i);
const char *cheats_label(int i, int v);
const char *cheats_word(int i, int v);
const char *cheats_help(int i);
int *cheats_var(int i);
int cheats_setting(const char *k, const char *v);
void cheats_describe(char *out, size_t n);
void cheats_step(uint8_t *m, int fight);
static int s_loaded;
static int s_menus;       /* 0 stretched, 1 4:3 with a border, 2 4:3 with black bars */
static int s_hud;         /* 0 edges, 1 middle, 2 stretched */
static int s_unlock;      /* 0 / 1 */
static int s_pace;        /* (build 254) fights: 0 as fast as the threads keep up (up to 60), 1 an even pace (tasks.c IW_DEC_EVEN) */
static const char *const k_menus[3] = {"stretched", "border", "black"};
static const char *const k_pace[2] = {"fast", "even"};
static int s_touch;       /* (build 258, players' feedback) L2 / R2: 0 the rear touch pad's halves, 1 the screen's */
static int s_res;         /* (build 258, players' feedback) the resolution pictures are drawn at: 100, 90, 80 or 70% of the
                             screen's (gs_gles.c res_init, read once at the start: a change takes effect at the next start) */
static const char *const k_res[4] = {"100", "90", "80", "70"};
static const int k_res_pct[4] = {100, 90, 80, 70};
static const char *const k_touch[2] = {"rear", "front"};
static const char *const k_hud[3] = {"edges", "middle", "stretched"};

static int word_of(const char *v, const char *const *w, int n, int def) {
    while (*v == ' ' || *v == '\t') v++;
    for (int i = 0; i < n; i++) {
        size_t l = strlen(w[i]);
        if (!strncmp(v, w[i], l)) return i;
    }
    if (*v >= '0' && *v <= '9') {
        int k = atoi(v);
        return k >= 0 && k < n ? k : def;
    }
    return def;
}

/* (a test's IW_MENUS / IW_HUD / IW_UNLOCK_ALL: its changes to settings-test.txt, the player's file left alone) */
static int settings_tested(void) { return getenv("IW_MENUS") || getenv("IW_HUD") || getenv("IW_UNLOCK_ALL"); }
static void settings_path(char *out, size_t n) {
    snprintf(out, n, "%s/settings%s.txt", plat_data_dir(), settings_tested() ? "-test" : "");
}

static void settings_load(void) {
    if (s_loaded) return;
    s_loaded = 1;
    char p[256], line[160];
    settings_path(p, sizeof p);
    FILE *f = fopen(p, "r");
    if (f) {
        while (fgets(line, sizeof line, f)) {
            char *eq = strchr(line, '=');
            if (line[0] == '#' || !eq) continue;
            *eq = 0;
            const char *k = line, *v = eq + 1;
            if (!strcmp(k, "menus")) s_menus = word_of(v, k_menus, 3, 0);
            else if (!strcmp(k, "hud")) s_hud = word_of(v, k_hud, 3, 0);
            else if (!strcmp(k, "unlock_all")) s_unlock = atoi(v) != 0;
            else if (!strcmp(k, "fight_pace")) s_pace = word_of(v, k_pace, 2, 0);
            else if (!strcmp(k, "l2r2")) s_touch = word_of(v, k_touch, 2, 0);
            else if (!strcmp(k, "resolution")) s_res = word_of(v, k_res, 4, 0);
            else cheats_setting(k, v);   /* (cheats.c: the extras and cheats) */
        }
        fclose(f);
    }
    const char *e;
    if ((e = getenv("IW_MENUS"))) s_menus = word_of(e, k_menus, 3, s_menus);
    if ((e = getenv("IW_HUD"))) s_hud = word_of(e, k_hud, 3, s_hud);
    if ((e = getenv("IW_UNLOCK_ALL"))) s_unlock = atoi(e) != 0;
    if ((e = getenv("IW_L2R2"))) s_touch = word_of(e, k_touch, 2, s_touch);
    if ((e = getenv("IW_RESOLUTION"))) s_res = word_of(e, k_res, 4, s_res);   /* (tests: 100, 90, 80, 70) */
    if ((e = getenv("IW_CHEATS"))) {   /* (build 260, tests: "p1_health=infinite;p1_ki=infinite", over the file's) */
        char buf[256], *save = NULL;
        snprintf(buf, sizeof buf, "%s", e);
        for (char *t = strtok_r(buf, ";", &save); t; t = strtok_r(NULL, ";", &save)) {
            char *q = strchr(t, '=');
            if (q) { *q = 0; cheats_setting(t, q + 1); }
        }
    }
    char ch[400];
    cheats_describe(ch, sizeof ch);
    rt_log("settings (%s%s): menus %s, HUD %s, fights' pace %s, L2 / R2 %s touch, Unlock All %s; extras and cheats: %s", p,
           f ? "" : ", not there: the defaults", k_menus[s_menus], k_hud[s_hud], k_pace[s_pace], k_touch[s_touch],
           s_unlock ? "on" : "off", ch);
}

void ux_settings_save(void) {
    char p[256], t[260];
    settings_path(p, sizeof p);
    snprintf(t, sizeof t, "%s.tmp", p);
    FILE *f = fopen(t, "w");
    if (!f) {
        rt_log("settings: %s could not be written", t);
        return;
    }
    fprintf(f, "# Infinite World: the port's settings (changed in the game: Options > Vita Settings, or hold SELECT)\n");
    fprintf(f, "# menus=stretched|border|black  hud=edges|middle|stretched  fight_pace=fast|even  resolution=100|90|80|70\n");
    fprintf(f, "# l2r2=rear|front  unlock_all=0|1\n");
    fprintf(f, "menus=%s\nhud=%s\nfight_pace=%s\nresolution=%s\nl2r2=%s\nunlock_all=%d\n", k_menus[s_menus], k_hud[s_hud],
            k_pace[s_pace], k_res[s_res], k_touch[s_touch], s_unlock);
    fprintf(f, "# extras and cheats (cheats.c): the first word of each choice is the game as it is\n");
    for (int i = 0; i < cheats_count(); i++) fprintf(f, "%s=%s\n", cheats_key(i), cheats_word(i, *cheats_var(i)));
    fclose(f);
    remove(p);
    if (rename(t, p) != 0) rt_log("settings: %s could not be renamed to %s", t, p);
    else {
        char ch[400];
        cheats_describe(ch, sizeof ch);
        rt_log("settings saved: menus %s, HUD %s, fights' pace %s, L2 / R2 %s touch, Unlock All %s; extras and cheats: %s",
               k_menus[s_menus], k_hud[s_hud], k_pace[s_pace], k_touch[s_touch], s_unlock ? "on" : "off", ch);
    }
}

int ux_menus(void) { settings_load(); return s_menus; }
int ux_hud(void) { settings_load(); return s_hud; }
int ux_unlock_all(void) { settings_load(); return s_unlock; }
int ux_touch_front(void) { settings_load(); return s_touch; }
int ux_res_pct(void) { settings_load(); return k_res_pct[s_res]; }   /* (gs_gles.c res_init, once) */   /* (plat_vita.c: L2 / R2 on the screen's halves) */
/* (tasks.c, each drawn step of a fight) the even pace asked for: the setting, or IW_DEC_EVEN for tests */
int ux_fight_even(void) {
    static int env = -2;
    if (env == -2) env = getenv("IW_DEC_EVEN") ? atoi(getenv("IW_DEC_EVEN")) > 0 : -1;
    if (env >= 0) return env;
    settings_load();
    return s_pace;
}
void ux_set_menus(int v) { settings_load(); s_menus = v < 0 || v > 2 ? 0 : v; }
void ux_set_hud(int v) { settings_load(); s_hud = v < 0 || v > 2 ? 0 : v; }
const char *ux_menus_word(int v) { return k_menus[v < 0 || v > 2 ? 0 : v]; }
const char *ux_hud_word(int v) { return k_hud[v < 0 || v > 2 ? 0 : v]; }

/* ------------------------------------------------------------------ the fight's HUD */
void F_00132310(CPU *restrict c, uint8_t *restrict m);
void F_002562a0(CPU *restrict c, uint8_t *restrict m);
void F_002428b0(CPU *restrict c, uint8_t *restrict m);

#define GPA(o) ((IW_GP - (o)) & (IW_RAM_SIZE - 1u))
#define PRIM_OPEN GPA(0x777cu)   /* gp-0x777c: the open batch's kind (-1: none; odd: a VU1 batch, not A+D) */
#define PRIM_HEAD GPA(0x7770u)   /* gp-0x7770: its DMA tag (the GIF tag 16 bytes on, its A+D writes after that) */
#define PRIM_PUT GPA(0x77c8u)    /* gp-0x77c8: the packet buffer's write pointer */
#define SCREEN_W GPA(0x75bcu)    /* gp-0x75bc: the screen's width (0x133a30's full-screen fill) */

static int s_hud_ctx;            /* 0 not the HUD, 1 the players' panels, 2 the timer */
static uint32_t s_foreign;       /* a batch open before the HUD's draw began (not the HUD's) */
volatile uint32_t g_ux_hud_batches, g_ux_hud_wide;   /* (the log) batches narrowed; left as they were (wide) */

static inline uint32_t rw(const uint8_t *m, uint32_t a) {
    uint32_t v;
    memcpy(&v, m + (a & (IW_RAM_SIZE - 1u)), 4);
    return v;
}

/* the 4:3 width over the screen's: 544 * 4 / 3 over 960 */
#define HUD_K 0.7555556f

static void hud_narrow(uint8_t *m) {
    uint32_t kind = rw(m, PRIM_OPEN);
    if (kind == ~0u || (kind & 1u)) return;
    uint32_t head = rw(m, PRIM_HEAD) & (IW_RAM_SIZE - 1u), put = rw(m, PRIM_PUT) & (IW_RAM_SIZE - 1u);
    if (head == s_foreign || put <= head + 0x20u || put - head > 0x10000u || (head & 15u)) return;
    uint32_t x0 = 0xffffu, x1 = 0, n = 0;
    for (uint32_t a = head + 0x20u; a + 16u <= put; a += 16u) {
        uint32_t r0 = rw(m, a + 8u), r1 = rw(m, a + 12u);
        if (r1 || (r0 != 4u && r0 != 5u && r0 != 0xcu && r0 != 0xdu)) continue;
        uint32_t x = rw(m, a) & 0xffffu;
        if (x < x0) x0 = x;
        if (x > x1) x1 = x;
        n++;
    }
    if (!n) return;
    uint32_t w = rw(m, SCREEN_W);
    if (w < 256u || w > 1024u) w = 640u;
    const float mid = 32768.0f, half = (float)(w * 8u);   /* (12.4 fixed point, the screen centred on 2048) */
    if ((float)(x1 - x0) >= 1.5f * half) {
        g_ux_hud_wide++;
        return;
    }
    float pivot = mid;
    if (s_hud_ctx == 1 && s_hud == 0)
        pivot = 0.5f * (float)(x0 + x1) < mid ? mid - half : mid + half;
    for (uint32_t a = head + 0x20u; a + 16u <= put; a += 16u) {
        uint32_t r0 = rw(m, a + 8u), r1 = rw(m, a + 12u);
        if (r1 || (r0 != 4u && r0 != 5u && r0 != 0xcu && r0 != 0xdu)) continue;
        uint8_t *p = m + a;
        uint16_t x;
        memcpy(&x, p, 2);
        float nx = pivot + ((float)x - pivot) * HUD_K;
        x = (uint16_t)(nx < 0.0f ? 0 : nx > 65535.0f ? 65535 : (int)(nx + 0.5f));
        memcpy(p, &x, 2);
    }
    g_ux_hud_batches++;
}

static void hud_begin(uint8_t *m, int ctx) {
    uint32_t kind = rw(m, PRIM_OPEN);
    s_foreign = kind == ~0u ? ~0u : rw(m, PRIM_HEAD) & (IW_RAM_SIZE - 1u);
    s_hud_ctx = ctx;
}

static void hud_end(uint8_t *m) {
    hud_narrow(m);   /* (a batch the HUD left open: its vertices are in) */
    uint32_t kind = rw(m, PRIM_OPEN);
    s_foreign = kind == ~0u ? ~0u : rw(m, PRIM_HEAD) & (IW_RAM_SIZE - 1u);
    s_hud_ctx = 0;
}

static int hud_on(void) {
    settings_load();
    return iw_wide() && s_hud != 2;
}

#ifndef PLATFORM_VITA
/* (the PC: IW_UX_STATS=1) a fight's other 2D batches by task: how many, where */
typedef struct { uint32_t task, n, x0, x1, wmin, wmax; } BStat;
static BStat s_bst[48];
static void batch_stat(uint8_t *m) {
    static int on = -1;
    if (on < 0) on = getenv("IW_UX_STATS") != NULL;
    extern int g_in_fight;
    extern volatile uint32_t g_task_cur;
    if (!on || !g_in_fight) return;
    uint32_t kind = rw(m, PRIM_OPEN);
    if (kind == ~0u || (kind & 1u)) return;
    uint32_t head = rw(m, PRIM_HEAD) & (IW_RAM_SIZE - 1u), put = rw(m, PRIM_PUT) & (IW_RAM_SIZE - 1u);
    if (put <= head + 0x20u || put - head > 0x10000u) return;
    uint32_t x0 = 0xffffu, x1 = 0;
    for (uint32_t a = head + 0x20u; a + 16u <= put; a += 16u) {
        uint32_t r0 = rw(m, a + 8u), r1 = rw(m, a + 12u);
        if (r1 || (r0 != 4u && r0 != 5u && r0 != 0xcu && r0 != 0xdu)) continue;
        uint32_t x = rw(m, a) & 0xffffu;
        if (x < x0) x0 = x;
        if (x > x1) x1 = x;
    }
    if (x1 < x0) return;
    for (int i = 0; i < 48; i++) {
        BStat *b = &s_bst[i];
        if (b->n && b->task != g_task_cur) continue;
        if (!b->n) { b->task = g_task_cur; b->x0 = 0xffffu; b->wmin = 0xffffu; }
        b->n++;
        if (x0 < b->x0) b->x0 = x0;
        if (x1 > b->x1) b->x1 = x1;
        if (x1 - x0 < b->wmin) b->wmin = x1 - x0;
        if (x1 - x0 > b->wmax) b->wmax = x1 - x0;
        return;
    }
}
void ux_batch_stats_log(void) {
    for (int i = 0; i < 48 && s_bst[i].n; i++) {
        BStat *b = &s_bst[i];
        rt_log("ux: fight 2D batches of task %06x (%s): %u, x %.0f..%.0f, widths %.0f..%.0f", b->task, guest_fn_name(b->task),
               b->n, b->x0 / 16.0 - 1728.0, b->x1 / 16.0 - 1728.0, b->wmin / 16.0, b->wmax / 16.0);
    }
    memset(s_bst, 0, sizeof s_bst);
}
#endif

/* The fight's popups, drawn by their own tasks (tasks.c's task_call tells each task's start): the hit and damage
   counters, the moves' names, the icons (0x244e80 .. 0x246de0: Menu_UpdateIconPopupA_Task, ..B_Task,
   Menu_UpdateBackgroundPopup_Task, Menu_SkipPopupOnButton, Menu_UpdatePopupTask, Menu_PopupFlushOnButton,
   Battle_HitCounterFlushOnButton_A / B / C, Battle_DamageCounterFlushOnButton_A / B): each batch narrowed as the
   players' panels are, at the side of the screen it is on. Only in a fight. */
static int s_task_ctx;
void ux_task_start(uint8_t *m, uint32_t target) {
    switch (target) {
    case 0x244e80u: case 0x245220u: case 0x2454a0u: case 0x2455c0u: case 0x245790u: case 0x246410u:
    case 0x246500u: case 0x2465f0u: case 0x246c20u: case 0x246d00u: case 0x246de0u:
        break;
    default:
        if (s_task_ctx) {   /* (the popups' tasks over: tasks do not nest, and the HUD's own draws come in a task) */
            s_task_ctx = 0;
            hud_end(m);
        }
        return;
    }
    extern int g_in_fight;
    if (!g_in_fight || !hud_on() || s_hud_ctx) return;
    if (!s_task_ctx) hud_begin(m, 1);
    s_task_ctx = 1;
}

/* (config/hle.txt) every call of 0x132310, the 2D batch's end */
void hle_prim2d_end(CPU *restrict c, uint8_t *restrict m) {
    if (s_hud_ctx) hud_narrow(m);
#ifndef PLATFORM_VITA
    else batch_stat(m);
#endif
    F_00132310(c, m);
}

/* Battle_HudDrawAll 0x2562a0: the players' panels (faces, health, Ki, the gauges' segments, the fusion icons) */
void hle_hud_draw(CPU *restrict c, uint8_t *restrict m) {
    if (!hud_on()) {
        F_002562a0(c, m);
        return;
    }
    hud_begin(m, 1);
    F_002562a0(c, m);
    hud_end(m);
}

/* Battle_TimerDrawSprites 0x2428b0: the timer, in the middle */
void hle_timer_draw(CPU *restrict c, uint8_t *restrict m) {
    if (!hud_on()) {
        F_002428b0(c, m);
        return;
    }
    hud_begin(m, 2);
    F_002428b0(c, m);
    hud_end(m);
}

/* ------------------------------------------------------------------ Unlock All
 * IW keeps everything the player unlocks as capsules: a byte per capsule of the game's table (gp-0x7bc0: [0] loaded,
 * [2] its header, +4 the count; Capsule_LoadAndInitData 0x2ab3f0), 0x80 on sale at Babidi's shop, 0xe0 owned
 * (Babidy_sShopAcceptX's purchase ORs 0xe0 in, then Capsule_UpdateUnlockFlags 0x2aaf00 puts on sale what that
 * opens). The fighters (CapsuleCharactersModeration 0x2aae20 via Char_BuildUnlockMasks 0x2db4d0), the stages
 * (CapsuleStagesModeration 0x2aad80) and the costumes (ExtraCostumes_CapsulesModeration 0x2aab80) are capsules too.
 * Two copies: the game's progress at 0x5c0c90 (0x4080 bytes: the capsules at +0xc4, 0x580 of them; the Zenni at +0xbc;
 * Char_LoadRecordFromSave 0x2acff0 fills it from a save) and the saves read from the memory cards' two slots at
 * 0x5cb090 + 0x4320 * slot (the file's own layout: the capsules at +0x671, the Zenni at +0xbf4; gp-0x7200 + 4 * slot
 * & 0x7fff is 4 when one is there; the character select's and the shop's checks read these).
 * While on, once a save is loaded (a slot's save the same as the progress's: its 0x24 bytes at +0x30 / +0x80), every
 * capsule is owned and the Zenni at 9,999,999, in both, outside fights, twice a second. The first time, the save's
 * own capsules and Zenni are copied aside (unlock-backup.bin in the data folder); turned off, they are put back from
 * that copy (then the game's own save keeps them, as it kept the unlocks). */
#define ST_BASE 0x5c0c90u
#define ST_CAPS 0xc4u
#define ST_MONEY 0xbcu
#define ST_ID 0x80u
#define SL_BASE 0x5cb090u
#define SL_SIZE 0x4320u
#define SL_CAPS 0x671u
#define SL_MONEY 0xbf4u
#define SL_ID 0x30u
#define SL_STATE GPA(0x7200u)
#define CAP_TAB GPA(0x7bc0u)
#define N_CAPS 0x580u
#define ZENNI_MAX 9999999u

typedef struct {
    char magic[4];       /* "IWU1" */
    uint32_t count;      /* the capsules' count */
    uint32_t money;
    uint8_t id[0x24];
    uint8_t caps[N_CAPS];
} UnlockBackup;

static int s_unlock_undo;            /* turned off: the copy to be put back (the game thread, at its next step) */
static int s_backed;                 /* the copy is there (or was found) */
volatile uint32_t g_ux_unlock_applied;

static void backup_path(char *out, size_t n) {   /* (the tests': a copy of their own) */
    snprintf(out, n, "%s/unlock-backup%s.bin", plat_data_dir(), settings_tested() ? "-test" : "");
}

int ux_unlock_backup_there(void) {
    char p[256];
    backup_path(p, sizeof p);
    FILE *f = fopen(p, "rb");
    if (f) fclose(f);
    return f != NULL;
}

static uint32_t caps_count(const uint8_t *m) {
    uint32_t t = rw(m, CAP_TAB) & (IW_RAM_SIZE - 1u);
    if (!t || !rw(m, t)) return 0;
    uint32_t h = rw(m, t + 8u) & (IW_RAM_SIZE - 1u);
    if (!h) return 0;
    uint32_t n = rw(m, h + 4u);
    return n > N_CAPS ? N_CAPS : n;
}

/* the slots whose save is the one the progress came from (bit per slot) */
static int own_slots(const uint8_t *m) {
    int k = 0;
    for (int s = 0; s < 2; s++)
        if ((rw(m, SL_STATE + 4u * s) & 0x7fffu) == 4u &&
            !memcmp(m + SL_BASE + SL_SIZE * s + SL_ID, m + ST_BASE + ST_ID, 0x24))
            k |= 1 << s;
    return k;
}

static void unlock_apply(uint8_t *m, uint32_t base, uint32_t caps, uint32_t money, uint32_t n) {
    uint8_t *c = m + base + caps;
    for (uint32_t i = 1; i < n; i++)
        if ((c[i] & 0xe0u) != 0xe0u) c[i] = (uint8_t)((c[i] & 0x1fu) | 0xe0u);
    if (rw(m, base + money) != ZENNI_MAX) {
        uint32_t z = ZENNI_MAX;
        memcpy(m + base + money, &z, 4);
    }
}

static void unlock_undo(uint8_t *m) {
    char p[256];
    backup_path(p, sizeof p);
    static UnlockBackup b;
    FILE *f = fopen(p, "rb");
    int ok = f && fread(&b, sizeof b, 1, f) == 1 && !memcmp(b.magic, "IWU1", 4) && b.count <= N_CAPS;
    if (f) fclose(f);
    if (!ok) {
        rt_log("Unlock All off: no copy of the save from before (%s): what is unlocked stays", p);
        return;
    }
    int sl = own_slots(m);
    memcpy(m + ST_BASE + ST_CAPS, b.caps, N_CAPS);
    memcpy(m + ST_BASE + ST_MONEY, &b.money, 4);
    for (int s = 0; s < 2; s++)
        if (sl & (1 << s)) {
            memcpy(m + SL_BASE + SL_SIZE * s + SL_CAPS, b.caps, N_CAPS);
            memcpy(m + SL_BASE + SL_SIZE * s + SL_MONEY, &b.money, 4);
        }
    remove(p);
    s_backed = 0;
    rt_log("Unlock All off: the save's own capsules and Zenni (%u) put back (slots %d)", b.money, sl);
}

static void unlock_backup(const uint8_t *m, uint32_t n) {
    static int fails;
    if (s_backed || fails >= 3) return;
    if (ux_unlock_backup_there()) {
        s_backed = 1;
        return;
    }
    static UnlockBackup b;
    memcpy(b.magic, "IWU1", 4);
    b.count = n;
    memcpy(&b.money, m + ST_BASE + ST_MONEY, 4);
    memcpy(b.id, m + ST_BASE + ST_ID, 0x24);
    memcpy(b.caps, m + ST_BASE + ST_CAPS, N_CAPS);
    char p[256], t[260];
    backup_path(p, sizeof p);
    snprintf(t, sizeof t, "%s.tmp", p);
    FILE *f = fopen(t, "wb");
    int ok = f && fwrite(&b, sizeof b, 1, f) == 1;
    if (f) fclose(f);
    if (ok && rename(t, p) == 0) {
        s_backed = 1;
        rt_log("Unlock All: the save's own capsules and Zenni (%u) copied to %s", b.money, p);
    } else {
        rt_log("Unlock All: the copy of the save could not be written (%s)%s", t, ++fails >= 3 ? ": not unlocked" : "");
    }
}

/* (build 260, tests) IW_DM_FORCE=n: Dragon Mission's next battle point started as the mission record n of the game's
   table (0x476cd0, 0x60 bytes each: its stage at halfword 4, player 1's fighter and form at 11 / 12, player 2's at 29 /
   30; records 0-95 the story's battles, e.g. 36 Goku against Frieza on Namek, 37 Super Saiyan Goku against him on
   Namek destroyed), for reaching a story battle without the story before it (the players' planet scenes). The story
   map's state (gp - 0x7064) gives a started battle point's record by its +0x10 (and +0x14 non-zero for a battle):
   written while its mission menu (task 0x2fbb30) is up. Test builds only (env.txt). */
static int task_running(const uint8_t *m, uint32_t fn) {
    uint32_t n, v;
    memcpy(&n, m + 0x4acd58u, 4);
    for (int k = 0; k < 256 && n && (n & 0x1FFFFFFu) != 0x4acd70u; k++) {
        memcpy(&v, m + ((n + 0x1cu) & 0x1FFFFFFu), 4);
        if (v == fn) return 1;
        memcpy(&n, m + ((n + 0x28u) & 0x1FFFFFFu), 4);
    }
    return 0;
}
static void dm_force_step(uint8_t *m) {
    static int want = -2;
    if (want == -2) {
        const char *e = getenv("IW_DM_FORCE");
        want = e ? atoi(e) : -1;
    }
    if (want < 0) return;
    uint32_t st = rw(m, GPA(0x7064u));
    if (!st || st >= IW_RAM_SIZE - 0x400u) return;
    static uint32_t last[3] = {~0u, ~0u, ~0u};
    uint32_t now[3] = {rw(m, st + 0x10u), rw(m, st + 0x14u), rw(m, st + 0x18u)};
    if (memcmp(now, last, sizeof now)) {
        memcpy(last, now, sizeof now);
        rt_log("dm force: story map state %06x: +0x10 %u +0x14 %u +0x18 %x (menu %d)", st, now[0], now[1], now[2],
               task_running(m, 0x2fbb30u));
    }
    if (!task_running(m, 0x2fbb30u)) return;
    if (now[0] != (uint32_t)want || now[1] == 0) {
        uint32_t one = 1, w = (uint32_t)want;
        memcpy(m + st + 0x10u, &w, 4);
        if (!now[1]) memcpy(m + st + 0x14u, &one, 4);
        rt_log("dm force: the mission menu's battle made record %d (+0x14 %u)", want, rw(m, st + 0x14u));
    }
}

/* (tasks.c) each step of the game's */
extern int pad_dm_field(void);
#ifndef PLATFORM_VITA
void ux_batch_stats_log(void);
#endif
volatile int g_ux_menu43;   /* (gs_gles.c's present, wide.c's projection) 1 / 2: this step's picture in 4:3 */
static void options_rows_step(uint8_t *m);
void ux_step(uint8_t *m, int fight) {
    static uint32_t n_step;
    n_step++;
    settings_load();
    {   /* (not in a fight, nor in Dragon Mission's fields: pad.c) */
        g_ux_menu43 = iw_wide() && s_menus && !fight && !pad_dm_field() ? s_menus : 0;
    }
    cheats_step(m, fight);
    options_rows_step(m);
    dm_force_step(m);
#ifndef PLATFORM_VITA
    if (!(n_step % 600u)) {
        extern volatile uint32_t g_ux_proj43, g_ux_proj169, g_ux_borders;
        rt_log("ux: step %u, fight %d, menus 4:3 %d; projections built 4:3 %u, 16:9 %u; borders %u; HUD batches %u (wide %u)",
               n_step, fight, g_ux_menu43, g_ux_proj43, g_ux_proj169, g_ux_borders, g_ux_hud_batches, g_ux_hud_wide);
        ux_batch_stats_log();
    }
#endif
    if (s_unlock_undo) {
        s_unlock_undo = 0;
        unlock_undo(m);
    }
    if (!s_unlock || fight || (n_step & 31u)) return;
    uint32_t n = caps_count(m);
    int sl = n ? own_slots(m) : 0;
    if (!sl) return;
    unlock_backup(m, n);
    if (!s_backed) return;   /* (no copy, no unlock: it could not be undone) */
    unlock_apply(m, ST_BASE, ST_CAPS, ST_MONEY, n);
    for (int s = 0; s < 2; s++)
        if (sl & (1 << s)) unlock_apply(m, SL_BASE + SL_SIZE * s, SL_CAPS, SL_MONEY, n);
    if (!g_ux_unlock_applied++)
        rt_log("Unlock All: every capsule (%u) owned, %u Zenni (the progress and memory card slots %d)", n, ZENNI_MAX, sl);
}

/* the settings screen's switch: off puts the copy back at the game's next step */
void ux_unlock_toggle(int on) {
    settings_load();
    if (s_unlock && !on) s_unlock_undo = 1;
    s_unlock = on != 0;
    g_ux_unlock_applied = 0;
}

/* ------------------------------------------------------------------ the settings screen
 * Held SELECT (0.7 s) opens it over the game, anywhere (in a fight, pause first: the game goes on meanwhile); a
 * shorter press goes to the game as it was (on its release, a tenth of a second). While it is up the game gets no
 * buttons and the sticks at rest. Up / Down choose a row, Left / Right change it (the menus and the HUD at once, to
 * be seen behind; Unlock All waits for CROSS), SELECT or CIRCLE close it, and the settings are written then. It is
 * drawn by the port (gs_gles.c's present: ux_overlay_*), in its own 8 x 8 font doubled, on a picture made here when
 * something on it changes. */
#include "ux_font.h"
#define OV_W 800
#define OV_H 440
#define OV_SCALE 2
static uint32_t s_ov_buf[2][OV_W * OV_H];
static volatile int s_ov_pub = -1;         /* the picture the render thread draws (-1 none yet) */
volatile uint32_t g_ux_ov_ver;             /* bumped with each new picture */
volatile int g_ux_ov_on;                   /* the screen is up */
static int s_ov_row, s_ov_pend = -1, s_ov_dirty;
static int s_sel_state;                    /* 0 up, 1 down (not yet a hold), 2 the hold that opened the screen */
static uint64_t s_sel_t0, s_sel_tap_until;
static uint32_t s_ov_prev;
static uint32_t s_ov_swallow;              /* the buttons held as the screen closed: not the game's till let go */
static int s_saved_menus, s_saved_hud, s_saved_unlock, s_saved_pace, s_saved_touch, s_saved_res, s_saved_cheat[32];
static int s_ov_top;                       /* (build 238) the first line shown: the list scrolls */
static int s_ov_from_options;              /* (build 239) opened from the Options menu's "Vita Settings" row */
static int s_inject_cross;                 /* (build 239) CROSS given to the game for this many reads: its Screen page */
static uint32_t s_ov_cross_prev;           /* (build 239) the last read's buttons, for CROSS's press on that row */
static volatile int s_vs_page;             /* (build 243) the Vita Settings page: 0 not shown, 1 shown under its row, 2 open */

/* (build 238) the screen's lines: section titles, the port's three settings and the extras and cheats (cheats.c) */
enum { L_HEAD, L_MENUS, L_HUD, L_UNLOCK, L_CHEAT, L_GAMESCREEN, L_PACE, L_TOUCH, L_RES };
typedef struct {
    int kind;
    const char *name;   /* (a title's text) */
    int ch;             /* (a cheat's number in cheats.c) */
} OvLine;
static const OvLine k_lines[] = {
    {L_HEAD, "DISPLAY", 0}, {L_MENUS, "Menus", 0}, {L_HUD, "Fight HUD", 0}, {L_PACE, "Fight frame rate", 0}, {L_RES, "Resolution", 0},
    {L_CHEAT, 0, 0},
    {L_GAMESCREEN, "Screen", 0},
    {L_HEAD, "EXTRAS", 0}, {L_UNLOCK, "Unlock All", 0}, {L_CHEAT, 0, 1}, {L_CHEAT, 0, 2}, {L_CHEAT, 0, 3},
    {L_HEAD, "CHEATS: PLAYER 1 (YOU)", 0}, {L_CHEAT, 0, 4}, {L_CHEAT, 0, 5}, {L_CHEAT, 0, 6}, {L_CHEAT, 0, 7},
    {L_CHEAT, 0, 8}, {L_CHEAT, 0, 9},
    {L_HEAD, "CHEATS: PLAYER 2 (THE OPPONENT)", 0}, {L_CHEAT, 0, 10}, {L_CHEAT, 0, 11}, {L_CHEAT, 0, 12},
    {L_CHEAT, 0, 13}, {L_CHEAT, 0, 14}, {L_CHEAT, 0, 15},
};
#define N_LINES (int)(sizeof k_lines / sizeof k_lines[0])
#define OV_VIS 11      /* lines shown at once */
#define OV_LINE_Y 44
#define OV_LINE_H 24

static void ov_fill(uint32_t *b, int x0, int y0, int w, int h, uint32_t c) {
    for (int y = y0; y < y0 + h && y < OV_H; y++)
        for (int x = x0; x < x0 + w && x < OV_W; x++)
            if (x >= 0 && y >= 0) b[y * OV_W + x] = c;
}
/* text at (x, y) in the picture's pixels; returns the x after it */
static int ov_text(uint32_t *b, int x, int y, const char *t, uint32_t col) {
    for (; *t; t++, x += 8 * OV_SCALE) {
        const unsigned char *g = k_ux_font[(unsigned char)*t];
        for (int r = 0; r < 8; r++)
            for (int k = 0; k < 8; k++)
                if (g[r] & (0x80 >> k))
                    ov_fill(b, x + k * OV_SCALE, y + r * OV_SCALE, OV_SCALE, OV_SCALE, col);
    }
    return x;
}
/* a paragraph broken at spaces into lines of at most n letters */
static int ov_para(uint32_t *b, int x, int y, int n, const char *t, uint32_t col) {
    char line[64];
    while (*t) {
        int len = (int)strlen(t), cut = len <= n ? len : n;
        if (len > n) {
            while (cut > 0 && t[cut] != ' ') cut--;
            if (cut == 0) cut = n;
        }
        memcpy(line, t, (size_t)cut);
        line[cut] = 0;
        ov_text(b, x, y, line, col);
        y += 10 * OV_SCALE;
        t += cut;
        while (*t == ' ') t++;
    }
    return y;
}

#define C_BG 0xe0140f0au     /* (RGBA in memory: R the lowest byte) */
#define C_EDGE 0xff9ad0f0u
#define C_TEXT 0xffe8e8e8u
#define C_DIM 0xffa0a0a0u
#define C_SEL 0xff3cd0ffu

static void ov_render(void) {
    int w = s_ov_pub == 0 ? 1 : 0;
    uint32_t *b = s_ov_buf[w];
    ov_fill(b, 0, 0, OV_W, OV_H, C_BG);
    ov_fill(b, 0, 0, OV_W, 2, C_EDGE);
    ov_fill(b, 0, OV_H - 2, OV_W, 2, C_EDGE);
    ov_fill(b, 0, 0, 2, OV_H, C_EDGE);
    ov_fill(b, OV_W - 2, 0, 2, OV_H, C_EDGE);
    ov_text(b, 16, 12, "PORT SETTINGS", C_EDGE);
    static const char *const vm[3] = {"Stretched", "4:3 borders", "4:3 black bars"};
    static const char *const vh[3] = {"At the sides", "In the middle", "Stretched"};
    char v[64];
    for (int i = 0; i < OV_VIS && s_ov_top + i < N_LINES; i++) {
        const OvLine *L = &k_lines[s_ov_top + i];
        int y = OV_LINE_Y + i * OV_LINE_H, sel = s_ov_top + i == s_ov_row;
        if (L->kind == L_HEAD) {
            ov_text(b, 16, y, L->name, C_EDGE);
            continue;
        }
        uint32_t c = sel ? C_SEL : C_TEXT;
        if (sel) ov_text(b, 16, y, ">", C_SEL);
        if (L->kind == L_MENUS) snprintf(v, sizeof v, "< %s >", vm[s_menus]);
        else if (L->kind == L_HUD) snprintf(v, sizeof v, "< %s >", vh[s_hud]);
        else if (L->kind == L_PACE) snprintf(v, sizeof v, "< %s >", s_pace ? "Even" : "Up to 60");
        else if (L->kind == L_TOUCH) snprintf(v, sizeof v, "< %s >", s_touch ? "Front touch" : "Rear touch");
        else if (L->kind == L_RES) snprintf(v, sizeof v, "< %d%% >", k_res_pct[s_res]);
        else if (L->kind == L_UNLOCK) {
            if (s_ov_pend >= 0 && s_ov_pend != s_unlock) snprintf(v, sizeof v, "%s? CROSS: yes", s_ov_pend ? "On" : "Off");
            else snprintf(v, sizeof v, "< %s >", s_unlock ? "On" : "Off");
        } else if (L->kind == L_GAMESCREEN)
            snprintf(v, sizeof v, "%s", s_ov_from_options ? "" : "(from Options)");   /* (build 255: no value; CROSS opens it) */
        else
            snprintf(v, sizeof v, "< %s >", cheats_label(L->ch, *cheats_var(L->ch)));
        ov_text(b, 40, y, L->kind == L_CHEAT ? cheats_name(L->ch) : L->name, c);
        ov_text(b, 344, y, v, *v == '<' && L->kind == L_CHEAT && *cheats_var(L->ch) ? C_SEL : c);
    }
    if (s_ov_top > 0) ov_text(b, OV_W - 40, OV_LINE_Y, "^", C_DIM);
    if (s_ov_top + OV_VIS < N_LINES) ov_text(b, OV_W - 40, OV_LINE_Y + (OV_VIS - 1) * OV_LINE_H, "v", C_DIM);
    int hy = OV_LINE_Y + OV_VIS * OV_LINE_H + 2;
    ov_fill(b, 16, hy, OV_W - 32, 2, C_DIM);
    const OvLine *R = &k_lines[s_ov_row];
    const char *help;
    if (R->kind == L_MENUS)
        help = s_menus == 0 ? "The menus fill the 16:9 screen, as before. Fights and films are always 16:9."
             : s_menus == 1 ? "The menus in 4:3 in the middle, gold borders at the sides. Your own: trim.png and fill.png in ux0:data/iw/bars. Fights and films stay 16:9."
                            : "The menus in 4:3 in the middle, black bars at the sides. Fights and films stay 16:9.";
    else if (R->kind == L_RES)
        help = s_res ? "The pictures drawn at fewer pixels, then scaled to the screen: softer, as the PS2. From the next start."
                     : "The pictures drawn at the screen's full resolution, 960 x 544. A change takes effect at the next start.";
    else if (R->kind == L_TOUCH)
        help = s_touch ? "L2 and R2 on the screen: touch its left half for L2, its right half for R2."
                       : "L2 and R2 on the rear touch pad: its left half is L2, its right half R2.";
    else if (R->kind == L_PACE)
        help = s_pace ? "An even pace in fights: 60 where the Vita keeps up, else a steady 30. Some find it smoother."
                      : "Fights as fast as the Vita can draw them (up to 60): the most pictures, the pace a little uneven.";
    else if (R->kind == L_HUD)
        help = s_hud == 0 ? "The fight's health bars, gauges, faces and timer unstretched, each kept at its side of the screen."
             : s_hud == 1 ? "The fight's HUD unstretched, in the middle of the screen, as on a 4:3 screen."
                          : "The fight's HUD stretched across the 16:9 screen, as before.";
    else if (R->kind == L_UNLOCK)
        help = s_ov_pend >= 0 && s_ov_pend != s_unlock
                 ? (s_ov_pend ? "Press CROSS to unlock everything for the save you load (your own unlocks are copied aside first)."
                              : "Press CROSS: your save's own unlocks and Zenni come back from the copy made when it was turned on.")
                 : "Every fighter, stage, costume and capsule, and 9,999,999 Zenni, for the save loaded. Save in the game to keep it.";
    else if (R->kind == L_GAMESCREEN)
        help = s_ov_from_options ? "Press CROSS to open the game's Screen page: Brightness, Screen Display Mode, No Flicker Mode."
                                 : "The game's own Screen page (Brightness, Screen Display Mode): open this screen from Options > Vita Settings to reach it.";
    else
        help = cheats_help(R->ch);
    ov_para(b, 24, hy + 12, 46, help, C_TEXT);
    ov_text(b, 16, OV_H - 30, "Up/Down: row  Left/Right: change  SELECT: done", C_DIM);
    __atomic_store_n(&s_ov_pub, w, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_ux_ov_ver, 1u, __ATOMIC_RELEASE);
}

/* (gs_gles.c, the render thread) the picture to draw now, or NULL */
const uint32_t *ux_overlay_pixels(int *w, int *h, uint32_t *ver) {
    int p = __atomic_load_n(&s_ov_pub, __ATOMIC_ACQUIRE);
    if (!g_ux_ov_on || p < 0) return NULL;
    *w = OV_W;
    *h = OV_H;
    *ver = __atomic_load_n(&g_ux_ov_ver, __ATOMIC_ACQUIRE);
    return s_ov_buf[p];
}
int ux_overlay_open(void) { return g_ux_ov_on; }

static void ov_open(uint32_t b) {
    settings_load();
    s_saved_menus = s_menus;
    s_saved_pace = s_pace;
    s_saved_touch = s_touch;
    s_saved_res = s_res;
    s_saved_hud = s_hud;
    s_saved_unlock = s_unlock;
    for (int i = 0; i < cheats_count() && i < 32; i++) s_saved_cheat[i] = *cheats_var(i);
    if (k_lines[s_ov_row].kind == L_HEAD) s_ov_row++;
    s_ov_pend = -1;
    s_ov_prev = b;
    g_ux_ov_on = 1;
    ov_render();
    rt_log("settings screen opened");
}

static void ov_close(uint32_t held) {
    g_ux_ov_on = 0;
    s_ov_swallow = held;   /* (r233a: SELECT's release after closing reached the game, its Guide opened) */
    int changed = s_menus != s_saved_menus || s_hud != s_saved_hud || s_unlock != s_saved_unlock || s_pace != s_saved_pace ||
                  s_touch != s_saved_touch || s_res != s_saved_res;
    for (int i = 0; i < cheats_count() && i < 32; i++) changed |= *cheats_var(i) != s_saved_cheat[i];
    if (changed)
        ux_settings_save();
    rt_log("settings screen closed");
}

/* (pad.c's scePadRead) the buttons the game gets (PS2 bits, pressed = 1) */

/* ------------------------------------------------------------------ (build 243) the Vita Settings page
   Asked by the user: the settings as a page of the game's Options, in its own look, like Controls opens into its own
   list. On the Options' main page the panel shows the page under the Vita Settings row (the game's Screen page left
   out: hle_opt_screen_page); CROSS goes into it: Up / Down a row (the sections' titles passed over), Left / Right
   change it at once, CROSS where a row asks (Unlock All's confirmation, the game's own Screen page), CIRCLE or
   TRIANGLE back to the main page. The game's panel, its green grid and the title's band are the game's; the words
   are ours (tools/replace/vspage.py: vspage_atlas.h), placed in the stretched menus' pixels (960 x 544) and drawn
   by gs_gles.c through the menus' 16:9 or 4:3 (ux_page_pixels). The help line in Pan's bubble is ours too (the
   game's for the row is empty: vitasettings.py). */
#include "vspage_atlas.h"
uint8_t *ux_png_decode(const unsigned char *png, int n, int *w, int *h);
#define VP_OX 160
#define VP_OY 100
#define VP_W 800
#define VP_H 430
#define VP_ROWS 3   /* (build 248, asked by the user: nothing over Pan. A fourth row at y 378 put its value (to x ~910) over Pan's
                       head (from x ~830, y ~365): three rows, as the game's own Screen page has) */
static uint32_t s_vp_buf[2][VP_W * VP_H];
static volatile int s_vp_pub = -1;   /* (the buffer to draw, -1 none) */
static volatile uint32_t s_vp_ver;
static int s_vp_row = 1, s_vp_top = 0, s_vp_dirty = 1;
static int s_vp_help_on;           /* (build 255: the preview's help shown: Pan's bubble up, ux_pad) */
static volatile uint32_t s_main_since;   /* (build 255: the step the Options' main page last began taking buttons) */
static uint32_t s_vp_prev;
static uint8_t *s_vp_atlas;
static int s_vp_aw, s_vp_ah;

static const VspWord *vp_word(const char *key) {
    for (const VspWord *w = k_vsp_words; w->key; w++)
        if (!strcmp(w->key, key)) return w;
    return NULL;
}
/* a word over the buffer, its left x (or its centre, centred) and its middle at y; dim: its colour times dim / 256 */
/* the atlas' w x h at (ax, ay) over the buffer at (dx, dy) of the stretched menus' pixels, blended by its alpha */
/* (build 255, asked by the user) the page as a preview under its row (not opened): its words darker and duller, as the
   game draws its own pages' previews (Controls' title and picture, host), so opened and only highlighted differ */
static int s_vp_dull;
static int s_pg_ox = VP_OX, s_pg_oy = VP_OY, s_pg_w = VP_W, s_pg_h = VP_H;   /* (build 259) the buffer being drawn: its place */
static int s_pg_geom[2][4];   /* (each buffer's place as published: ox, oy, w, h) */
static void vp_blit(uint32_t *b, int ax, int ay, int w, int h, int dx, int dy, int dim) {
    int x0 = dx - s_pg_ox, y0 = dy - s_pg_oy;
    if (s_vp_dull) dim = dim * 150 / 256;
    for (int j = 0; j < h; j++) {
        int yy = y0 + j;
        if (yy < 0 || yy >= s_pg_h) continue;
        const uint8_t *src = s_vp_atlas + ((size_t)(ay + j) * s_vp_aw + ax) * 4;
        for (int i = 0; i < w; i++, src += 4) {
            int xx = x0 + i;
            uint32_t sa = src[3];
            if (xx < 0 || xx >= s_pg_w || !sa) continue;
            uint32_t *d = &b[yy * s_pg_w + xx], dv = *d;
            uint32_t da = dv >> 24, oa = sa + da * (255 - sa) / 255;
            uint32_t out = oa << 24, s3[3] = {src[0], src[1], src[2]};
            if (s_vp_dull) {   /* (half way to its grey) */
                uint32_t l = (s3[0] * 77u + s3[1] * 150u + s3[2] * 29u) >> 8;
                for (int k = 0; k < 3; k++) s3[k] = (s3[k] + l) >> 1;
            }
            for (int k = 0; k < 3; k++) {
                uint32_t sc = s3[k] * (uint32_t)dim / 256u, dc = (dv >> (8 * k)) & 255;
                uint32_t c = oa ? (sc * sa + dc * da * (255 - sa) / 255) / oa : 0;
                out |= (c > 255 ? 255 : c) << (8 * k);
            }
            *d = out;
        }
    }
}
static int vp_put(uint32_t *b, const char *key, int x, int y, int centred, int dim) {
    const VspWord *w = vp_word(key);
    if (!w || !s_vp_atlas) return 0;
    vp_blit(b, w->x, w->y, w->w, w->h, centred ? x - w->w / 2 : x, y - w->h / 2, dim);
    return w->w;
}
/* (build 244) a help line set from its letters (vspage.py: each at four quarter-pixel phases of the pen), centred on
   x, its capitals' middle at y */
static void vp_text(uint32_t *b, const char *t, int x, int y) {
    int32_t w64 = 0;
    for (const char *p = t; *p; p++)
        if (*p >= 32 && *p < 127) w64 += k_vsp_adv64[*p - 32];
    int32_t pen = x * 64 - w64 / 2;
    for (const char *p = t; *p; p++) {
        if (*p < 32 || *p >= 127) continue;
        int ix = pen >> 6, ph = ((pen & 63) + 8) >> 4;
        if (ph == 4) ix++, ph = 0;
        const VspGlyph *g = &k_vsp_glyph[*p - 32][ph];
        if (g->w) vp_blit(b, g->x, g->y, g->w, g->h, ix + g->ox, y - 16, 256);
        pen += k_vsp_adv64[*p - 32];
    }
}
/* the lime bar under the chosen row, as the game's own pages have it (measured on its Screen page: 34 rows high around
   the row's middle, solid from x 458 to 652, faded in from 430 and out by 690) */
static void vp_bar(uint32_t *b, int y) {
    for (int j = -17; j <= 17; j++) {
        int yy = y + j - VP_OY;
        if (yy < 0 || yy >= VP_H) continue;
        int e = 17 - (j < 0 ? -j : j);   /* (rows from the edge: the edges soft over 3 rows) */
        float fy = e >= 3 ? 1.0f : (float)(e + 1) / 4.0f;
        for (int x = 430; x < 690; x++) {
            float fx = x < 458 ? (float)(x - 430) / 28.0f : x > 652 ? (float)(690 - x) / 38.0f : 1.0f;
            uint32_t A = (uint32_t)(fx * fy * 255.0f + 0.5f);
            b[yy * VP_W + (x - VP_OX)] = (A << 24) | (46u << 16) | (172u << 8) | 113u;
        }
    }
}
static void vp_tri(uint32_t *b, int x, int y, int up) {   /* the scroll marks */
    for (int j = 0; j < 9; j++)
        for (int i = -j; i <= j; i++) {
            int yy = (up ? y + j : y - j) - VP_OY, xx = x + i - VP_OX;
            if (yy >= 0 && yy < VP_H && xx >= 0 && xx < VP_W) b[yy * VP_W + xx] = 0xff60e0b0u;
        }
}
static const char *vp_section(const char *head) {
    return !strcmp(head, "DISPLAY") ? "section:Display" : !strcmp(head, "EXTRAS") ? "section:Extras"
         : !strcmp(head, "CONTROLS") ? "section:Controls"
         : strstr(head, "PLAYER 1") ? "section:Player 1 (you)" : "section:Player 2";
}
static void vp_value(const OvLine *L, char *v, size_t n) {
    static const char *const vm[3] = {"Stretched", "4:3 borders", "4:3 black bars"};
    static const char *const vh[3] = {"At the sides", "In the middle", "Stretched"};
    if (L->kind == L_MENUS) snprintf(v, n, "value:%s", vm[s_menus]);
    else if (L->kind == L_HUD) snprintf(v, n, "value:%s", vh[s_hud]);
    else if (L->kind == L_PACE) snprintf(v, n, "value:%s", s_pace ? "Even" : "Up to 60");
    else if (L->kind == L_TOUCH) snprintf(v, n, "value:%s", s_touch ? "Front touch" : "Rear touch");
    else if (L->kind == L_RES) snprintf(v, n, "value:%d%%", k_res_pct[s_res]);
    else if (L->kind == L_UNLOCK)
        snprintf(v, n, "value:%s", s_ov_pend >= 0 && s_ov_pend != s_unlock ? (s_ov_pend ? "On? Press X" : "Off? Press X") : s_unlock ? "On" : "Off");
    else if (L->kind == L_GAMESCREEN) snprintf(v, n, "%s", "");   /* (build 255: no value; the help says Cross opens it) */
    else snprintf(v, n, "value:%s", cheats_label(L->ch, *cheats_var(L->ch)));
}
static void vp_help_key(const OvLine *L, int active, char *k, size_t n) {
    if (!active) { snprintf(k, n, "vita"); return; }
    if (L->kind == L_MENUS) snprintf(k, n, "menus:%d", s_menus);
    else if (L->kind == L_HUD) snprintf(k, n, "hud:%d", s_hud);
    else if (L->kind == L_PACE) snprintf(k, n, "pace:%d", s_pace);
    else if (L->kind == L_TOUCH) snprintf(k, n, "touch:%d", s_touch);
    else if (L->kind == L_RES) snprintf(k, n, "res:%d", s_res ? 1 : 0);
    else if (L->kind == L_UNLOCK) snprintf(k, n, "%s", s_ov_pend >= 0 && s_ov_pend != s_unlock ? (s_ov_pend ? "unlock:on" : "unlock:off") : "unlock");
    else if (L->kind == L_GAMESCREEN) snprintf(k, n, "gamescreen");
    else {
        const char *key = cheats_key(L->ch);   /* (build 255: "key:value" when vspage.py has a help for each value) */
        snprintf(k, n, "%s:%d", key[0] == 'p' && key[2] == '_' ? key + 3 : key, *cheats_var(L->ch));
    }
}
static void vp_compose(int active) {
    if (!s_vp_atlas) {
        s_vp_atlas = ux_png_decode(k_vsp_png, (int)sizeof k_vsp_png, &s_vp_aw, &s_vp_ah);
        if (!s_vp_atlas) return;
    }
    int w = s_vp_pub == 0 ? 1 : 0;
    uint32_t *b = s_vp_buf[w];
    memset(b, 0, sizeof s_vp_buf[0]);
    s_pg_ox = VP_OX; s_pg_oy = VP_OY; s_pg_w = VP_W; s_pg_h = VP_H;
    s_pg_geom[w][0] = VP_OX; s_pg_geom[w][1] = VP_OY; s_pg_geom[w][2] = VP_W; s_pg_geom[w][3] = VP_H;
    s_vp_dull = !active;   /* (build 255: the preview darker and duller than the opened page) */
    vp_put(b, "title:Vita Settings", 683, 143, 1, 256);
    char v[96];
    for (int i = 0; i < VP_ROWS && s_vp_top + i < N_LINES; i++) {
        const OvLine *L = &k_lines[s_vp_top + i];
        int y = 234 + 48 * i, sel = active && s_vp_top + i == s_vp_row;
        if (L->kind == L_HEAD) {
            vp_put(b, vp_section(L->name), 455, y, 0, 256);
            continue;
        }
        if (sel) vp_bar(b, y);
        snprintf(v, sizeof v, "row:%s", L->kind == L_CHEAT ? cheats_name(L->ch) : L->name);
        vp_put(b, v, 470, y, 0, sel || !active ? 256 : 150);
        vp_value(L, v, sizeof v);
        int vw = *v ? vp_put(b, v, 815, y, 1, sel || !active ? 256 : 170) : 0;
        if (sel && vw) {
            vp_put(b, "arrow:<", 815 - vw / 2 - 12, y, 1, 256);
            vp_put(b, "arrow:>", 815 + vw / 2 + 12, y, 1, 256);
        }
    }
    /* (more rows above / below: the marks side by side between the title's band and the first row) */
    if (s_vp_top > 0) vp_tri(b, 872, 192, 1);
    if (s_vp_top + VP_ROWS < N_LINES) vp_tri(b, 896, 200, 0);
    /* the help in Pan's bubble as the game sets its own: lines 33 apart, centred on x 462 and around y 464 */
    s_vp_dull = 0;   /* (the help in Pan's bubble as the game's own, black on white) */
    char hk[48];
    vp_help_key(&k_lines[s_vp_row], active, hk, sizeof hk);
    if (!active && !s_vp_help_on) {   /* (build 255: the preview's help once Pan's bubble is up) */
        __atomic_store_n(&s_vp_pub, w, __ATOMIC_RELEASE);
        return;
    }
    const VspHelp *hp = k_vsp_help;
    while (hp->key && strcmp(hp->key, hk)) hp++;
    if (!hp->key && strchr(hk, ':')) {   /* (no help for this value: the row's own) */
        *strchr(hk, ':') = 0;
        for (hp = k_vsp_help; hp->key && strcmp(hp->key, hk); hp++) {}
    }
    int n = 0;
    while (hp->key && n < 3 && hp->line[n]) n++;
    for (int i = 0; i < n; i++)
        vp_text(b, hp->line[i], 462, 464 + ((2 * i - (n - 1)) * 33) / 2);
    __atomic_store_n(&s_vp_pub, w, __ATOMIC_RELEASE);
    __atomic_add_fetch(&s_vp_ver, 1u, __ATOMIC_RELEASE);
}
/* (gs_gles.c, the render thread) the page to draw now: its pixels, size and place in the stretched menus' pixels */
static volatile int s_ctl_show;
const uint32_t *ux_page_pixels(int *w, int *h, uint32_t *ver, int *ox, int *oy) {
    int p = __atomic_load_n(&s_vp_pub, __ATOMIC_ACQUIRE);
    if (p < 0 || !(s_vs_page || s_ctl_show)) return NULL;
    *ox = s_pg_geom[p][0]; *oy = s_pg_geom[p][1]; *w = s_pg_geom[p][2]; *h = s_pg_geom[p][3];
    *ver = __atomic_load_n(&s_vp_ver, __ATOMIC_ACQUIRE);
    return s_vp_buf[p];
}
static void vp_move(int step) {
    do s_vp_row = (s_vp_row + N_LINES + step) % N_LINES;
    while (k_lines[s_vp_row].kind == L_HEAD);
    int first = s_vp_row > 0 && k_lines[s_vp_row - 1].kind == L_HEAD ? s_vp_row - 1 : s_vp_row;
    if (first < s_vp_top) s_vp_top = first;
    if (s_vp_row >= s_vp_top + VP_ROWS) s_vp_top = s_vp_row - VP_ROWS + 1;
    s_ov_pend = -1;
}
static int vp_changed(void) {
    int changed = s_menus != s_saved_menus || s_hud != s_saved_hud || s_unlock != s_saved_unlock || s_pace != s_saved_pace ||
                  s_touch != s_saved_touch || s_res != s_saved_res;
    for (int i = 0; i < cheats_count() && i < 32; i++) changed |= *cheats_var(i) != s_saved_cheat[i];
    return changed;
}
static void vp_open(uint32_t b) {
    s_vp_prev = b;
    s_saved_menus = s_menus; s_saved_hud = s_hud; s_saved_unlock = s_unlock; s_saved_pace = s_pace; s_saved_touch = s_touch; s_saved_res = s_res;
    for (int i = 0; i < cheats_count() && i < 32; i++) s_saved_cheat[i] = *cheats_var(i);
    if (k_lines[s_vp_row].kind == L_HEAD) vp_move(1);
    s_ov_pend = -1;
    s_vs_page = 2;
    s_vp_dirty = 1;
    rt_log("Vita Settings page opened");
}
static int s_vs_back;    /* (TRIANGLE given to the game for this many reads: its Screen page closes, the main page again) */
static int s_vs_game;    /* (the game's own Screen page asked for from the page: shown till the main page again) */
static int s_vs_wait;    /* (reads left for the game to take the CROSS that opens its Screen page) */
static void vp_close(void) {
    if (vp_changed()) ux_settings_save();
    s_vp_dirty = 1;
    rt_log("Vita Settings page closed");
}
/* the page's buttons while it is open (b: the pad's, pressed = 1); the game gets none */
static void vp_pad(uint32_t b) {
    uint32_t press = b & ~s_vp_prev;
    s_vp_prev = b;
    int step = (press & 0x1000u) ? -1 : (press & 0x4000u) ? 1 : 0;
    if (step) { vp_move(step); s_vp_dirty = 1; }
    const OvLine *R = &k_lines[s_vp_row];
    int d = (press & 0x2000u) ? 1 : (press & 0x8000u) ? -1 : 0;
    if (d) {
        s_vp_dirty = 1;
        if (R->kind == L_MENUS) s_menus = (s_menus + 3 + d) % 3;
        else if (R->kind == L_HUD) s_hud = (s_hud + 3 + d) % 3;
        else if (R->kind == L_PACE) s_pace ^= 1;
        else if (R->kind == L_TOUCH) s_touch ^= 1;
        else if (R->kind == L_RES) s_res = (s_res + 4 + d) % 4;
        else if (R->kind == L_UNLOCK) s_ov_pend = (s_ov_pend >= 0 ? s_ov_pend : s_unlock) ^ 1;
        else if (R->kind == L_CHEAT) {
            int n = cheats_values(R->ch), *var = cheats_var(R->ch);
            *var = (*var + n + d) % n;
        }
    }
    if (press & 0x0040u) {
        if (R->kind == L_UNLOCK && s_ov_pend >= 0 && s_ov_pend != s_unlock) {
            ux_unlock_toggle(s_ov_pend);
            s_ov_pend = -1;
            s_vp_dirty = 1;
        } else if (R->kind == L_GAMESCREEN) {   /* (the game's Screen page is open under the page: shown now) */
            vp_close();
            s_vs_page = 0;
            s_vs_game = 1;
            s_ov_swallow |= b & 0x00f0u;
            rt_log("Vita Settings page: the game's Screen page asked for");
            return;
        }
    }
    if (press & 0x0030u) {   /* (CIRCLE / TRIANGLE: back, the game's own TRIANGLE closing its page) */
        s_ov_swallow |= b & 0x00f0u;
        s_vs_back = 3;
        vp_close();
    }
}

/* (build 239) The game's Options menu (task "Option Main", its state at *(gp - 0x716c)): its main page's rows are
   Save/Load, Controls, Screen, Sound (the cursor at +0x374, 0-3; its input function at +0x340 is Options_MainMenuInput
   0x2d1540 while the page takes buttons). The third row is "Vita Settings" on the Vita (upload_replace.c draws the
   name and its help line): CROSS there opens this settings screen instead of the game's Screen page, which this
   screen's "Screen" row opens (CROSS given to the game on that row, the screen closed), as the Tenkaichi
   3 Vita port's Vita Settings holds the console's Screen page. */
static uint32_t s_opt_active;   /* (the Options' state while one of its tasks runs, else 0) */
/* (build 243) the Options' page taking the buttons while the cursor is on the Vita Settings row (0: elsewhere, or no
   Options): 0x2d1540 the main page, 0x2d1330 its way into the Screen page, 0x2cee50 the Screen page */
static uint32_t options_row2_input(void) {
    uint32_t st = s_opt_active;
    if (!st || g_r32(st + 0x374u) != 2u) return 0;
    return g_r32(st + 0x340u);
}
static int options_vita_row(void) {
    uint32_t st = g_r32(IW_GP - 0x716cu);
    if (!st || st >= 0x02000000u - 0x400u) return 0;
    return g_r32(st + 0x340u) == 0x2d1540u && g_r32(st + 0x374u) == 2u;
}
/* (build 240, asked by the user) the Options' main page in the order Vita Settings, Controls, Sound, Save/Load: the game
   keeps its own rows (cursor 0 Save/Load, 1 Controls, 2 Screen = Vita Settings, 3 Sound); each row's label node (state
   +0x18 + 4 * row; its drawn copy at *node: x +0x60 = 144.0, y +0x64 = 140 + 40 * row, made from the picture's part
   at *(node + 0x30), the list's band at its +0x40 / +0x44) is put at the row it is shown on, the cursor's steps go in that order (Menu_CursorStepWrapRange
   0x2c7550, hooked: config/hle.txt), the highlight bar follows, and the page opens on the first row (a DOWN given to
   the game from its Save/Load, so its own move sets the panel and the help line). */
static const int k_opt_show[4] = {3, 1, 0, 2};     /* the game's row -> the row it is shown on */
static const int k_opt_row[4] = {2, 1, 3, 0};      /* the row shown -> the game's row */
static int options_task(const uint8_t *m) {   /* one of the Options' tasks running (0x2d2cc0-0x2d3480) */
    uint32_t n, v;
    memcpy(&n, m + 0x4acd58u, 4);
    for (int k = 0; k < 256 && n && (n & 0x1FFFFFFu) != 0x4acd70u; k++) {
        memcpy(&v, m + ((n + 0x1cu) & 0x1FFFFFFu), 4);
        if (v >= 0x2d2cc0u && v < 0x2d3480u) return 1;
        memcpy(&n, m + ((n + 0x28u) & 0x1FFFFFFu), 4);
    }
    return 0;
}
static uint32_t options_state(void) {
    uint32_t st = g_r32(IW_GP - 0x716cu);
    return st && st < 0x02000000u - 0x400u ? st : 0;
}
volatile uint32_t g_ux_opt_moves;
static int s_opt_first_down;   /* (ux_pad: a DOWN to give the game once) */
static int s_opt_preset;       /* (build 255: the Options' opening seen) */
extern volatile uint32_t g_task_steps;   /* (tasks.c) */
static uint32_t s_opt_down_at; /* (build 257: the step the opening's DOWN was given, the cursor put back to 0 for it) */
static int s_opt_downs;        /* (build 257: how many given: one more if the game took none, at most 3) */
static int s_opt_pending;      /* (build 255: the Options open on Save/Load until the DOWN below moves the game's cursor:
                                  meanwhile the bar on Vita Settings, Save/Load's panel left out, the page's preview and its
                                  help shown, so the menu looks open on Vita Settings from its first picture) */
/* the highlight bar (node state +0x28; its pieces' picture parts at *(node + 0x30) and 0x60 after): the game sets their
   y to 140 + 40 * cursor as it brings the menu's tree up to date each picture (BackgroundDisplay), before drawing it
   (Menu_TextureRenderFunc_ 0x1b87e0, hooked): moved there to the row the cursor's row is shown on */
static void options_bar_fix(uint32_t st) {
    uint32_t cur = g_r32(st + 0x374u), bar = g_r32(st + 0x28u);
    if (cur < 4u && bar && bar < 0x02000000u - 0x80u) {
        uint32_t def = g_r32(bar + 0x30u);
        for (int k = 0; k < 2 && def && def < 0x02000000u - 0x100u; k++, def += 0x60u) {
            float y, game = 140.0f + 40.0f * (float)cur, want = 140.0f + 40.0f * (float)(s_opt_pending ? 0 : k_opt_show[cur]);
            uint32_t yv = g_r32(def + 0x24u), wv;
            memcpy(&y, &yv, 4);
            if (y == game && game != want) {
                memcpy(&wv, &want, 4);
                g_w32(def + 0x24u, wv);
            }
        }
    }
}
/* (build 240) a row's label (the game's row r) at the row it is shown on: its drawn copy's y (*node +0x64), when the
   game has it at one of the four rows' places (x 144). Returns 0 when the node is not a row's label as expected.
   (build 257: also as the label is drawn, hle_tex_render, so a picture never shows a row the game put back between
   two steps' fixes) */
static int options_label_fix(uint32_t st, int r) {
    uint32_t node = g_r32(st + 0x18u + 4u * (uint32_t)r), sub;
    if (!node || node >= 0x02000000u - 0x80u) return 0;
    sub = g_r32(node);
    if (!sub || sub >= 0x02000000u - 0x80u) return 0;
    float x, y, want = 140.0f + 40.0f * (float)k_opt_show[r];
    uint32_t xv = g_r32(sub + 0x60u), yv = g_r32(sub + 0x64u);
    memcpy(&x, &xv, 4);
    memcpy(&y, &yv, 4);
    if (x != 144.0f || !(y == 140.0f || y == 180.0f || y == 220.0f || y == 260.0f)) return 0;
    if (y != want) {
        uint32_t wv;
        memcpy(&wv, &want, 4);
        g_w32(sub + 0x64u, wv);
        g_ux_opt_moves++;
    }
    return 1;
}
/* (build 243) the Options' Screen page as the panel shows it under its row (Menu_RenderMainMenuScreen 0x2ca3a0, for
   cursor 2: Brightness / Screen Display Mode / No Flicker Mode and their picture), left out while the Vita Settings
   page of ours is open over the panel */
void F_002ca3a0(CPU *restrict c, uint8_t *restrict m);
void hle_opt_screen_page(CPU *restrict c, uint8_t *restrict m) {
    static int probe = -1;
    if (probe < 0) probe = getenv("IW_OPT_HIDE") ? atoi(getenv("IW_OPT_HIDE")) : 0;
    if (s_vs_page || probe == 2) return;
    F_002ca3a0(c, m);
}
void F_001b87e0(CPU *restrict c, uint8_t *restrict m);
static int ctl_tex_render(CPU *restrict c, uint8_t *restrict m);
void hle_tex_render(CPU *restrict c, uint8_t *restrict m) {
    if (ctl_tex_render(c, m)) return;
    uint32_t st = s_opt_active;
    if (st) {
        uint32_t node = c->r[4].w[0];
        if (node == g_r32(st + 0x10u) || node == g_r32(st + 0x28u))
            options_bar_fix(st);
        for (int r = 0; r < 4; r++)   /* (build 257: a row's label put at its row as it is drawn) */
            if (node == g_r32(st + 0x18u + 4u * (uint32_t)r)) options_label_fix(st, r);
        if (s_vs_page == 2 && node == g_r32(st + 0x260u))
            return;   /* (build 243: the game's Screen page's highlight bar, under the Vita Settings page) */
        if (s_opt_pending && (node == g_r32(st + 0x94u) || node == g_r32(st + 0x98u) || node == g_r32(st + 0x9cu))) {
            /* (build 255: Save/Load's panel (its title +0x94, its two rows +0x98 / +0x9c; host, IW_OPT_HIDE=3) left out
               before the game's move to Vita Settings) */
            return;
        }
#ifndef PLATFORM_VITA
        static int probe = -1;
        if (probe < 0) probe = getenv("IW_OPT_HIDE") ? atoi(getenv("IW_OPT_HIDE")) : 0;
        if (probe == 3) {   /* (the test: the nodes drawn, by the page taking the buttons, once each) */
            static uint32_t seen[256][2];
            static int n_seen;
            uint32_t in = g_r32(st + 0x340u);
            int k;
            for (k = 0; k < n_seen && !(seen[k][0] == node && seen[k][1] == in); k++) {}
            if (k == n_seen && n_seen < 256) {
                seen[n_seen][0] = node; seen[n_seen][1] = in; n_seen++;
                int off = -1;
                for (int o = 0; o < 0x440; o += 4) if (g_r32(st + (uint32_t)o) == node) { off = o; break; }
                uint32_t def = g_r32(node + 0x30u), yv = def && def < 0x02000000u - 0x40u ? g_r32(def + 0x24u) : 0;
                float y; memcpy(&y, &yv, 4);
                rt_log("options node %06x (state +%x) drawn, input %06x, part y %.1f, flags %x", node, off, in, y, g_r32(node + 4u));
            }
        }
        if (probe == 1 && g_r32(st + 0x374u) == 2u && node == g_r32(st + 0x2c0u))
            return;   /* (the test: the shown page's preview left out) */
#endif
    }
    F_001b87e0(c, m);
}
static void ctl_step(uint32_t st);
static void options_rows_step(uint8_t *m) {
    static int was;
    int on = options_task(m);
    uint32_t st = on ? options_state() : 0;
    ctl_step(st);   /* (build 259: the Controls page's L2 / R2 row) */
    if (!st) { was = 0; s_opt_preset = 0; s_opt_pending = 0; s_opt_down_at = 0; s_opt_downs = 0; s_opt_active = 0; s_main_since = 0; return; }
    if (!was && !s_opt_preset) {
        /* (build 255, asked by the user: Vita Settings highlighted from the Options' first picture, their opening
           (input 0x2d1960) included. The game's own move (the DOWN below, once the page takes buttons) switches its
           panel (+0x2c0, its handler +0x368, the trees marked active): writing the cursor alone left Save/Load's panel
           and its help running, so until that move the look is put right instead) */
        s_opt_preset = 1;
        s_opt_pending = g_r32(st + 0x374u) == 0u && !getenv("IW_OPT_NOPRESET");
    }
    /* (build 257, asked by the user: the game also lights the cursor's row's label, Save/Load's while the cursor is 0:
       until the game's own move the cursor is held on Vita Settings (2), and put back to 0 only as the DOWN is given
       (ux_pad), so that the move, 0 to 2, is the game's own and switches its panel) */
    if (s_opt_pending) {
        uint32_t cur = g_r32(st + 0x374u);
        if (!s_opt_down_at) {
            if (cur == 0u) g_w32(st + 0x374u, 2u);
        } else if (cur != 0u) {
            s_opt_pending = 0;   /* (the game's move done) */
            s_opt_down_at = 0;
        } else if (g_task_steps - s_opt_down_at > 10u && s_opt_downs < 3) {
            s_opt_first_down = 1;   /* (no move taken: another DOWN) */
            s_opt_down_at = 0;
            g_w32(st + 0x374u, 2u);
        }
    }
    for (int r = 0; r < 4; r++)
        if (!options_label_fix(st, r)) return;   /* (not the rows) */
    s_opt_active = st;
#ifndef PLATFORM_VITA
    if (getenv("IW_OPT_TRACE")) {   /* (the test: each step, the rows' labels and the bar where the game left them) */
        char ln[400];
        int o = snprintf(ln, sizeof ln, "opt trace: step %u in %06x cur %u pend %d |", g_task_steps, g_r32(st + 0x340u),
                         g_r32(st + 0x374u), s_opt_pending);
        for (int r = 0; r < 4; r++) {
            uint32_t node = g_r32(st + 0x18u + 4u * (uint32_t)r), sub = node ? g_r32(node) : 0;
            float x = 0, y = 0;
            if (sub && sub < 0x02000000u - 0x80u) {
                uint32_t xv = g_r32(sub + 0x60u), yv = g_r32(sub + 0x64u);
                memcpy(&x, &xv, 4);
                memcpy(&y, &yv, 4);
            }
            o += snprintf(ln + o, sizeof ln - o, " r%d %.1f,%.1f f%x", r, x, y, node ? g_r32(node + 4u) : 0);
        }
        uint32_t bar = g_r32(st + 0x28u);
        if (bar && bar < 0x02000000u - 0x80u) {
            uint32_t def = g_r32(bar + 0x30u);
            for (int k = 0; k < 2 && def && def < 0x02000000u - 0x100u; k++, def += 0x60u) {
                float y;
                uint32_t yv = g_r32(def + 0x24u);
                memcpy(&y, &yv, 4);
                o += snprintf(ln + o, sizeof ln - o, " | bar%d %.1f", k, y);
            }
        }
        rt_log("%s", ln);
    }
#endif
    {   /* (build 255: when the main page began taking buttons: its help bubble fades in over the next ~14 steps) */
        static uint32_t last_in;
        uint32_t in_now = g_r32(st + 0x340u);
        if (in_now != last_in) {
            last_in = in_now;
            s_main_since = in_now == 0x2d1540u ? (g_task_steps ? g_task_steps : 1u) : 0u;
        }
    }
#ifndef PLATFORM_VITA
    {   /* (the test: the page taking the buttons, as it changes) */
        static uint32_t last_in = ~0u, last_cur = ~0u;
        uint32_t in = g_r32(st + 0x340u), cur = g_r32(st + 0x374u);
        if (in != last_in || cur != last_cur) {
            rt_log("options: input %06x cursor %u (+0x378 %u, +0x37c %u)", in, cur, g_r32(st + 0x378u), g_r32(st + 0x37cu));
            if (getenv("IW_OPT_DIFF")) {   /* (the test: the state's words that changed since the last change) */
                static uint32_t prev[0x480 / 4];
                static int have;
                for (int o = 0; o < 0x480; o += 4) {
                    uint32_t v = g_r32(st + (uint32_t)o);
                    if (have && v != prev[o / 4]) rt_log("options: state +%03x %08x -> %08x", o, prev[o / 4], v);
                    prev[o / 4] = v;
                }
                have = 1;
            }
            last_in = in;
            last_cur = cur;
        }
    }
#endif
    if (!was && g_r32(st + 0x340u) == 0x2d1540u) {   /* (the page taking buttons: it opens on the first row shown) */
        was = 1;
        if (s_opt_pending || g_r32(st + 0x374u) == 0u)
            s_opt_first_down = 1;   /* (one DOWN given to the game: Save/Load, the last row shown, to the first) */
    }
}

/* ------------------------------------------------------------------ (build 259) L2 / R2 on the game's Controls page
   Asked by the user: the L2 / R2 choice (players' feedback: the rear touch pad or the screen's halves) on the game's
   own Controls page (Options > Controls), under Square Mash, instead of in Vita Settings. The page's left panel (the
   Options' state: its input +0x340 0x2d0830 as the page comes in, 0x2d0350 on the 1P / 2P tabs, 0x2cf2d0 on the rows,
   0x2cf960 the Custom buttons; +0x378 the row: 1 Config., 2 Square Mash) has room for two rows above Pan, so they are
   brought closer (each node's drawn copy, *node +0x60 / +0x64, moved as it is drawn, hle_tex_render: the labels
   +0xec / +0xf0, Config.'s values +0xf4 .. +0xfc, Square Mash's +0x100 / +0x104, the rows' light boxes +0x22c /
   +0x230, the arrows +0x244 / +0x248, which Menu_RenderControllerTabs places for the row) and a third, ours, goes
   under them: its label and value in the page's lettering (vspage.py, drawn over the picture like the Vita Settings
   page, left of Pan: nothing of ours over Pan), the game's box and arrows moved to it. The game's cursor stays on
   Square Mash while ours is chosen (its label and value dull then, as the game's other row): DOWN there chooses ours,
   UP goes back, LEFT / RIGHT change it, START sets it back to Rear touch, with the game's own cursor sound; the help
   in Pan's bubble is ours (the game's set to its empty one, 5). Host: IW_CTL_LOG=1 logs the nodes' places. */
void F_002c7550(CPU *restrict c, uint8_t *restrict m);
#define CTL_IN_OPEN 0x2d0830u
#define CTL_IN_TABS 0x2d0350u
#define CTL_IN_ROWS 0x2cf2d0u
#define CTL_IN_CUSTOM 0x2cf960u
#define CTL_KY (448.0f / 544.0f)   /* the stretched menus' pixels (960 x 544) to the game's (640 x 448) */
#define CTL_KX (640.0f / 960.0f)
#define CTL_LX 137                 /* our row: the label's centre, its y; the value's centre, y (build 261: in our narrower */
#define CTL_LY 370                 /*  box, clear of Pan) */
#define CTL_VX 137
#define CTL_VY 400
#define CTL_AGAP_L 83              /* (build 261) our arrows at fixed places, whatever the value's width, as the game's own */
#define CTL_AGAP_R 91              /*  stand apart from its values: screen 43-67 and 206-231 (FRONT 84-189, REAR 96-177; the
                                       left arrow's inner edge 13 right of its place here, the right's 22 left of it) */
/* (build 261, asked by the user: the highlights and the arrows not over Pan) The rows made shorter, so that Square
   Mash's box and arrow end above Pan's head (her bandana from y 368 at x 282-345, her hair from x 250 lower down):
   the two boxes 96 game pixels high squeezed to CTL_BOX_HH * 2 (their corners at the part's +0x34 / +0x3c), each
   row's label and value 30 apart (the game's: 46). On the screen: Config.'s box 212-278 (label 230, value 260),
   Square Mash's 282-348 (300, 330, its arrows at 330), ours 352-418 (370, 400). Ours is also narrower: the game's
   Square Mash box (192 x 96 round x 115, corners +0x30 / +0x38; its visible edge on the screen x = 1.5625 gx + 2) made
   133 wide round x 85.5 (screen 32-240; Pan from x 252 at those rows) while ours is chosen. The pictures squeezed,
   not cut (the same texture rectangles) */
#define CTL_BOX_CX 85.5f
#define CTL_BOX_HW 66.5f
#define CTL_BOX_HH 34.0f
static volatile uint32_t s_ctl_st;   /* the Options' state while the Controls page's panel is up, else 0 */
static int s_ctl_row3;               /* our row chosen (the game's cursor held on Square Mash) */
static int s_ctl_sound;              /* the game's cursor sound to play (ctl_cursor_step) */
static uint32_t s_ctl_prev, s_ctl_swallow;
static int s_ctl_saved = -1;         /* s_touch as the page came up: saved on leaving it if changed */
static int s_ctl_dirty = 1;
static int s_ctl_vw = 100;           /* our value's width (the arrows beside it) */
/* the nodes moved: state offset, the game's row (0: the arrows, by the cursor), kind (0 a row's word, 1 Square Mash's
   box, 2 / 3 the left / right arrow, 4 Config.'s box), its move in screen pixels (from the game's place) */
static const struct { uint16_t off; int8_t row, kind; int16_t dy; } k_ctl_nodes[] = {
    {0xec, 1, 0, -13}, {0xf0, 2, 0, -47},                     /* the labels: 243 -> 230, 347 -> 300 */
    {0xf4, 1, 0, -37}, {0xf8, 1, 0, -37}, {0xfc, 1, 0, -37},  /* Config.'s values: 297 -> 260 */
    {0x100, 2, 0, -71}, {0x104, 2, 0, -71},                   /* Square Mash's: 401 -> 330 */
    {0x22c, 1, 4, -23}, {0x230, 2, 1, -56},                   /* the boxes: centres 268 -> 245, 371 -> 315 (ours 385) */
    {0x244, 0, 2, 0}, {0x248, 0, 3, 0}};                      /* the arrows, left and right */
static const float k_ctl_y0[] = {201.0f, 286.0f, 245.0f, 245.0f, 245.0f, 330.0f, 330.0f, 219.0f, 306.0f, 0.0f, 0.0f};
/* Menu_TextureRenderFunc_ (hooked) puts a node's picture part (*(node + 0x30): x +0x20, y +0x24, colour +0x50) on the
   draw list, drawn at the list's flush; the game works the part out again each picture (BackgroundDisplay), so it is
   moved here, and only from the place the game gives it (moved once a picture whatever calls there are) */
static int ctl_tex_render(CPU *restrict c, uint8_t *restrict m) {
    uint32_t st = s_ctl_st;
    if (!st) return 0;
    uint32_t node = c->r[4].w[0];
    int k, n = (int)(sizeof k_ctl_nodes / sizeof k_ctl_nodes[0]);
    for (k = 0; k < n && g_r32(st + k_ctl_nodes[k].off) != node; k++) {}
    if (k == n) return 0;
    uint32_t def = g_r32(node + 0x30u);
    if (!def || def >= 0x02000000u - 0x60u) return 0;
    uint32_t cur = g_r32(st + 0x378u), in = g_r32(st + 0x340u);
    int ours = s_ctl_row3 && in == CTL_IN_ROWS, kind = k_ctl_nodes[k].kind;
    float x, y, x0 = 0.0f, y0 = k_ctl_y0[k], sdx = 0.0f, sdy = (float)k_ctl_nodes[k].dy, a = -1.0f;
    uint32_t xv = g_r32(def + 0x20u), yv = g_r32(def + 0x24u), v;
    memcpy(&x, &xv, 4);
    memcpy(&y, &yv, 4);
    if (kind == 1 && ours) {   /* (the box under ours, narrower) */
        sdy = 14.0f;
        sdx = (CTL_BOX_CX - 115.0f) / CTL_KX;
    }
    if (kind == 2 || kind == 3) {   /* (the arrows: Menu_RenderControllerTabs puts them at the cursor's row, x 80 / 193) */
        if (in != CTL_IN_ROWS || cur < 1u || cur > 2u) return 0;
        y0 = cur == 1u ? 245.0f : 330.0f;
        x0 = kind == 2 ? 80.0f : 193.0f;
        (void)x0;
        if (!ours) sdy = cur == 1u ? -37.0f : -71.0f;
        else {   /* (beside our value, apart from it; the one toward the other choice shown) */
            sdy = (float)(CTL_VY - 401);
            sdx = kind == 2 ? (float)(CTL_VX - CTL_AGAP_L - 121) : (float)(CTL_VX + CTL_AGAP_R - 311);
            a = (kind == 2) == (s_touch == 1) ? 1.0f : 0.0f;
        }
    }
    if (y != y0) return 0;   /* (not where the game puts it: moved already, or another of its states) */
#ifndef PLATFORM_VITA
    static int lg = -1, logged;
    if (lg < 0) lg = getenv("IW_CTL_LOG") ? 1 : 0;
    if (lg && logged < 400 && (k_ctl_nodes[k].off == 0xf0 || kind == 2 || kind == 3) && !(g_task_steps % 3u)) {
        logged++;
        float col[4];
        for (int i = 0; i < 4; i++) { v = g_r32(def + 0x50u + 4u * (uint32_t)i); memcpy(&col[i], &v, 4); }
        rt_log("ctl: +%x part %06x at %.1f,%.1f moved %.1f,%.1f; colour %.2f %.2f %.2f %.2f; input %06x row %u ours %d",
               k_ctl_nodes[k].off, def, x, y, sdx * CTL_KX, sdy * CTL_KY, col[0], col[1], col[2], col[3], in, cur, ours);
    }
    static int lbox;
    static unsigned lboxn;
    if (lg && (kind == 1 || kind == 4) && (lboxn++ % 60u) == 0 && lbox < 8) {   /* (build 260: the box's part, its words +0x00 .. +0x5c, as found) */
        lbox++;
        char b[900];
        int o = snprintf(b, sizeof b, "ctl: box part %06x:", def);
        for (uint32_t i = 0; i < 0x60u && o < 880; i += 4) {
            v = g_r32(def + i);
            float fv;
            memcpy(&fv, &v, 4);
            o += snprintf(b + o, sizeof b - o, " +%02x %08x(%.2f)", i, v, fv);
        }
        rt_log("%s", b);
    }
#endif
    float f = x + sdx * CTL_KX;
    memcpy(&v, &f, 4);
    g_w32(def + 0x20u, v);
    f = y + sdy * CTL_KY;
    memcpy(&v, &f, 4);
    g_w32(def + 0x24u, v);
    if (kind == 1 || kind == 4) {   /* (the boxes' corners: both lower; ours narrower, the game's own width put back) */
        f = -CTL_BOX_HH;
        memcpy(&v, &f, 4);
        g_w32(def + 0x34u, v);
        f = CTL_BOX_HH;
        memcpy(&v, &f, 4);
        g_w32(def + 0x3cu, v);
    }
    if (kind == 1) {
        static uint32_t keep0, keep1;
        if (!ours && !keep0) {
            keep0 = g_r32(def + 0x30u);
            keep1 = g_r32(def + 0x38u);
        }
        if (ours) {
            f = -CTL_BOX_HW;
            memcpy(&v, &f, 4);
            g_w32(def + 0x30u, v);
            f = CTL_BOX_HW;
            memcpy(&v, &f, 4);
            g_w32(def + 0x38u, v);
        } else {   /* (as first seen; else the game's own, -96 / 96) */
            g_w32(def + 0x30u, keep0 ? keep0 : 0xc2c00000u);
            g_w32(def + 0x38u, keep0 ? keep1 : 0x42c00000u);
        }
    }
    if (a >= 0.0f) {   /* (the arrows' colour the game set just before: its alpha) */
        memcpy(&v, &a, 4);
        g_w32(def + 0x5cu, v);
    }
    if (ours && k_ctl_nodes[k].row == 2 && kind == 0) {   /* (Square Mash dull while ours is chosen, as the game's other row) */
        float h = 0.5f;
        memcpy(&v, &h, 4);
        for (int i = 0; i < 3; i++) g_w32(def + 0x50u + 4u * (uint32_t)i, v);
    }
    F_001b87e0(c, m);
    return 1;
}
/* the game's own cursor sound (Menu_CursorStepWrapRange's, the rows' input calls it each picture): its call made once
   more from row 0 to 1 of the page's cursor, then the cursor as it was and the game's own call */
static int ctl_cursor_step(CPU *restrict c, uint8_t *restrict m) {
    uint32_t st = s_ctl_st, p = st + 0x378u;
    if (!st || !s_ctl_sound || c->r[5].w[0] != p) return 0;
    s_ctl_sound = 0;
    uint32_t keep = g_r32(p);
    CPU save = *c;
    g_w32(p, 0u);
    c->r[4].w[0] = 0x40u; c->r[4].w[1] = 0;
    c->r[6].w[0] = 0; c->r[6].w[1] = 0;
    c->r[7].w[0] = 3u; c->r[7].w[1] = 0;
    c->r[8].w[0] = 0; c->r[8].w[1] = 0;
    F_002c7550(c, m);
#ifndef PLATFORM_VITA
    rt_log("Controls page: the cursor's sound for our row (the test cursor %u, step %u)", g_r32(p), g_task_steps);
#endif
    g_w32(p, keep);
    *c = save;
    F_002c7550(c, m);
    return 1;
}
/* (ux_pad) the page's buttons for our row; the game gets the rest */
static uint32_t ctl_pad(uint32_t b) {
    uint32_t st = s_ctl_st;
    uint32_t press = b & ~s_ctl_prev;
    s_ctl_prev = b;
    s_ctl_swallow &= b;
    b &= ~s_ctl_swallow;
    if (!st || g_ux_ov_on || g_r32(st + 0x340u) != CTL_IN_ROWS) {
        if (s_ctl_row3) { s_ctl_row3 = 0; s_ctl_dirty = 1; }
        return b;
    }
    if (!s_ctl_row3) {
        if ((press & 0x4000u) && g_r32(st + 0x378u) == 2u) {   /* (DOWN on Square Mash, the game's last row: ours) */
            s_ctl_row3 = 1;
            s_ctl_sound = 1;
            s_ctl_dirty = 1;
            s_ctl_swallow |= 0x4000u;
            b &= ~0x4000u;
        }
        return b;
    }
    const uint32_t ours = 0x1000u | 0x4000u | 0x2000u | 0x8000u | 0x0800u;
    int was = s_touch;
    if (press & 0x1000u) {   /* (UP: back to Square Mash, where the game's cursor stayed) */
        s_ctl_row3 = 0;
        s_ctl_sound = 1;
    } else if (press & 0x2000u) s_touch = 1;
    else if (press & 0x8000u) s_touch = 0;
    else if (press & 0x0800u) s_touch = 0;   /* (START: the default, as the game's START sets its rows') */
    if (s_touch != was) s_ctl_sound = 1;
    if ((press & 0x1000u) || s_touch != was) s_ctl_dirty = 1;
    s_ctl_swallow |= b & ours;
    return b & ~ours;
}
static void ctl_compose(void);
/* (options_rows_step, each step) the page's panel up or not; our row drawn anew when it changed */
static void ctl_step(uint32_t st) {
    uint32_t in = st ? g_r32(st + 0x340u) : 0;
    int up = in == CTL_IN_OPEN || in == CTL_IN_TABS || in == CTL_IN_ROWS || in == CTL_IN_CUSTOM;
    if (!up) {
        if (s_ctl_st) {
            s_ctl_st = 0;
            s_ctl_show = 0;
            s_ctl_row3 = 0;
            if (s_ctl_saved >= 0 && s_touch != s_ctl_saved) ux_settings_save();
            s_ctl_saved = -1;
            rt_log("Controls page: left (L2 / R2 %s)", s_touch ? "front touch" : "rear touch");
        }
        return;
    }
    if (!s_ctl_st) {
        s_ctl_saved = s_touch;
        s_ctl_dirty = 1;
        rt_log("Controls page: up");
    }
    s_ctl_st = st;
    /* (as the page comes in: once the game's rows have faded in, its Config. label's picture part's alpha) */
    float a = 0.0f;
    uint32_t lab = g_r32(st + 0xecu), def = lab && lab < 0x02000000u - 0x40u ? g_r32(lab + 0x30u) : 0;
    if (def && def < 0x02000000u - 0x60u) {
        uint32_t av = g_r32(def + 0x5cu);
        memcpy(&a, &av, 4);
    }
    int show = in == CTL_IN_TABS || in == CTL_IN_ROWS || (in == CTL_IN_OPEN && a >= 0.5f);
    if (show != s_ctl_show) {
        s_ctl_show = show;
        s_ctl_dirty = 1;
    }
    if (s_ctl_dirty) {
        s_ctl_dirty = 0;
        ctl_compose();
    }
}
/* our row's picture: its label and value (lit when chosen, else dull as the game's other rows: half their colour), and
   while it is chosen its help line in Pan's bubble (the Controls page's: lines 33 apart around (683, 472)) */
#define CTL_OX 60
#define CTL_OY 340   /* (build 261: our row higher, 370 / 400) */
#define CTL_W 860
#define CTL_H 200
static void ctl_compose(void) {
    if (!s_vp_atlas) {
        s_vp_atlas = ux_png_decode(k_vsp_png, (int)sizeof k_vsp_png, &s_vp_aw, &s_vp_ah);
        if (!s_vp_atlas) return;
    }
    if (s_vs_page) return;   /* (the Vita Settings page has the buffers) */
    int w = s_vp_pub == 0 ? 1 : 0;
    uint32_t *b = s_vp_buf[w];
    memset(b, 0, (size_t)CTL_W * CTL_H * 4);
    s_pg_ox = CTL_OX; s_pg_oy = CTL_OY; s_pg_w = CTL_W; s_pg_h = CTL_H;
    s_pg_geom[w][0] = CTL_OX; s_pg_geom[w][1] = CTL_OY; s_pg_geom[w][2] = CTL_W; s_pg_geom[w][3] = CTL_H;
    s_vp_dull = 0;
    if (s_ctl_show) {
        int dim = s_ctl_row3 ? 256 : 128;
        vp_put(b, "ctl:L2 / R2", CTL_LX, CTL_LY, 1, dim);
        int vw = vp_put(b, s_touch ? "ctl:FRONT" : "ctl:REAR", CTL_VX, CTL_VY, 1, dim);
        if (vw) s_ctl_vw = vw;
        if (s_ctl_row3) {
            const VspHelp *hp = k_vsp_help;
            const char *hk = s_touch ? "touch:1" : "touch:0";
            while (hp->key && strcmp(hp->key, hk)) hp++;
            int n = 0;
            while (hp->key && n < 3 && hp->line[n]) n++;
            for (int i = 0; i < n; i++)
                vp_text(b, hp->line[i], 683, 472 + ((2 * i - (n - 1)) * 33) / 2);
        }
    }
    s_pg_ox = VP_OX; s_pg_oy = VP_OY; s_pg_w = VP_W; s_pg_h = VP_H;
    __atomic_store_n(&s_vp_pub, w, __ATOMIC_RELEASE);
    __atomic_add_fetch(&s_vp_ver, 1u, __ATOMIC_RELEASE);
}
/* (build 243) the help line in Pan's bubble (0x2c6f90, its number in a0, set each picture by the page taking the
   buttons): under the Vita Settings page, the main page's own for the Vita Settings row (its picture ours, empty),
   the page drawing its own over it */
void F_002c6f90(CPU *restrict c, uint8_t *restrict m);
static uint32_t s_help_vs = ~0u;
void hle_help_set(CPU *restrict c, uint8_t *restrict m) {
    uint32_t in = options_row2_input();
    if (s_ctl_row3) {   /* (build 259: our L2 / R2 row on the Controls page: the game's empty help picture, ours over it) */
        c->r[4].w[0] = 5u;
        c->r[4].w[1] = 0;
    } else if (s_opt_pending) {   /* (build 255: before the game's move, the Vita Settings row's help: 5, the page's text over it;
                              257: first, the cursor being held on Vita Settings while Save/Load's panel still sets its own) */
        c->r[4].w[0] = 5u;
        c->r[4].w[1] = 0;
    } else if (in == 0x2d1540u) s_help_vs = c->r[4].w[0];
    else if (s_vs_page == 2 && s_help_vs != ~0u) {
        c->r[4].w[0] = s_help_vs;
        c->r[4].w[1] = 0;
    }
#ifndef PLATFORM_VITA
    static uint32_t last = ~0u;
    if (c->r[4].w[0] != last) {
        last = c->r[4].w[0];
        rt_log("options: help %u (input %06x, page %d, from %06x, cursor %u, +0x370 %u +0x378 %u)", last, in, s_vs_page,
               (uint32_t)c->pc, s_opt_active ? g_r32(s_opt_active + 0x374u) : 99u, s_opt_active ? g_r32(s_opt_active + 0x370u) : 99u,
               s_opt_active ? g_r32(s_opt_active + 0x378u) : 99u);
    }
#endif
    F_002c6f90(c, m);
}
void F_002c7550(CPU *restrict c, uint8_t *restrict m);
void hle_cursor_step(CPU *restrict c, uint8_t *restrict m) {
    if (ctl_cursor_step(c, m)) return;
    uint32_t st = options_state(), p = c->r[5].w[0], bits = c->r[4].w[0];
    if (!st || p != st + 0x374u || c->r[6].w[0] != 0u || c->r[7].w[0] != 4u || g_r32(st + 0x340u) != 0x2d1540u) {
        F_002c7550(c, m);
        return;
    }
    uint32_t old = g_r32(p);
    F_002c7550(c, m);
    uint32_t now = g_r32(p);
    if (now != old && old < 4u) {
        int dir = (bits & 0x10u) ? -1 : 1;
        g_w32(p, (uint32_t)k_opt_row[(k_opt_show[old] + dir + 4) % 4]);
    }
}

uint32_t ux_pad(uint32_t b) {
    uint64_t now = rt_now_us();
    b = ctl_pad(b);   /* (build 259: the Controls page's L2 / R2 row) */
    static int vsp_off = -1;
    if (vsp_off < 0) vsp_off = getenv("IW_VSP_OFF") ? atoi(getenv("IW_VSP_OFF")) : 0;
    uint32_t in = vsp_off || g_ux_ov_on ? 0 : options_row2_input();
    if (in != 0x2cee50u && in != 0x2d1330u) s_vs_game = 0;
    if (s_vs_page == 2) {   /* (build 243: the Vita Settings page open over the game's Screen page: the game gets no buttons) */
        if (in == 0x2cee50u || in == 0x2d1330u) s_vs_wait = 0;
        if (in == 0x2d1540u && s_vs_wait > 0) {   /* (the game not yet into its Screen page) */
            s_vs_wait--;
            s_ov_cross_prev = b;
            return 0;
        }
        if (in != 0x2cee50u && in != 0x2d1330u) {   /* (the main page again, or no Options) */
            if (s_vs_back <= 0) vp_close();
            s_vs_back = 0;
            s_vs_page = 0;
        } else if (s_vs_back > 0) {
            s_vs_back--;
            s_ov_swallow &= b;
            return 0x0010u;
        } else {
            vp_pad(b);
            if (s_vs_page && s_vp_dirty) {
                s_vp_dirty = 0;
                vp_compose(s_vs_page == 2);
            }
            s_ov_cross_prev = b;
            return 0;
        }
    }
    if (!g_ux_ov_on && s_opt_first_down) {   /* (the Options' page opening on Vita Settings: one DOWN, the game's own move) */
        s_opt_first_down = 0;
        if (s_opt_pending && s_opt_active) {   /* (build 257: the cursor, held on Vita Settings, back to 0 for the game's move) */
            g_w32(s_opt_active + 0x374u, 0u);
            s_opt_down_at = g_task_steps ? g_task_steps : 1u;
            s_opt_downs++;
        }
        return (b & ~0x1000u) | 0x4000u;
    }
    if (!g_ux_ov_on && s_inject_cross > 0) {   /* (the game's own Screen page asked for: CROSS for a few reads) */
        s_inject_cross--;
        return (b & ~0x0100u) | 0x0040u;
    }
    if (!g_ux_ov_on) {
        s_ov_swallow &= b;
        b &= ~s_ov_swallow;
    }
    int vrow = in == 0x2d1540u;   /* (build 243: the page shown under its row) */
    /* (build 255: not in the opening, drawn over its fade from black before the board is in; from when the main page
       takes buttons, before the game's own move to Vita Settings too) */
    int vshow = vrow || (s_opt_pending && s_opt_active && g_r32(s_opt_active + 0x340u) == 0x2d1540u);
    int help_on = s_main_since && g_task_steps - s_main_since >= 14u;
    if (!vshow) s_vp_help_on = 0;
    else if (help_on && !s_vp_help_on) {
        s_vp_help_on = 1;
        s_vp_dirty = 1;
    }
    if (vshow != (s_vs_page == 1)) {
        s_vs_page = vshow;
        s_vp_dirty = 1;
    }
    if (s_vs_page == 1 && s_vp_dirty) {
        s_vp_dirty = 0;
        vp_compose(0);
    }
    if (vrow && (b & 0x0040u) && !(s_ov_cross_prev & 0x0040u)) {   /* (CROSS: the game opens its Screen page, the page over it) */
        s_ov_cross_prev = b;
        vp_open(b);
        s_vs_wait = 8;
        s_vp_dirty = 0;
        vp_compose(1);
        return b & ~0x0100u;
    }
    s_ov_cross_prev = b;
    int sel = (b & 0x0100u) != 0;
    if (!g_ux_ov_on) {
        if (sel) {
            if (s_sel_state == 0) {
                s_sel_state = 1;
                s_sel_t0 = now;
            } else if (s_sel_state == 1 && now - s_sel_t0 >= 700000u) {
                s_sel_state = 2;
                s_ov_from_options = 0;
                ov_open(b);
                return 0;
            }
            b &= ~0x0100u;   /* (held back: a press, or the screen's hold) */
        } else {
            if (s_sel_state == 1) s_sel_tap_until = now + 100000u;   /* (a press: to the game now) */
            s_sel_state = 0;
        }
        if (now < s_sel_tap_until) b |= 0x0100u;
        return b;
    }
    uint32_t press = b & ~s_ov_prev;
    s_ov_prev = b;
    if (s_sel_state == 2) {   /* (the hold that opened it: its release is not a press) */
        if (!sel) s_sel_state = 0;
        press &= ~0x0100u;
    }
    int ch = 0;
    int step = (press & 0x1000u) ? -1 : (press & 0x4000u) ? 1 : 0;   /* (Up / Down: the titles passed over) */
    if (step) {
        do s_ov_row = (s_ov_row + N_LINES + step) % N_LINES;
        while (k_lines[s_ov_row].kind == L_HEAD);
        s_ov_pend = -1;
        ch = 1;
        int first = s_ov_row > 0 && k_lines[s_ov_row - 1].kind == L_HEAD ? s_ov_row - 1 : s_ov_row;   /* (its title too) */
        if (first < s_ov_top) s_ov_top = first;
        if (s_ov_row >= s_ov_top + OV_VIS) s_ov_top = s_ov_row - OV_VIS + 1;
    }
    int d = (press & 0x2000u) ? 1 : (press & 0x8000u) ? -1 : 0;
    const OvLine *R = &k_lines[s_ov_row];
    if (d) {
        ch = 1;
        if (R->kind == L_MENUS) s_menus = (s_menus + 3 + d) % 3;
        else if (R->kind == L_HUD) s_hud = (s_hud + 3 + d) % 3;
        else if (R->kind == L_PACE) s_pace ^= 1;
        else if (R->kind == L_TOUCH) s_touch ^= 1;
        else if (R->kind == L_RES) s_res = (s_res + 4 + d) % 4;
        else if (R->kind == L_UNLOCK) s_ov_pend = (s_ov_pend >= 0 ? s_ov_pend : s_unlock) ^ 1;
        else {
            int n = cheats_values(R->ch), *var = cheats_var(R->ch);
            *var = (*var + n + d) % n;
        }
    }
    if ((press & 0x0040u) && R->kind == L_GAMESCREEN && s_ov_from_options && options_vita_row()) {
        ov_close(b & ~0x0040u);   /* (CROSS not held back: the game is given it) */
        s_sel_state = 0;
        s_inject_cross = 4;
        rt_log("settings screen: the game's Screen page asked for");
        return 0;
    }
    if ((press & 0x0040u) && R->kind == L_UNLOCK && s_ov_pend >= 0) {
        if (s_ov_pend != s_unlock) ux_unlock_toggle(s_ov_pend);
        s_ov_pend = -1;
        ch = 1;
    }
    if (press & (0x0100u | 0x0020u)) {
        ov_close(b);
        s_sel_state = 0;
        return 0;
    }
    if (ch) ov_render();
    return 0;
}
