/* Scripted buttons for unattended runs (PC and Vita): IW_PAD_SCRIPT, IW_PAD_CMD, IW_PAD_AUTO (environment, or
   ux0:data/iw/env.txt on the Vita). Pressed on top of the real controls. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"

extern volatile uint32_t g_task_steps;

/* The game's task list (tasks.c): each task's function at +0x1c changes as the screen it runs goes from state to
   state ("# TITLE #" 2da2e0 waits for START, 2da070 the New Game / Load Game menu; "# FADE #" 27d630 no fade on;
   "# MC MAIN #" 2b4140 / 2b3a60 / 2b3d50 the memory card's questions; ...), so a test script can wait for them. */
#define PS_TASK_HEAD 0x4acd58u
static inline uint32_t ps_w(uint32_t a) {
    uint32_t v;
    memcpy(&v, g_ram + (a & 0x1FFFFFFu), 4);
    return v;
}
static int ps_task_present(uint32_t fn) {
    uint32_t n = ps_w(PS_TASK_HEAD);
    for (int k = 0; k < 256 && n && (n & 0x1FFFFFFu) != 0x4acd70u; k++, n = ps_w(n + 0x28u))
        if (ps_w(n + 0x1cu) == fn)
            return 1;
    return 0;
}
static void ps_task_list(char *buf, size_t sz) {
    size_t o = 0;
    buf[0] = 0;
    uint32_t n = ps_w(PS_TASK_HEAD);
    for (int k = 0; k < 256 && n && (n & 0x1FFFFFFu) != 0x4acd70u && o + 40 < sz; k++, n = ps_w(n + 0x28u)) {
        char nm[17];
        memcpy(nm, g_ram + (n & 0x1FFFFFFu), 16);
        nm[16] = 0;
        o += (size_t)snprintf(buf + o, sz - o, "%s%x %s", k ? " | " : "", ps_w(n + 0x1cu), nm);
    }
}

static uint32_t ps_buttons(const char *sc, size_t len) {
    static const struct { const char *n; uint32_t b; } names[] = {
        {"start", 0x0800}, {"select", 0x0100}, {"up", 0x1000}, {"right", 0x2000}, {"down", 0x4000},
        {"left", 0x8000}, {"l2", 0x1}, {"r2", 0x2}, {"l1", 0x4}, {"r1", 0x8}, {"triangle", 0x10},
        {"circle", 0x20}, {"cross", 0x40}, {"square", 0x80}};
    uint32_t bits = 0;
    while (len) {
        size_t l = 0;
        while (l < len && sc[l] != '+') l++;
        for (size_t k = 0; k < sizeof names / sizeof names[0]; k++)
            if (strlen(names[k].n) == l && !strncmp(sc, names[k].n, l))
                bits |= names[k].b;
        sc += l;
        len -= l;
        if (len) { sc++; len--; }
    }
    return bits;
}

/* IW_PAD_SEQ="?2da2e0,+20,start,?2da070,+30,cross,...": a script run in order, each item once the last is done:
     ?fn      wait for a task with that function (hex) in the game's task list   !fn  wait for none
     #path=v  wait till a word in memory is v (#path!v: is not); path: hex address or gp-off (the game's gp), then
              ':off' steps that read a pointer there and add off ("#gp-7064:330!0": the word at *(gp-0x7064)+0x330);
              #path<f, #path>f: a float there below / above f (decimal)
     +n       wait n of the game's steps (its task list's runs: ~60 a second, fewer when the game runs slow)
     buttons  down, cross, down+cross, ... held 6 steps (button:n for n), then 6 steps released; button*k: k times
     button/cond  held (6 steps, or :n) every 30 steps till the condition (?fn, !fn, #path=v, #path!v; the ? may
              be left out) holds
     [ ... ]  the items between again and again
   Each item's start goes to the log with the frame and the game's task list (a run's log shows where each press
   landed). For screens whose timing differs between runs and machines (loads, the attract loop). */
