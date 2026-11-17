/*
 * Movies, the game side (see movie.h). The game plays its SFD movies through its own movie module
 * (0x13c000-0x13e400: one slot of 0x160 bytes at 0x4ac960 holding the Sofdec handle, the texture address its
 * frames go to, the picture's size and a "have a frame" flag), which calls these Sofdec functions:
 *   mwPlyStartFname / mwPlyStartFnameLp   play a file (the movie's MP4 copy, if there is one, instead)
 *   mwPlyStartAfs / mwPlyStartAfsLp       play a file of an AFS archive (the stage previews: AFS0_<file>.mp4)
 *   mwSfdStop, mwPlyDestroy                stop / forget
 *   mwPlyGetStat (and the wrapper the game calls)   playing (2) until the player reaches the end (3)
 *   mwPlyGetCurFrm                         never a frame to convert and upload: the slot is told it has one
 *                                          (flag, size) so that the game draws its sprite, and that sprite's
 *                                          texture is the player's picture (gs_gles.c, g_movie_tbp)
 *   mwPlyGetTime                           the player's time
 *   the subtitle lookup (0x18bc50)         from the SFD's header (its CRITAGS block, read off the disc): the
 *                                          subtitle number for the current time, as Sofdec gives it
 *   mwPlySetOutVol, mwPlySetAudioCh        the volume; the audio channel picks the copy (BASE_1.mp4 for
 *                                          channel 1, the other language)
 * For a handle the player does not stand in for, everything goes to Sofdec as before.
 */
#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "movie.h"

#define A0 gpr(c, 4)
#define A1 gpr(c, 5)
#define A2 gpr(c, 6)
#define A3 gpr(c, 7)
#define HLE(name) void name(CPU *restrict c, uint8_t *restrict m)

/* the recompiled originals */
void F_0018abd8(CPU *restrict c, uint8_t *restrict m);   /* mwPlyStartFname */
void F_0018fac0(CPU *restrict c, uint8_t *restrict m);   /* mwPlyStartFnameLp */
void F_0018b290(CPU *restrict c, uint8_t *restrict m);   /* mwPlyStartAfs */
void F_0018fd30(CPU *restrict c, uint8_t *restrict m);   /* mwPlyStartAfsLp */
void F_0018b050(CPU *restrict c, uint8_t *restrict m);   /* mwSfdStop */
void F_00187840(CPU *restrict c, uint8_t *restrict m);   /* mwPlyDestroy */
void F_0018ce58(CPU *restrict c, uint8_t *restrict m);   /* the game's mwPlyGetStat (seamless loops as playing) */
void F_0018cec8(CPU *restrict c, uint8_t *restrict m);   /* mwPlyGetStat */
void F_001884e0(CPU *restrict c, uint8_t *restrict m);   /* mwPlyGetCurFrm */
void F_0018d410(CPU *restrict c, uint8_t *restrict m);   /* mwPlyGetTime */
void F_0018bc50(CPU *restrict c, uint8_t *restrict m);   /* the subtitle (user information) lookup */
void F_0018d540(CPU *restrict c, uint8_t *restrict m);   /* mwPlySetOutVol */
void F_0018c950(CPU *restrict c, uint8_t *restrict m);   /* mwPlySetAudioCh */

extern unsigned gGsStateSerial;

MovieShared g_movie;
uint32_t g_movie_tbp = ~0u;
int g_movie_w = 512, g_movie_h = 448, g_movie_pw = 512, g_movie_ph = 448;

static uint32_t s_h;              /* the Sofdec handle the player stands in for (0: none) */
static unsigned s_my_seq;         /* the request this handle's play is */
static uint32_t s_slot;           /* the movie module's slot showing it (0: not seen yet) */
static uint32_t s_slot_buf;       /* the slot's own frame buffer, set aside while the player stands in */
static char s_name[64];           /* (for the log) */
static uint64_t s_started_us;
static uint8_t *s_tags;           /* the SFD's CRITAGS block: subtitles */
static uint32_t s_tags_len;
static int s_last_sub = -1;
static struct { uint32_t h; int ch, vol; } s_hn[8];   /* audio channel and volume set on handles */

