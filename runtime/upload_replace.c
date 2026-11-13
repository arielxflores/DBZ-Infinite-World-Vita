/* Pictures of the game's changed as they are uploaded to GS memory (gs_core.c's transfer_finish): the game's
   messages are pictures, and its memory-card ones name the "memory card (PS2)" (the warning at start-up too), the
   controller one the "DUALSHOCK(R)2": tools/replace/messages.py found where those words are in each picture and
   wrote upload_replace_data.h (by the hash of the game's upload: rows, the columns to take out, how far to move
   the line after to centre it again). Done here to the game's own bytes: its own lettering, closed up; nothing of
   the game's is part of the port. IW_NO_REPLACE=1: the pictures as they were. */
#include <stdlib.h>
#include <string.h>
#include "rt.h"

typedef struct { int16_t y0, y1, x0, x1, shift; } RepCut;
typedef struct { uint64_t hash; uint32_t len; uint16_t w, h; uint8_t bg; uint64_t new_hash; uint8_t ncuts; const RepCut *cuts; } Rep;
#include "upload_replace_data.h"
#include "upload_replace_data2.h"   /* (tools/replace/help_ps2.py: the Options' Save / Load help lines) */
/* pictures with rows painted over (tools/replace/labels.py: our own lettering, in the picture's palette indices) */
typedef struct { uint64_t hash; uint32_t len; uint64_t new_hash; uint16_t w, y0, rows; const uint8_t *pix; } Paint;
#include "upload_replace_paint.h"
/* 8-bit pictures drawn over whole (tools/replace/vitapad.py: the Options' controller picture as a PS Vita) */
#include "upload_replace_pad.h"

static inline int px_get(const uint8_t *b, uint32_t i) { return (b[i >> 1] >> ((i & 1) * 4)) & 15; }
static inline void px_set(uint8_t *b, uint32_t i, int v) {
    uint8_t *p = &b[i >> 1];
    *p = (i & 1) ? (uint8_t)((*p & 0x0F) | (v << 4)) : (uint8_t)((*p & 0xF0) | v);
}

static const uint8_t *upload_replacement_make(uint64_t h, const uint8_t *src, uint32_t len, uint64_t *new_hash);

/* (the Vita picture's version: 1 while the Options screen's task is on its main menu, where its "Controller" panel shows
   the picture alone on its grid (task "Option Main" at 0x2d3280, 0x2d3290 as it opens: tools/replace/vitapad.py moves
   it to the grid's middle there); 0 on the Controller page (0x2d2e80: its label lines end at the buttons) and
   elsewhere. The game uploads it as the panel comes up and on each picture of the Controller page.) */
static int pad_variant(void) {
    uint32_t n, v;
    memcpy(&n, g_ram + 0x4acd58u, 4);
    for (int k = 0; k < 256 && n && (n & 0x1FFFFFFu) != 0x4acd70u; k++) {
        memcpy(&v, g_ram + ((n + 0x1cu) & 0x1FFFFFFu), 4);
        if (v == 0x2d3280u || v == 0x2d3290u)
            return 1;
        memcpy(&n, g_ram + ((n + 0x28u) & 0x1FFFFFFu), 4);
    }
    return 0;
}
static int is_pad8(uint64_t h) {
    for (unsigned i = 0; k_paint8[i].len; i++)
        if (k_paint8[i].hash == h)
            return 1;
    return 0;
}
/* src: the upload's bytes (len). The changed picture (a buffer of ours, until the next call), or NULL. */
const uint8_t *upload_replacement(uint64_t h, const uint8_t *src, uint32_t len, uint64_t *new_hash) {
    static int off = -1;
    if (off < 0) {
        off = getenv("IW_NO_REPLACE") != NULL;
        rt_log("pictures: %d of the game's messages without the PS2's name%s", (int)(sizeof k_rep / sizeof k_rep[0]) - 1,
               off ? " (not: IW_NO_REPLACE)" : "");
    }
    if (off)
        return NULL;
    /* (the last picture changed, again: menus upload their help lines every picture, ~60 times a second) */
    static uint64_t last_in, last_out;
    static uint32_t last_len;
    static const uint8_t *last_buf;
    if (last_buf && h == last_in && len == last_len && !is_pad8(h)) {   /* (the Vita picture: its version may change) */
        *new_hash = last_out;
        return last_buf;
    }
    const uint8_t *res = upload_replacement_make(h, src, len, new_hash);
    if (res) {
        last_in = h;
        last_len = len;
        last_out = *new_hash;
        last_buf = res;
    }
    return res;
}

