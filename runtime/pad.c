/* libpad, high level: one DualShock 2 in port 0, read from the host's controls. */
#include <stdlib.h>
#include <string.h>
#include "rt.h"

#define A0 gpr(c, 4)
#define A1 gpr(c, 5)
#define A2 gpr(c, 6)
#define A3 gpr(c, 7)
#define HLE(name) void name(CPU *restrict c, uint8_t *restrict m)

static int s_pressure;

HLE(hle_scePadInit) { (void)m; set_ret(c, 1); }
HLE(hle_scePadEnd) { (void)m; set_ret(c, 1); }
HLE(hle_scePadPortOpen) {
    (void)m;
    rt_log("pad: open port %u slot %u buffer %08x", A0, A1, A2);
    set_ret(c, 1);
}
HLE(hle_scePadPortClose) { (void)m; set_ret(c, 1); }

/* Dragon Mission's third-person fields: the field's task "[MSNF] MAIN" on the game's list (tasks.c) and no fight's
   "[BTL] MAIN" (by their names: the tasks' functions change with their states). There the Vita's shoulder buttons
   and its rear touch pad trade places (plat_vita.c plat_pad_buttons): the field's L2 / R2 on L / R. */
static int task_named(const char *nm, const char *s) {
    size_t l = strlen(s);
    return !strncmp(nm, s, l) && (nm[l] == 0 || nm[l] == ' ');
}
int pad_dm_field(void) {
    int field = 0;
    uint32_t n;
    memcpy(&n, g_ram + 0x4acd58u, 4);
    for (int k = 0; k < 256 && n && (n & 0x1FFFFFFu) != 0x4acd70u; k++) {
        const char *nm = (const char *)g_ram + (n & 0x1FFFFFFu);
        if (task_named(nm, "[BTL] MAIN")) {
            field = 0;
            break;
        }
        if (task_named(nm, "[MSNF] MAIN"))
            field = 1;
        memcpy(&n, g_ram + ((n + 0x28u) & 0x1FFFFFFu), 4);
    }
#ifndef PLATFORM_VITA
    static int last = -1;
    if (field != last && getenv("IW_PAD_LOG")) {
        extern volatile uint32_t g_task_steps;
        rt_log("pad: step %u: %s", g_task_steps,
               field ? "Dragon Mission's field (the Vita's L / R and rear pad trade places)" : "not a Dragon Mission field");
    }
    last = field;
#endif
    return field;
}

/* scePadGetState: 6 = stable, 0 = disconnected */
HLE(hle_scePadGetState) { (void)m; set_ret(c, (A0 == 0 && A1 == 0) ? 6 : 0); }
HLE(hle_scePadGetReqState) { (void)m; set_ret(c, 0); }
HLE(hle_scePadSetReqState) { (void)m; set_ret(c, 0); }