static int handle_info(uint32_t h, int make) {
    for (int i = 0; i < 8; i++)
        if (s_hn[i].h == h)
            return i;
    if (!make)
        return -1;
    for (int i = 0; i < 8; i++)
        if (!s_hn[i].h) {
            s_hn[i].h = h;
            s_hn[i].ch = 0;
            s_hn[i].vol = 0;
            return i;
        }
    s_hn[0].h = h;
    s_hn[0].ch = s_hn[0].vol = 0;
    return 0;
}

static int publish_volume(int db10) {
    if (db10 <= -999)
        return 0;
    double v = 32768.0 * pow(10.0, (double)db10 / 200.0);
    return v > 32768.0 ? 32768 : (int)v;
}

/* ------------------------------------------------------------------------------------------------ files */

static int file_exists(const char *path) {
    void *f = plat_file_open(path);
    if (!f)
        return 0;
    plat_file_close(f);
    return 1;
}

static const char *movies_dir(void) {
    static char d[256];
    if (!d[0]) {
        const char *e = getenv("IW_MOVIES");
        snprintf(d, sizeof d, "%s", e && *e ? e : "");
        if (!d[0])
            snprintf(d, sizeof d, "%s/movies", plat_data_dir());
    }
    return d;
}

/* "/USR/FD01A.sfd" -> "FD01A" */
static void movie_base(const char *fn, char *out, int n) {
    const char *b = fn;
    for (const char *p = fn; *p; p++)
        if (*p == '/' || *p == '\\' || *p == ':')
            b = p + 1;
    int k = 0;
    while (b[k] && b[k] != '.' && b[k] != ';' && k < n - 1) {
        out[k] = (char)toupper((unsigned char)b[k]);
        k++;
    }
    out[k] = 0;
}

/* an MP4's picture size as coded (the avc1 sample entry: the decoder's pictures are this size; the track
   header's is the display size, wider for the movies' 4:3 pixel aspect) */
static int mp4_size(const char *path, int *w, int *h) {
    void *f = plat_file_open(path);
    if (!f)
        return -1;
    enum { N = 512 * 1024 };
    uint8_t *b = malloc(N);
    long n = b ? plat_file_pread(f, b, N, 0) : -1;
    plat_file_close(f);
    int r = -1;
    for (long i = 4; i + 32 <= n; i++)
        if (!memcmp(b + i, "avc1", 4)) {
            int ww = b[i + 28] << 8 | b[i + 29], hh = b[i + 30] << 8 | b[i + 31];
            if (ww > 0 && hh > 0 && ww <= 2048 && hh <= 2048) {
                *w = ww;
                *h = hh;
                r = 0;
                break;
            }
        }
    free(b);
    return r;
}

/* the SFD's CRITAGS block (subtitles), out of the private stream 2 packets at the start of the file */
static void load_tags(const char *fn) {
    free(s_tags);
    s_tags = NULL;
    s_tags_len = 0;
    const char *p = fn;
    for (const char *q = fn; *q; q++)
        if (*q == ':')
            p = q + 1;
    uint32_t lsn, size;
    if (cd_find_file(p, &lsn, &size) != 0)
        return;
    uint32_t secs = size / 2048 < 96 ? size / 2048 : 96;
    uint8_t *d = malloc((size_t)secs * 2048), *ps2 = malloc((size_t)secs * 2048);
    uint32_t np = 0;
    if (!d || !ps2 || cd_read_sectors(lsn, secs, d) != 0) {
        free(d);
        free(ps2);
        return;
    }
    uint32_t n = secs * 2048, i = 0;
    while (i + 6 <= n) {
        if (d[i] || d[i + 1] || d[i + 2] != 1) {
            i++;
            continue;
        }
        uint8_t id = d[i + 3];
        if (id == 0xBA) {   /* pack header: MPEG-1 12 bytes, MPEG-2 14 + stuffing */
            i += (d[i + 4] >> 6) == 1 ? 14 + (i + 13 < n ? (d[i + 13] & 7) : 0) : 12;
            continue;
        }
        if (id == 0xB9)
            break;
        if (id < 0xBB) {
            i++;
            continue;
        }
        uint32_t len = (uint32_t)d[i + 4] << 8 | d[i + 5];
        if (i + 6 + len > n)
            break;
        if (id == 0xBF) {
            memcpy(ps2 + np, d + i + 6, len);
            np += len;
        }
        i += 6 + len;
    }
    for (uint32_t k = 0; k + 16 <= np; k++) {
        if (memcmp(ps2 + k, "CRITAGS", 8))
            continue;
        uint32_t len = (uint32_t)strtoul((const char *)ps2 + k + 8, NULL, 16);
        if (k + 16 + len <= np) {
            s_tags = malloc(len);
            memcpy(s_tags, ps2 + k + 16, len);
            s_tags_len = len;
        }
        break;
    }
    free(d);
    free(ps2);
}

