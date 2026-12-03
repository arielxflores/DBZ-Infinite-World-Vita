/* Pictures of the game's changed as they are uploaded to GS memory (gs_core.c's transfer_finish): the game's
   messages are pictures, and its memory-card ones name the "memory card (PS2)" (the warning at start-up too, and the
   Options' Save / Load help lines), its slot, a controller to unplug and the console's reset, the controller one the
   "DUALSHOCK(R)2": tools/replace/messages.py found where those words are in each picture and wrote
   upload_replace_data.h (by the hash of the game's upload: rows, the columns to take out, how far to move the line
   after to centre it again). Done here to the game's own bytes: its own lettering, closed up; nothing of the game's
   is part of the port. IW_NO_REPLACE=1: the pictures as they were. */
#include <stdlib.h>
#include <string.h>
#include "rt.h"

/* a cut: rows y0..y1, columns x0..x1 out (the rest closed up, bg after), then the rows moved right by shift; shift
   REP_ERASE: those rows and columns cleared to bg; REP_COPY: they are copied to the next cut's y0, x0 (its shift
   REP_COPY_TO); x0 -1: the rows moved down shift rows (those they leave bg) */
typedef struct { int16_t y0, y1, x0, x1, shift; } RepCut;
#define REP_ERASE (-32768)
#define REP_COPY (-32767)
#define REP_COPY_TO (-32766)
typedef struct { uint64_t hash; uint32_t len; uint16_t w, h; uint8_t bg; uint64_t new_hash; uint8_t ncuts; const RepCut *cuts; } Rep;
#include "upload_replace_data.h"
/* pictures with rows painted over (tools/replace/paints.py: our own drawing, in the picture's palette indices) */
typedef struct { uint64_t hash; uint32_t len; uint64_t new_hash; uint16_t w, y0, rows; const uint8_t *pix; } Paint;
#include "upload_replace_paint.h"
/* 8-bit pictures drawn over whole (tools/replace/vitapad.py: the Options' controller picture as a PS Vita) */
#include "upload_replace_pad.h"
/* pictures with a rectangle of ours and rows moved across, 8-bit or 4-bit (tools/replace/controls.py: "Controller" as
   "Controls" in the Options and on the Controller page), and more of the 4-bit cuts (the Options' help line) */
typedef struct {
    uint64_t hash; uint32_t len; uint16_t w, h, bits; uint64_t new_hash;
    uint16_t px0, py0, pw, ph; const uint8_t *pix;   /* (ours: pw x ph indices at px0, py0, an index a byte) */
    uint16_t sy0, sy1, shift; uint8_t fill;          /* (then rows sy0..sy1 moved right by shift, fill from the left) */
} Edit;
#include "upload_replace_ctl.h"
#include "upload_replace_vs.h"

static inline int px_get(const uint8_t *b, uint32_t i) { return (b[i >> 1] >> ((i & 1) * 4)) & 15; }
static inline void px_set(uint8_t *b, uint32_t i, int v) {
    uint8_t *p = &b[i >> 1];
    *p = (i & 1) ? (uint8_t)((*p & 0x0F) | (v << 4)) : (uint8_t)((*p & 0xF0) | v);
}