typedef struct { uint8_t type, neg; uint32_t path[4], np, val; } PsCond;   /* type: 0 task, 1 memory word, 2 / 3 float below / above */
typedef struct { uint8_t kind; PsCond c; uint32_t arg, bits, hold, times; } PsItem;   /* kind: 0 wait, 2 steps, 3 press, 4 press till, 6/7 loop */
static const char *ps_cond_parse(const char *q, PsCond *c) {
    memset(c, 0, sizeof *c);
    if (*q == '#') {
        c->type = 1;
        q++;
        while (c->np < 4) {
            uint32_t kernel_main_gp(void);
            if (c->np == 0 && !strncmp(q, "gp-", 3)) {
                c->path[c->np++] = 0x80000000u | (uint32_t)strtoul(q + 3, (char **)&q, 16);   /* (gp-relative) */
            } else
                c->path[c->np++] = (uint32_t)strtoul(q, (char **)&q, 16);
            if (*q != ':') break;
            q++;
        }
        if (*q == '<' || *q == '>') {   /* a float below / above a (decimal) value */
            c->type = *q == '<' ? 2 : 3;
            float f = strtof(q + 1, (char **)&q);
            memcpy(&c->val, &f, 4);
            return q;
        }
        c->neg = *q == '!';
        if (*q == '=' || *q == '!') q++;
        c->val = (uint32_t)strtoul(q, (char **)&q, 16);
    } else {
        c->neg = *q == '!';
        if (*q == '?' || *q == '!') q++;
        c->path[0] = (uint32_t)strtoul(q, (char **)&q, 16);
    }
    return q;
}
static int ps_cond(const PsCond *c) {
    if (c->type == 0)
        return ps_task_present(c->path[0]) != c->neg;
    uint32_t kernel_main_gp(void);
    uint32_t a = c->path[0] & 0x80000000u ? kernel_main_gp() - (c->path[0] & 0x7FFFFFFFu) : c->path[0];
    for (uint32_t i = 1; i < c->np; i++)
        a = ps_w(a) + c->path[i];
    if (c->type >= 2) {
        uint32_t w = ps_w(a);
        float f, v;
        memcpy(&f, &w, 4);
        memcpy(&v, &c->val, 4);
        return c->type == 2 ? f < v : f > v;
    }
    return (ps_w(a) == c->val) != c->neg;
}
static uint32_t pad_seq_buttons(void) {
    static int init, n, cur, loop_at, loops;
    static PsItem it[512];
    static uint32_t t0, phase;
    if (!init) {
        init = 1;
        const char *sc = getenv("IW_PAD_SEQ");
        while (sc && *sc && n < 512) {
            size_t len = strcspn(sc, ",");
            PsItem x = {0};
            if (*sc == '[' || *sc == ']') {   /* a loop: ] goes back to the item after the last [ */
                x.kind = *sc == '[' ? 6 : 7;
            } else if (*sc == '?' || *sc == '!' || *sc == '#') {
                x.kind = 0;
                ps_cond_parse(sc, &x.c);
            } else if (*sc == '+') {
                x.kind = 2;
                x.arg = (uint32_t)strtoul(sc + 1, NULL, 10);
            } else {
                x.kind = 3;
                size_t bl = strcspn(sc, ":*/,");
                x.bits = ps_buttons(sc, bl);
                x.hold = 6;
                x.times = 1;
                const char *q = sc + bl;
                while (q < sc + len) {
                    if (*q == ':') x.hold = (uint32_t)strtoul(q + 1, (char **)&q, 10);
                    else if (*q == '*') x.times = (uint32_t)strtoul(q + 1, (char **)&q, 10);
                    else if (*q == '/') { x.kind = 4; q = ps_cond_parse(q + 1, &x.c); }
                    else q++;
                }
                if (!x.hold) x.hold = 1;
                if (!x.times) x.times = 1;
            }
            it[n++] = x;
            sc += len;
            if (*sc == ',') sc++;
        }
        if (n) rt_log("pad: IW_PAD_SEQ, %d items", n);
    }
    while (cur < n) {
        PsItem *x = &it[cur];
        if (phase == 0) {
            char tl[600];
            ps_task_list(tl, sizeof tl);
            if (x->kind < 6)
                rt_log("pad seq: item %d (%c%x) at frame %u, step %u, loop %d; tasks: %s", cur, "w?+bp"[x->kind],
                       x->kind >= 3 ? x->bits : x->kind == 2 ? x->arg : x->c.path[x->c.np ? x->c.np - 1 : 0],
                       (unsigned)g_frame_count, (unsigned)g_task_steps, loops, tl);
            phase = 1;
            t0 = g_task_steps;
        }
        if (x->kind == 6) { loop_at = cur + 1; cur++; phase = 0; continue; }
        if (x->kind == 7) { cur = loop_at; phase = 0; loops++; continue; }
        if (x->kind == 0) {
            if (ps_cond(&x->c)) { cur++; phase = 0; continue; }
            return 0;
        }
        if (x->kind == 2) {
            if (g_task_steps - t0 >= x->arg) { cur++; phase = 0; continue; }
            return 0;
        }
        if (x->kind == 4) {   /* held (hold steps in 30) till the condition holds */
            if (ps_cond(&x->c)) { cur++; phase = 0; continue; }
            return (g_task_steps - t0) % (x->hold > 24 ? x->hold + 6 : 30) < x->hold ? x->bits : 0;
        }
        /* a press: held, then released 6 steps, x->times times */
        uint32_t el = g_task_steps - t0, per = x->hold + 6;
        if (el >= per * x->times) { cur++; phase = 0; continue; }
        return el % per < x->hold ? x->bits : 0;
    }
    return 0;
}