/* CRI's tags: an 8-byte name, the content's size as 7 hex digits + NUL, the content (tags inside for blocks) */
typedef struct { const uint8_t *p; uint32_t n; } Blk;
static int tag_next(Blk *b, uint32_t *pos, char name[9], Blk *content) {
    if (*pos + 16 > b->n)
        return 0;
    memcpy(name, b->p + *pos, 8);
    name[8] = 0;
    char hex[9];
    memcpy(hex, b->p + *pos + 8, 8);
    hex[8] = 0;
    uint32_t len = (uint32_t)strtoul(hex, NULL, 16);
    if (*pos + 16 + len > b->n)
        return 0;
    content->p = b->p + *pos + 16;
    content->n = len;
    *pos += 16 + len;
    return 1;
}
static int tag_find(Blk b, const char *want, Blk *out) {
    uint32_t pos = 0;
    char name[9];
    Blk c;
    while (tag_next(&b, &pos, name, &c))
        if (!strcmp(name, want)) {
            *out = c;
            return 1;
        }
    return 0;
}
static long tag_int(Blk b, const char *want, long def) {
    Blk c;
    if (!tag_find(b, want, &c) || !c.n)
        return def;
    char t[32];
    uint32_t k = c.n < 31 ? c.n : 31;
    memcpy(t, c.p, k);
    t[k] = 0;
    return strtol(t, NULL, 10);
}