/* int scePadRead(int port, int slot, unsigned char *rdata) */
extern uint32_t intro_pad(uint32_t b);
extern uint32_t ux_pad(uint32_t b);   /* (ux.c) */
extern int ux_overlay_open(void);
HLE(hle_scePadRead) {
    (void)m;
    uint8_t *p = gptr(A2);
    if (!p || A0 != 0 || A1 != 0) {
        if (p)
            memset(p, 0, 32);
        set_ret(c, 0);
        return;
    }
    uint32_t b = plat_pad_buttons();   /* active high, PS2 bit order */
    b = intro_pad(b);   /* (tasks.c: Cross or START at the start skips to the title) */
    b = ux_pad(b);      /* (ux.c: held SELECT opens the port's settings screen; while it is up the game gets nothing) */
#ifndef PLATFORM_VITA
    if (getenv("IW_PAD_LOG"))
        pad_dm_field();   /* (logs the Dragon Mission field coming and going) */
#endif
    uint8_t d[32];
    memset(d, 0, sizeof d);
    d[0] = 0;
    d[1] = s_pressure ? 0x79 : 0x73;
    uint16_t lowact = (uint16_t)~b;
    d[2] = (uint8_t)(lowact >> 8);
    d[3] = (uint8_t)lowact;
    uint8_t sticks[4];
    plat_pad_sticks(sticks);
    if (ux_overlay_open())
        sticks[0] = sticks[1] = sticks[2] = sticks[3] = 0x80;
    d[4] = sticks[0];   /* right x */
    d[5] = sticks[1];   /* right y */
    d[6] = sticks[2];   /* left x */
    d[7] = sticks[3];   /* left y */
#ifndef PLATFORM_VITA
    {   /* IW_DPAD_STICK=1 (PC): the d-pad (a test script's presses) as the left stick too (the story's fields move
           by the stick only) */
        static int on = -1;
        if (on < 0) on = getenv("IW_DPAD_STICK") != NULL;
        if (on) {
            if (b & 0x8000) d[6] = 0x00;
            if (b & 0x2000) d[6] = 0xFF;
            if (b & 0x1000) d[7] = 0x00;
            if (b & 0x4000) d[7] = 0xFF;
        }
    }
#endif
    /* pressure: right left up down triangle circle cross square L1 R1 L2 R2 */
    static const uint16_t pb[12] = {0x2000, 0x8000, 0x1000, 0x4000, 0x0010, 0x0020, 0x0040, 0x0080,
                                    0x0004, 0x0008, 0x0001, 0x0002};
    for (int i = 0; i < 12; i++)
        d[8 + i] = (b & pb[i]) ? 0xFF : 0;
    memcpy(p, d, 32);
    set_ret(c, 32);
}

/* scePadInfoMode(port, slot, term, offs) */
HLE(hle_scePadInfoMode) {
    (void)m;
    int term = (int)A2, offs = (int)A3;
    uint32_t r = 0;
    switch (term) {
    case 1: r = 7; break;    /* current ID: DualShock */
    case 2: r = 7; break;    /* current extended ID */
    case 3: r = 1; break;    /* current offset */
    case 4: r = offs == -1 ? 2 : (offs == 0 ? 4 : 7); break;   /* ID table */
    }
    set_ret(c, r);
}

HLE(hle_scePadInfoAct) {
    (void)m;
    int act = (int)A2, term = (int)A3;
    if (act == -1)
        set_ret(c, 2);
    else
        set_ret(c, act == 0 ? (term == 0 ? 0 : term == 1 ? 1 : term == 2 ? 1 : 1) : (term == 0 ? 1 : term == 1 ? 1 : term == 2 ? 8 : 1));
}

HLE(hle_scePadInfoComb) { (void)m; set_ret(c, 0); }
HLE(hle_scePadSetMainMode) { (void)m; set_ret(c, 1); }
HLE(hle_scePadSetActAlign) { (void)m; set_ret(c, 1); }
HLE(hle_scePadSetActDirect) { (void)m; set_ret(c, 1); }
HLE(hle_scePadInfoPressMode) { (void)m; set_ret(c, 1); }
HLE(hle_scePadEnterPressMode) { (void)m; s_pressure = 1; set_ret(c, 1); }
HLE(hle_scePadExitPressMode) { (void)m; s_pressure = 0; set_ret(c, 1); }
HLE(hle_scePadGetFrameCount) { (void)m; set_ret(c, g_frame_count); }
HLE(hle_scePadGetPortMax) { (void)m; set_ret(c, 2); }
HLE(hle_scePadGetSlotMax) { (void)m; set_ret(c, 1); }
HLE(hle_scePadGetModVersion) { (void)m; set_ret(c, 0x0400); }
HLE(hle_scePadSetVrefParam) { (void)m; set_ret(c, 1); }
HLE(hle_scePadGetButtonMask) { (void)m; set_ret(c, 0xFFFFF); }
HLE(hle_scePadSetButtonInfo) { (void)m; set_ret(c, 1); }
HLE(hle_scePadSetWarningLevel) { (void)m; set_ret(c, 0); }
HLE(hle_scePadGetDmaStr) { (void)m; set_ret(c, 0); }
HLE(hle_scePadStateIntToStr) {
    (void)m;
    uint8_t *p = gptr(A1);
    if (p)
        strcpy((char *)p, A0 == 6 ? "STABLE" : "DISCONNECT");
    set_ret(c, 0);
}