static uint32_t pad_script_timed(void);
uint32_t pad_script_buttons(void) {
    static int seq = -1;
    if (seq < 0) seq = getenv("IW_PAD_SEQ") != NULL;
    return (seq ? pad_seq_buttons() : 0) | pad_script_timed();
}

static uint32_t pad_script_timed(void) {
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
            if (!fgets(line, sizeof line, cf) || !strchr(line, '\n'))
                line[0] = 0;   /* (nothing new, or a line not written whole yet) */
            if (!strncmp(line, "peek ", 5)) {   /* "peek gp-7064 358 ..": words, each path step a pointer read (PC) */
                cmdpos = ftell(cf);
                uint32_t kernel_main_gp(void);
                char *q = line + 5;
                uint32_t a = 0;
                int first = 1;
                char out[256];
                int o = 0;
                while (*q && *q != '\n') {
                    while (*q == ' ') q++;
                    if (!*q || *q == '\n') break;
                    uint32_t v;
                    if (!strncmp(q, "gp-", 3)) { v = kernel_main_gp() - (uint32_t)strtoul(q + 3, &q, 16); }
                    else v = (uint32_t)strtoul(q, &q, 16);
                    a = first ? v : ps_w(a) + v;
                    first = 0;
                }
                for (int k = 0; k < 4; k++) o += snprintf(out + o, sizeof out - o, " %08x", ps_w(a + 4u * k));
                fprintf(stderr, "pad cmd at frame %u: peek %08x:%s\n", (unsigned)g_frame_count, a, out);
                line[0] = 0;
            } else if (!strncmp(line, "tasks", 5)) {   /* "tasks": the game's task list, to the log */
                cmdpos = ftell(cf);
                char tl[1200];
                ps_task_list(tl, sizeof tl);
                fprintf(stderr, "pad cmd at frame %u: tasks: %s\n", (unsigned)g_frame_count, tl);
                line[0] = 0;
            } else if (!strncmp(line, "dump ", 5)) {
                /* "dump <file>": main memory written to that file (finding the game's screen variables, PC) */
                cmdpos = ftell(cf);
                *strchr(line, '\n') = 0;
                FILE *df = fopen(line + 5, "wb");
                if (df) {
                    fwrite(g_ram, 1, 32u << 20, df);
                    fclose(df);
                }
                fprintf(stderr, "pad cmd at frame %u: dumped memory to %s\n", (unsigned)g_frame_count, line + 5);
                line[0] = 0;
            } else if (line[0]) {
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
                fprintf(stderr, "pad cmd at frame %u: %s", (unsigned)g_frame_count, line);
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