/* the subtitle shown at t_ms on channel ch: its CONTENT (Sofdec's lookup does the same over the header) */
static int subtitle_at(int ch, uint32_t t_ms, Blk *content, long *tunit, long *in, long *dur) {
    if (!s_tags)
        return 0;
    Blk all = {s_tags, s_tags_len}, blk;
    uint32_t pos = 0;
    char name[9];
    while (tag_next(&all, &pos, name, &blk)) {
        if (strcmp(name, "USRINFS"))
            continue;
        Blk type;
        if (!tag_find(blk, "TYPE", &type) || type.n < 8 || memcmp(type.p, "SUBTITLE", 8))
            continue;
        uint32_t p2 = 0;
        Blk chd;
        while (tag_next(&blk, &p2, name, &chd)) {
            if (strcmp(name, "CHDAT") || tag_int(chd, "CHNO", -1) != ch)
                continue;
            long tu = tag_int(chd, "TUNIT", 30);
            if (tu <= 0)
                tu = 30;
            long t = (long)((uint64_t)t_ms * (uint64_t)tu / 1000u);
            uint32_t p3 = 0;
            Blk td;
            while (tag_next(&chd, &p3, name, &td)) {
                if (strcmp(name, "TIMEDAT"))
                    continue;
                long a = tag_int(td, "INTIME", -1), d = tag_int(td, "DURTIME", 0);
                if (a >= 0 && t >= a && t < a + d && tag_find(td, "CONTENT", content)) {
                    *tunit = tu;
                    *in = a;
                    *dur = d;
                    return 1;
                }
            }
            return 0;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------------------------------------ requests */

static void request(int play, const char *path, int loop) {
    movie_lock();
    g_movie.req_play = play;
    g_movie.req_loop = loop;
    g_movie.req_frame = GsGpu_Frame();
    if (path)
        snprintf(g_movie.req_path, sizeof g_movie.req_path, "%s", path);
    g_movie.req_seq++;
    s_my_seq = g_movie.req_seq;
    movie_unlock();
}

static void set_tbp(uint32_t tbp) {
    if (g_movie_tbp != tbp) {
        g_movie_tbp = tbp;
        gGsStateSerial++;   /* draw states recorded with the old one are made again */
    }
}

static void movie_stop(const char *why) {
    if (!s_h)
        return;
    rt_log("movie: %s stopped (%s) after %.1f s", s_name, why, (double)(rt_now_us() - s_started_us) / 1e6);
    request(0, NULL, 0);
    if (s_slot && s_slot_buf)
        g_w32(s_slot + 0x08, s_slot_buf);   /* (the game frees it with the slot) */
    s_h = 0;
    s_slot = 0;
    s_slot_buf = 0;
    set_tbp(~0u);
    free(s_tags);
    s_tags = NULL;
    s_tags_len = 0;
}

/* (build 198) a movies/hd copy the player could not play (r197e: no memory for its pictures): from then on the
   512 x 448 copies, and the one that failed plays as its 512 x 448 copy at once (game_stat) */
static int s_hd_bad;
static char s_path[256];
static int s_path_loop, s_path_retried;
/* the MP4 copy for this file and the handle's audio channel, if there is one and the player can stand in */
static int movie_find(uint32_t h, const char *base, const char *what, char *path, int n) {
    static int enabled = -1;
    if (enabled < 0) {
        const char *e = getenv("IW_MOVIES_OFF");
        enabled = !(e && *e && *e != '0');
    }
    if (!enabled || !GsGpu_Ready() || !base[0])
        return -1;
    int i = handle_info(h, 0), ch = i >= 0 ? s_hn[i].ch : 0;
    /* (build 196) the sharper copies first: movies/hd (tools/movies/conv_hd.py: the cutscenes at 960 x 544 from a
       recording of them upscaled, with the movie's own sound); IW_MOVIES_HD=0: not */
    static int hd = -1;
    if (hd < 0) {
        const char *e = getenv("IW_MOVIES_HD");
        hd = !(e && *e == '0');
    }
    if (hd && !s_hd_bad) {
        if (ch > 0) {
            snprintf(path, n, "%s/hd/%s_%d.mp4", movies_dir(), base, ch);
            if (file_exists(path))
                return 0;
        }
        snprintf(path, n, "%s/hd/%s.mp4", movies_dir(), base);
        if (file_exists(path))
            return 0;
    }
    if (ch > 0) {
        snprintf(path, n, "%s/%s_%d.mp4", movies_dir(), base, ch);
        if (file_exists(path))
            return 0;
    }
    snprintf(path, n, "%s/%s.mp4", movies_dir(), base);
    if (file_exists(path))
        return 0;
    if (rt_log_once(base, "movie: no %s, %s plays on Sofdec (emulated)", path, what))
        ;
    return -1;
}

/* the player stands in for Sofdec on handle h (the copy is at path); sfd: the SFD on the disc (subtitles) */
static void start_player(CPU *c, uint8_t *m, uint32_t h, const char *path, const char *what, const char *sfd, int loop) {
    if (s_h)
        movie_stop("another starts");
    /* what Sofdec's own start does first: whatever the handle was playing stops */
    c->r[4].d[0] = h;
    F_0018b050(c, m);
    snprintf(s_name, sizeof s_name, "%s", what);
    int w = 512, hh = 448;
    if (mp4_size(path, &w, &hh) != 0)
        rt_log("movie: %s: no picture size found in it, taking 512x448", path);
    g_movie_pw = w;
    g_movie_ph = hh;
    /* a picture larger than the PS2's (a movies/hd copy) stands in for the disc's 512 x 448: the game is told that
       size, as the disc's movie has it, and draws its sprite so; the picture fills it */
    if (w > 640 || hh > 512) {
        w = 512;
        hh = 448;
    }
    g_movie_w = w;
    g_movie_h = hh;
    if (sfd)
        load_tags(sfd);
    else {
        free(s_tags);
        s_tags = NULL;
        s_tags_len = 0;
    }
    int i = handle_info(h, 1);
    g_movie.volume = publish_volume(s_hn[i].vol);
    request(1, path, loop);
    snprintf(s_path, sizeof s_path, "%s", path);
    s_path_loop = loop;
    s_path_retried = 0;
    s_h = h;
    s_slot = 0;
    s_slot_buf = 0;
    s_last_sub = -1;
    s_started_us = rt_now_us();
    set_tbp(~0u);
    rt_log("movie: %s plays from %s (%dx%d%s, audio channel %d%s)", what, path, g_movie_pw, g_movie_ph, loop ? ", looping" : "",
           s_hn[i].ch, s_tags ? ", subtitles" : "");
}

/* mwPlyStartFname(h, file) / mwPlyStartFnameLp */
static void start_fname(CPU *c, uint8_t *m, int loop) {
    uint32_t h = A0, fn = A1;
    const char *name = gstr(fn);
    char base[64] = "", path[256];
    if (name)
        movie_base(name, base, sizeof base);
    if (!name || movie_find(h, base, name, path, sizeof path) != 0) {
        if (s_h == h)
            movie_stop("now played by Sofdec");
        if (loop) F_0018fac0(c, m); else F_0018abd8(c, m);
        return;
    }
    char sfd[256];
    snprintf(sfd, sizeof sfd, "%s", name);
    start_player(c, m, h, path, base, sfd, loop);
}

/* mwPlyStartAfs(h, partition, file) / mwPlyStartAfsLp: a movie inside one of the game's AFS archives (the stage
   previews); its copy is AFS<partition>_<file>.mp4 */
static void start_afs(CPU *c, uint8_t *m, int loop) {
    uint32_t h = A0, pt = A1, fid = A2;
    char base[64], path[256];
    snprintf(base, sizeof base, "AFS%u_%u", pt, fid);
    if (movie_find(h, base, base, path, sizeof path) != 0) {
        if (s_h == h)
            movie_stop("now played by Sofdec");
        if (loop) F_0018fd30(c, m); else F_0018b290(c, m);
        return;
    }
    start_player(c, m, h, path, base, NULL, loop);
}

/* what the game is told: playing until the player ended (or could not play) */
static uint32_t game_stat(void) {
    if (g_movie.done_seq != s_my_seq)
        return 2;
    int st = g_movie.state;
    if (st == MV_FAILED && !s_path_retried && strstr(s_path, "/hd/")) {
        /* the HD copy could not be played: its 512 x 448 copy, at once (the game still told it is playing) */
        char sd[256];
        const char *q = strstr(s_path, "/hd/");
        snprintf(sd, sizeof sd, "%.*s/%s", (int)(q - s_path), s_path, q + 4);
        s_hd_bad = 1;
        s_path_retried = 1;
        if (file_exists(sd)) {
            rt_log("movie: %s: the HD copy could not be played after %.1f s: %s instead", s_name,
                   (double)(rt_now_us() - s_started_us) / 1e6, sd);
            int w = 512, hh = 448;
            if (mp4_size(sd, &w, &hh) == 0) {
                g_movie_pw = w;
                g_movie_ph = hh;
            }
            snprintf(s_path, sizeof s_path, "%s", sd);
            request(1, sd, s_path_loop);
            return 2;
        }
    }
    if (st == MV_ENDED || st == MV_FAILED) {
        static unsigned told;
        if (told != s_my_seq) {
            told = s_my_seq;
            rt_log("movie: %s %s after %.1f s", s_name, st == MV_ENDED ? "ended" : "could not be played",
                   (double)(rt_now_us() - s_started_us) / 1e6);
        }
        return 3;
    }
    return 2;
}

HLE(hle_mwPlyStartFname) { start_fname(c, m, 0); }
HLE(hle_mwPlyStartFnameLp) { start_fname(c, m, 1); }
HLE(hle_mwPlyStartAfs) { start_afs(c, m, 0); }
HLE(hle_mwPlyStartAfsLp) { start_afs(c, m, 1); }

HLE(hle_mwSfdStop) {
    if (s_h && A0 == s_h)
        movie_stop("by the game");
    F_0018b050(c, m);
}

HLE(hle_mwPlyDestroy) {
    uint32_t h = A0;
    if (s_h && h == s_h)
        movie_stop("handle destroyed");
    int i = handle_info(h, 0);
    if (i >= 0)
        s_hn[i].h = 0;
    F_00187840(c, m);
}

HLE(hle_mwPlyGetStatEx) {
    if (s_h && A0 == s_h) { set_ret(c, game_stat()); return; }
    F_0018ce58(c, m);
}
HLE(hle_mwPlyGetStat) {
    if (s_h && A0 == s_h) { set_ret(c, game_stat()); return; }
    F_0018cec8(c, m);
}

/* no frame to convert ever; once the player has a picture the slot that asked is told it has a frame of the
   movie's size, so that the game draws its sprite (from the slot's texture address, which the picture stands
   in for) */
HLE(hle_mwPlyGetCurFrm) {
    uint32_t h = A0, frm = A1;
    if (!s_h || h != s_h) {
        F_001884e0(c, m);
        return;
    }
    g_w32(frm, 0);
    if (g_movie.done_seq != s_my_seq || !g_movie.have_frame)
        return;
    uint32_t S = frm - 0x40;
    uint8_t *ps = gptr(S);
    if (!ps || g_r32(S) != h)
        return;
    int w = g_movie_w, hh = g_movie_h;
    /* the frame record (the size; macroblocks for a slot with its own buffer, which uploads it each frame) */
    g_w32(frm + 0x0c, (uint32_t)w);
    g_w32(frm + 0x10, (uint32_t)hh);
    g_w32(frm + 0x14, (uint32_t)(w / 16));
    g_w32(frm + 0x18, (uint32_t)(hh / 16));
    /* the slot: picture size (as its upload would have set), "have a frame" */
    g_w32(S + 0x20, (uint32_t)w);
    g_w32(S + 0x24, (uint32_t)hh);
    g_w32(S + 0x28, (uint32_t)w);
    g_w32(S + 0x2c, (uint32_t)hh);
    ps[0x14] |= 1;
    if (!s_slot) {
        s_slot = S;
        /* a slot with a frame buffer of its own uploads that buffer whole every frame (the frame used to be
           converted into it): without it the game only draws its sprite */
        s_slot_buf = g_r32(S + 0x08);
        g_w32(S + 0x08, 0);
        rt_log("movie: %s: first picture after %.2f s, drawn from GS %04x", s_name, (double)(rt_now_us() - s_started_us) / 1e6,
               g_r32(S + 0x0c) & 0x3FFF);
    }
    set_tbp(g_r32(S + 0x0c) & 0x3FFF);
}

HLE(hle_mwPlyGetTime) {
    if (!s_h || A0 != s_h) {
        F_0018d410(c, m);
        return;
    }
    g_w32(A1, g_movie.done_seq == s_my_seq ? g_movie.time_ms : 0);
    g_w32(A2, 1000);
}

/* (h, buf, size, info[5]): 1 and the subtitle's content when one shows now */
HLE(hle_mwPlySubtitle) {
    uint32_t h = A0, buf = A1, size = A2, info = A3;
    if (!s_h || h != s_h) {
        F_0018bc50(c, m);
        return;
    }
    for (int k = 0; k < 5; k++)
        g_w32(info + 4u * k, 0);
    set_ret(c, 0);
    if (g_movie.done_seq != s_my_seq || g_movie.state != MV_PLAYING)
        return;
    int ch = (int)g_r32(h + 0x560);
    Blk content;
    long tu, in, dur;
    if (!subtitle_at(ch, g_movie.time_ms, &content, &tu, &in, &dur))
        return;
    uint32_t n = content.n < size ? content.n : size;
    uint8_t *dst = gptr(buf);
    if (dst && n)
        memcpy(dst, content.p, n);
    int id = (int)in;
    g_w32(info, id != s_last_sub);
    s_last_sub = id;
    g_w32(info + 4, content.n);
    g_w32(info + 8, (uint32_t)tu);
    g_w32(info + 12, (uint32_t)in);
    g_w32(info + 16, (uint32_t)dur);
    set_ret(c, 1);
}

HLE(hle_mwPlySetOutVol) {
    int i = handle_info(A0, 1);
    s_hn[i].vol = (int)A1;
    if (s_h && A0 == s_h)
        g_movie.volume = publish_volume((int)A1);
    F_0018d540(c, m);
}

HLE(hle_mwPlySetAudioCh) {
    int i = handle_info(A0, 1);
    s_hn[i].ch = (int)A1;
    F_0018c950(c, m);
}