static const uint8_t *upload_replacement_make(uint64_t h, const uint8_t *src, uint32_t len, uint64_t *new_hash) {
    int pv = -1;
    for (unsigned i = 0; k_paint8[i].len; i++) {
        const Paint8 *r = &k_paint8[i];
        if (r->hash != h || r->len != len || (uint32_t)r->w * r->h != len)
            continue;
        if (pv < 0)
            pv = pad_variant();
        if (r->variant != pv)
            continue;
        static uint8_t *p8;
        static uint32_t p8cap;
        if (p8cap < len) {
            free(p8);
            p8 = malloc(len);
            p8cap = p8 ? len : 0;
        }
        if (!p8)
            return NULL;
        uint32_t o = 0;
        for (uint32_t k = 0; k + 1 < r->nrle && o < len; k += 2)
            for (uint32_t n = r->rle[k]; n && o < len; n--)
                p8[o++] = r->rle[k + 1];
        if (o != len)
            return NULL;
        *new_hash = r->new_hash;
        return p8;
    }
    for (unsigned i = 0; k_paint[i].len; i++) {
        const Paint *r = &k_paint[i];
        if (r->hash != h || r->len != len)
            continue;
        uint32_t rowb = r->w / 2u, at = r->y0 * rowb, n = r->rows * rowb;
        if (at + n > len)
            return NULL;
        static uint8_t *pbuf;
        static uint32_t pcap;
        if (pcap < len) {
            free(pbuf);
            pbuf = malloc(len);
            pcap = pbuf ? len : 0;
        }
        if (!pbuf)
            return NULL;
        memcpy(pbuf, src, len);
        memcpy(pbuf + at, r->pix, n);
        *new_hash = r->new_hash;
        return pbuf;
    }
    for (unsigned t = 0; t < 2; t++)
    for (unsigned i = 0; (t ? k_rep2 : k_rep)[i].len; i++) {
        const Rep *r = &(t ? k_rep2 : k_rep)[i];
        if (r->hash != h || r->len != len || r->w > 1024)
            continue;
        static uint8_t *buf;
        static uint32_t cap;
        static uint8_t row[1024];
        if (cap < len) {
            free(buf);
            buf = malloc(len);
            cap = buf ? len : 0;
        }
        if (!buf)
            return NULL;
        memcpy(buf, src, len);
        for (unsigned c = 0; c < r->ncuts; c++) {
            const RepCut *k = &r->cuts[c];
            int w = r->w;
            for (int y = k->y0; y < k->y1 && y < r->h; y++) {
                uint32_t base = (uint32_t)y * (uint32_t)w;
                int n = 0;
                for (int x = 0; x < w; x++)
                    if (x < k->x0 || x >= k->x1)
                        row[n++] = (uint8_t)px_get(buf, base + (uint32_t)x);
                for (; n < w; n++)
                    row[n] = r->bg;
                for (int x = 0; x < w; x++) {
                    int sx = x - k->shift;
                    px_set(buf, base + (uint32_t)x, (sx >= 0 && sx < w) ? row[sx] : r->bg);
                }
            }
        }
        *new_hash = r->new_hash;
#ifndef PLATFORM_VITA
        if (getenv("IW_REPLACE_CHECK")) {   /* (PC: the same bytes as messages.py made) */
            extern uint64_t Gs_BytesHash(const uint8_t *p, uint32_t n);
            uint64_t got = Gs_BytesHash(buf, len);
            rt_log("pictures: %016llx changed: %s", (unsigned long long)h, got == r->new_hash ? "as made" : "DIFFERENT from messages.py's");
        }
#endif
        return buf;
    }
    return NULL;
}
