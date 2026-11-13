/* Scripted buttons for unattended runs (PC and Vita): IW_PAD_SCRIPT, IW_PAD_CMD, IW_PAD_AUTO (environment, or
   ux0:data/iw/env.txt on the Vita). Pressed on top of the real controls. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"

uint32_t pad_script_buttons(void) {
    /* IW_PAD_SCRIPT="1500=start,1700=cross+down,...": buttons held for 8 frames from the given frame (vblank count);
       IW_PAD_AUTO=1: press START now and then (to get through title screens unattended) */
    static int autopress = -1, nscript;
    static struct { uint32_t frame, bits; } script[256];
    if (autopress < 0) {
        autopress = getenv("IW_PAD_AUTO") != NULL;
        const char *sc = getenv("IW_PAD_SCRIPT");
        while (sc && *sc && nscript < 256) {
            uint32_t f = (uint32_t)strtoul(sc, (char **)&sc, 10), bits = 0;
            if (*sc == '=')
                sc++;
            for (;;) {
                static const struct { const char *n; uint32_t b; } names[] = {
                    {"start", 0x0800}, {"select", 0x0100}, {"up", 0x1000}, {"right", 0x2000}, {"down", 0x4000},
                    {"left", 0x8000}, {"l2", 0x1}, {"r2", 0x2}, {"l1", 0x4}, {"r1", 0x8}, {"triangle", 0x10},
                    {"circle", 0x20}, {"cross", 0x40}, {"square", 0x80}};
                size_t len = strcspn(sc, "+,");
                for (size_t k = 0; k < sizeof names / sizeof names[0]; k++)
                    if (strlen(names[k].n) == len && !strncmp(sc, names[k].n, len))
                        bits |= names[k].b;
                sc += len;
                if (*sc != '+')
                    break;
                sc++;
            }
            script[nscript].frame = f;
            script[nscript++].bits = bits;
            if (*sc == ',')
                sc++;
        }
    }
    for (int i = 0; i < nscript; i++)
        if (g_frame_count >= script[i].frame && g_frame_count < script[i].frame + 8)
            return script[i].bits;
    /* IW_PAD_CMD=<file>: lines appended to it ("cross", "down+cross", "start 20") press buttons from now on,
       for the given number of frames (8 by default): for driving a running test by hand */
    static const char *cmdfile;
    static long cmdpos;
    static uint32_t held_bits, held_until, next_poll;
    if (!cmdfile)
        cmdfile = getenv("IW_PAD_CMD") ? getenv("IW_PAD_CMD") : "";
    if (*cmdfile && g_frame_count >= next_poll && g_frame_count >= held_until) {
        next_poll = g_frame_count + 4;
        FILE *cf = fopen(cmdfile, "r");
        if (cf) {
            fseek(cf, cmdpos, SEEK_SET);
            char line[128];
            if (fgets(line, sizeof line, cf) && strchr(line, '\n')) {
                cmdpos = ftell(cf);
                uint32_t bits = 0, frames = 8;
                char *sp = strchr(line, ' ');
                if (sp)
                    frames = (uint32_t)atoi(sp + 1);
                static const struct { const char *n; uint32_t b; } names[] = {
                    {"start", 0x0800}, {"select", 0x0100}, {"up", 0x1000}, {"right", 0x2000}, {"down", 0x4000},
                    {"left", 0x8000}, {"l2", 0x1}, {"r2", 0x2}, {"l1", 0x4}, {"r1", 0x8}, {"triangle", 0x10},
                    {"circle", 0x20}, {"cross", 0x40}, {"square", 0x80}};
                for (size_t k = 0; k < sizeof names / sizeof names[0]; k++)
                    if (strstr(line, names[k].n))
                        bits |= names[k].b;
                held_bits = bits;
                held_until = g_frame_count + frames;
            }
            fclose(cf);
        }
    }
    if (g_frame_count < held_until)
        return held_bits;
    if (autopress && ((g_frame_count / 25) % 8) == 0)
        return 0x0800;   /* START (SCE_PADstart) */
    return 0;
}