static void edit_apply(const Edit *e, uint8_t *ebuf) {
    const uint32_t w = e->w;
    if (e->bits == 8) {
        for (uint32_t y = 0; y < e->ph; y++)
            memcpy(ebuf + (e->py0 + y) * w + e->px0, e->pix + y * e->pw, e->pw);
        for (uint32_t y = e->sy0; y < e->sy1 && e->shift; y++) {
            uint8_t *row = ebuf + y * w;
            memmove(row + e->shift, row, (size_t)(w - e->shift));
            memset(row, e->fill, e->shift);
        }
    } else {
        for (uint32_t y = 0; y < e->ph; y++)
            for (uint32_t x = 0; x < e->pw; x++)
                px_set(ebuf, (e->py0 + y) * w + e->px0 + x, e->pix[y * e->pw + x]);
        for (uint32_t y = e->sy0; y < e->sy1 && e->shift; y++) {
            for (uint32_t x = w - 1; x >= e->shift; x--)
                px_set(ebuf, y * w + x, px_get(ebuf, y * w + x - e->shift));
            for (uint32_t x = 0; x < e->shift; x++)
                px_set(ebuf, y * w + x, e->fill);
        }
    }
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
/* (IW_PAD_ANIM=0: the grid's own picture uploaded, as before build 178; else the pages' one always, the GPU back end
   moving it on the grid: pad_in_options) */
static int pad_anim(void) {
    static int on = -1;
    if (on < 0)
        on = !(getenv("IW_PAD_ANIM") && atoi(getenv("IW_PAD_ANIM")) == 0);
    return on;
}
/* the Options' main task on its grid (0x2d3280, opening 0x2d3290) or the Controller page (0x2d2e80, going back
   0x2d2d20): where the GPU back end moves the Vita picture with the game's own slide (gs_gles.c pad_shift) */
int pad_in_options(void) {
#ifndef PLATFORM_VITA
    if (getenv("IW_PAD_LOG")) {   /* (the Options' tasks' functions, logged as they change) */
        static uint32_t last[8];
        uint32_t cur[8] = {0}, n, v;
        int k = 0;
        memcpy(&n, g_ram + 0x4acd58u, 4);
        for (int i = 0; i < 64 && n && (n & 0x1FFFFFFu) != 0x4acd70u; i++) {
            memcpy(&v, g_ram + ((n + 0x1cu) & 0x1FFFFFFu), 4);
            if (v >= 0x2d0000u && v < 0x2d8000u && k < 8)
                cur[k++] = v;
            memcpy(&n, g_ram + ((n + 0x28u) & 0x1FFFFFFu), 4);
        }
        if (memcmp(cur, last, sizeof cur)) {
            extern volatile uint32_t g_task_steps;
            rt_log("padpic: step %u: options tasks %x %x %x %x %x %x", g_task_steps, cur[0], cur[1], cur[2], cur[3], cur[4], cur[5]);
            memcpy(last, cur, sizeof cur);
        }
    }
#endif
    if (!pad_anim())
        return 0;
    uint32_t n, v;
    memcpy(&n, g_ram + 0x4acd58u, 4);
    for (int k = 0; k < 256 && n && (n & 0x1FFFFFFu) != 0x4acd70u; k++) {
        memcpy(&v, g_ram + ((n + 0x1cu) & 0x1FFFFFFu), 4);
        if (v == 0x2d3280u || v == 0x2d3290u || v == 0x2d2e80u || v == 0x2d2d20u)
            return 1;
        memcpy(&n, g_ram + ((n + 0x28u) & 0x1FFFFFFu), 4);
    }
    return 0;
}
/* the Vita picture as uploaded (the pages' version) */
int pad_pic_hash(uint64_t h) {
    for (unsigned i = 0; h && k_paint8[i].len; i++)
        if (k_paint8[i].variant == 0 && k_paint8[i].new_hash == h)
            return 1;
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
    /* (the last eight pictures changed, again: menus upload their help lines every picture, ~60 times a second, and
       the Options' panel and the Controller page upload their help line, title, header and buttons by turns: one
       remembered was made anew each time. Each kept in a copy of its own: the makers' buffers are shared.) */
    static struct { uint64_t in, out; uint32_t len, cap; uint8_t *buf; } kept[8];
    static unsigned next;
    const int pad = is_pad8(h);   /* (the Vita picture: its version may change) */
    if (!pad)
        for (int k = 0; k < 8; k++)
            if (kept[k].buf && kept[k].in == h && kept[k].len == len) {
                *new_hash = kept[k].out;
                return kept[k].buf;
            }
    const uint8_t *res = upload_replacement_make(h, src, len, new_hash);
    if (res && !pad) {
        unsigned k = next++ & 7;
        if (kept[k].cap < len) {
            free(kept[k].buf);
            kept[k].buf = malloc(len);
            kept[k].cap = kept[k].buf ? len : 0;
        }
        if (kept[k].buf) {
            memcpy(kept[k].buf, res, len);
            kept[k].in = h;
            kept[k].len = len;
            kept[k].out = *new_hash;
            return kept[k].buf;
        }
        kept[k].len = 0;
    }
    return res;
}

extern uint64_t Gs_BytesHash(const uint8_t *p, uint32_t n);
static const uint8_t *upload_replacement_make(uint64_t h, const uint8_t *src, uint32_t len, uint64_t *new_hash) {
    int pv = -1;
    for (unsigned i = 0; k_paint8[i].len; i++) {
        const Paint8 *r = &k_paint8[i];
        if (r->hash != h || r->len != len || (uint32_t)r->w * r->h != len)
            continue;
        if (pv < 0)
            pv = pad_anim() ? 0 : pad_variant();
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
    {   /* the edits: controls.py's (k_edit), then vitasettings.py's (k_edit_vs, build 239: "Screen" as "Vita Settings"),
           each one whose picture this is applied in turn to the one copy; the hash given is the last one's (made over
           the whole result) */
        static uint8_t *ebuf;
        static uint32_t ecap;
        const Edit *last = NULL;
        for (unsigned t = 0; t < 2; t++)
            for (unsigned i = 0; (t ? k_edit_vs : k_edit)[i].len; i++) {
                const Edit *e = &(t ? k_edit_vs : k_edit)[i];
                if (e->hash != h || e->len != len || (e->bits != 8 && e->bits != 4) || (uint32_t)e->w * e->h * e->bits / 8u != len ||
                    e->px0 + e->pw > e->w || e->py0 + e->ph > e->h || e->sy1 > e->h || e->shift >= e->w)
                    continue;
                if (!last) {
                    if (ecap < len) {
                        free(ebuf);
                        ebuf = malloc(len);
                        ecap = ebuf ? len : 0;
                    }
                    if (!ebuf)
                        return NULL;
                    memcpy(ebuf, src, len);
                }
                edit_apply(e, ebuf);
                last = e;
            }
        if (last) {
            *new_hash = last->new_hash;
#ifndef PLATFORM_VITA
            if (getenv("IW_REPLACE_CHECK")) {
                rt_log("pictures: %016llx changed: %s", (unsigned long long)h, Gs_BytesHash(ebuf, len) == last->new_hash ? "as made" : "DIFFERENT from the tools'");
            }
#endif
            return ebuf;
        }
    }
    for (unsigned t = 0; t < 2; t++)
    for (unsigned i = 0; (t ? k_rep_ctl : k_rep)[i].len; i++) {
        const Rep *r = &(t ? k_rep_ctl : k_rep)[i];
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
            if (k->shift == REP_ERASE) {   /* (rows y0..y1, columns x0..x1 cleared) */
                for (int y = k->y0; y < k->y1 && y < r->h; y++)
                    for (int x = k->x0; x < k->x1 && x < w; x++)
                        px_set(buf, (uint32_t)y * (uint32_t)w + (uint32_t)x, r->bg);
                continue;
            }
            if (k->shift == REP_COPY) {    /* (rows y0..y1, columns x0..x1 copied to the next cut's y0, x0) */
                if (c + 1 >= r->ncuts || r->cuts[c + 1].shift != REP_COPY_TO)
                    return NULL;
                const RepCut *d = &r->cuts[++c];
                for (int y = k->y0; y < k->y1; y++)
                    for (int x = k->x0; x < k->x1; x++) {
                        int ty = d->y0 + y - k->y0, tx = d->x0 + x - k->x0;
                        if (y < r->h && x < w && ty < r->h && tx < w)
                            px_set(buf, (uint32_t)ty * (uint32_t)w + (uint32_t)tx,
                                   px_get(buf, (uint32_t)y * (uint32_t)w + (uint32_t)x));
                    }
                continue;
            }
            if (k->x0 < 0) {               /* (rows y0..y1 moved down shift rows, those they leave cleared) */
                for (int y = k->y1 - 1; y >= k->y0; y--)
                    if (y + k->shift < r->h)
                        for (int x = 0; x < w; x++)
                            px_set(buf, (uint32_t)(y + k->shift) * (uint32_t)w + (uint32_t)x,
                                   px_get(buf, (uint32_t)y * (uint32_t)w + (uint32_t)x));
                for (int y = k->y0; y < k->y0 + k->shift && y < r->h; y++)
                    for (int x = 0; x < w; x++)
                        px_set(buf, (uint32_t)y * (uint32_t)w + (uint32_t)x, r->bg);
                continue;
            }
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
            uint64_t got = Gs_BytesHash(buf, len);
            rt_log("pictures: %016llx changed: %s", (unsigned long long)h, got == r->new_hash ? "as made" : "DIFFERENT from the tool's");
        }
#endif
        return buf;
    }
    return NULL;
}

/* ---- The Controller page's label lines to the PS Vita's buttons. The page's layout (loaded with it: records of 0x60
   bytes, two copies) places each line as a picture from its label to a button of the DualShock 2 the page was drawn
   for: anchored at its right end (the label), x from cx - w to cx, y from cy to cy + h (+0 cx, cy; +0x10 the half
   rectangle -w, 0, 0, h; +0x20 its texels u0, v0, u1, v1). The Vita's buttons are elsewhere (vitapad.py's picture: the
   △ line stopped short, the ✕ and □ lines ended on nothing, the shoulders' below their lines), so each line is
   stretched from its label to the Vita's button (its picture runs from one corner to the other); the ✕ line, whose
   button is above its label, takes the □ line's picture (along the bottom, then up to the left). Done on the game's
   thread before the page's task each step (tasks.c), to both copies, found next to the page's Vita record (centre
   340, 253, 232 x 160). Layout units: the picture's units u, v at x = 224 + u / 1.61, y = 173 + v / 1.21. ---- */
typedef struct { float cx, cy, w, h, uv[4]; float ncy, nw, nh, nuv[4]; } LinePatch;
static const LinePatch k_lines[] = {
    {312, 118, 40, 72, {0, 64, 40, 136},     118,   42,   92,   {0, 64, 40, 136}},     /* L2: to the left shoulder */
    {312, 154, 40, 48, {40, 64, 80, 112},    154,   32,   52.9f, {40, 64, 80, 112}},   /* L1 */
    {478, 119, 80, 72, {224, 72, 304, 144},  119,   82,   87.7f, {224, 72, 304, 144}}, /* R2: to the right shoulder */
    {482, 155, 80, 48, {80, 104, 160, 152},  155,   76,   53.3f, {80, 104, 160, 152}}, /* R1 */
    {479, 201, 80, 40, {240, 0, 320, 40},    201,   66,   31,   {240, 0, 320, 40}},    /* △: its upper right */
    {477, 236, 56, 16, {0, 48, 56, 64},      236,   51,   16,   {0, 48, 56, 64}},      /* ○: its right */
    {476, 268, 72, 16, {56, 48, 128, 64},    261.5f, 64,  14.5f, {140, 80, 224, 104}}, /* ✕: up to its lower right (the
                                                                                     □ line's lower part: whole, squeezed
                                                                                     to 14.5 high, it was too thin) */
    {482, 255, 96, 56, {128, 48, 224, 104},  252.5f, 87,  58.5f, {128, 48, 224, 104}},   /* □: under ✕, up to it */
};
static inline float rf(const uint8_t *m, uint32_t a) { float f; memcpy(&f, m + a, 4); return f; }
static inline void wf(uint8_t *m, uint32_t a, float f) { memcpy(m + a, &f, 4); }
static int vita_rec(const uint8_t *m, uint32_t a) {
    static const float sig[12] = {340, 253, 0, 1, -116, -80, 116, 80, 0, 0, 232, 160};
    for (int k = 0; k < 12; k++)
        if (k != 2 && rf(m, a + 4u * k) != sig[k])
            return 0;
    return 1;
}
/* one element of the page's lines at a, as the game made it or as made from records already patched (the page entered
   again): its line's index, or -1 */
static int line_el(const uint8_t *m, uint32_t a) {
    if (rf(m, a + 0x20) != 1.0f || rf(m, a + 0x24) != 1.0f)   /* (its scale: 1, 1) */
        return -1;
    for (unsigned k = 0; k < sizeof k_lines / sizeof k_lines[0]; k++) {
        const LinePatch *p = &k_lines[k];
        if (rf(m, a - 0x60u) != p->cx)
            continue;
        int orig = rf(m, a) == p->uv[0] && rf(m, a + 4) == p->uv[1] && rf(m, a + 8) == p->uv[2] && rf(m, a + 12) == p->uv[3] &&
                   rf(m, a - 0x5cu) == p->cy;
        int done = rf(m, a) == p->nuv[0] && rf(m, a + 4) == p->nuv[1] && rf(m, a + 8) == p->nuv[2] && rf(m, a + 12) == p->nuv[3] &&
                   rf(m, a - 0x5cu) == p->ncy;
        if (orig || done)
            return (int)k;
    }
    return -1;
}
#define CL_LO 0x100000u
#define CL_CHUNK 0x100000u   /* (searched per step: 1 MB, 64 K places; the whole RAM in 31 steps) */
void ctrl_lines_patch(uint8_t *m) {
    static uint32_t recs[4];
    static int nrec, off = -1;
    if (off < 0) {
        off = getenv("IW_CTRL_LINES") && atoi(getenv("IW_CTRL_LINES")) == 0;
        rt_log("pictures: the Controller page's label lines %s", off ? "as the game has them (IW_CTRL_LINES=0)" : "to the PS Vita's buttons");
    }
    if (off)
        return;
    /* The page's records and elements are found by searching the RAM a part per step (build 177 searched all of it, a
       few ms on the Vita, in every step something was missing: entering the page a second time, every step - the
       slowdown), from where they were last found (the page entered again: most often the same place, found at once),
       until one whole pass is done; then only checked, and searched again when one no longer holds. */
    extern volatile uint32_t g_task_steps;
    static uint32_t rpos, rleft, epos, eleft, rhint = CL_LO, ehint = CL_LO + 0x60u;
    uint32_t now = g_task_steps;
    {   /* the Vita records */
        int n = 0, lost = 0;
        for (int i = 0; i < nrec; i++)
            if (vita_rec(m, recs[i]))
                recs[n++] = recs[i];
            else
                lost = 1;
        nrec = n;
        if ((lost || !nrec) && !rleft) {
            rpos = rhint;
            rleft = IW_RAM_SIZE - CL_LO;
        }
        if (rleft) {
            uint32_t todo = rleft < CL_CHUNK ? rleft : CL_CHUNK;
            rleft -= todo;
            for (; todo; todo -= 16, rpos += 16) {
                if (rpos + 0x30u >= IW_RAM_SIZE)
                    rpos = CL_LO;
                if (rf(m, rpos) != 340.0f || !vita_rec(m, rpos))
                    continue;
                int have = 0;
                for (int i = 0; i < nrec; i++)
                    have |= recs[i] == rpos;
                if (!have && nrec < 4) {
                    recs[nrec++] = rpos;
                    rhint = rpos & ~0xfffffu;
                    rt_log("pictures: the Controller page's Vita record found at %x (step %u)", rpos, now);
                }
            }
        }
    }
    /* the page's elements as drawn (made from the records when the page loads: from their texels' rectangle, the
       anchor at -0x60 and the half rectangle -w, 0, 0, h at -0xa0; the size drawn is that one's): patched after each run
       of the page's task */
    static uint32_t els[2 * (sizeof k_lines / sizeof k_lines[0])];
    static uint8_t elk[2 * (sizeof k_lines / sizeof k_lines[0])];
    static int nel;
    {
        int n = 0, lost = 0;
        for (int i = 0; i < nel; i++)
            if (line_el(m, els[i]) == elk[i]) {
                els[n] = els[i];
                elk[n++] = elk[i];
            } else
                lost = 1;
        nel = n;
        static uint32_t ewait;
        if ((lost || !nel) && !eleft && now - ewait < 0x80000000u) {
            epos = ehint;
            eleft = IW_RAM_SIZE - CL_LO;
        }
        if (eleft) {
            uint32_t todo = eleft < CL_CHUNK ? eleft : CL_CHUNK;
            eleft -= todo;
            for (; todo; todo -= 16, epos += 16) {
                if (epos + 0x30u >= IW_RAM_SIZE)
                    epos = CL_LO + 0x60u;
                int k = line_el(m, epos);
                if (k < 0)
                    continue;
                int have = 0;
                for (int i = 0; i < nel; i++)
                    have |= els[i] == epos;
                if (!have && nel < (int)(sizeof els / sizeof els[0])) {
                    els[nel] = epos;
                    elk[nel++] = (uint8_t)k;
                    ehint = (epos & ~0xfffffu) + 0x60u;
                }
            }
            if (!eleft) {
                rt_log("pictures: the Controller page's lines: %d found (step %u)", nel, now);
                if (!nel)
                    ewait = now + 60u;   /* (none: searched again in 1 s) */
            }
        }
    }
    for (int i = 0; i < nel; i++) {
        const LinePatch *p = &k_lines[elk[i]];
        uint32_t a = els[i];
        if (rf(m, a - 0xa0u) != -p->w && rf(m, a - 0xa0u) != -p->nw)   /* (its half rectangle: not the one expected) */
            continue;
        wf(m, a - 0x5cu, p->ncy);
        for (int j = 0; j < 4; j++)
            wf(m, a + 4u * j, p->nuv[j]);
        wf(m, a - 0xa0u, -p->nw);
        wf(m, a - 0x94u, p->nh);
    }
    for (int i = 0; i < nrec; i++) {
        uint32_t lo = recs[i] > 0x1800u ? recs[i] - 0x1800u : 0, hi = recs[i] + 0x1800u;
        for (uint32_t a = lo; a < hi && a + 0x30u < IW_RAM_SIZE; a += 16)
            for (unsigned k = 0; k < sizeof k_lines / sizeof k_lines[0]; k++) {
                const LinePatch *p = &k_lines[k];
                if (rf(m, a) != p->cx || rf(m, a + 4) != p->cy || rf(m, a + 0x10) != -p->w || rf(m, a + 0x1c) != p->h ||
                    rf(m, a + 0x14) != 0.0f || rf(m, a + 0x18) != 0.0f || rf(m, a + 0x20) != p->uv[0] || rf(m, a + 0x24) != p->uv[1] ||
                    rf(m, a + 0x28) != p->uv[2] || rf(m, a + 0x2c) != p->uv[3])
                    continue;
                wf(m, a + 4, p->ncy);
                wf(m, a + 0x10, -p->nw);
                wf(m, a + 0x1c, p->nh);
                for (int j = 0; j < 4; j++)
                    wf(m, a + 0x20 + 4u * j, p->nuv[j]);
                break;
            }
    }
}
