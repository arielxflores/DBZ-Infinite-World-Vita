/*
 * Textures of the game's changed as they are decoded (gs_gles.c texture_slot, the RGBA the GPU gets): the fights'
 * stick-turning prompt (the HUD's grey analog stick on a yellow star, bottom corners, LeverSpriteDraw_ 0x25c9a0) shows
 * a Square button instead while Square mashing is on (qte.c). The button is drawn here (ours, in the style of the
 * game's quick-time buttons: seen at an angle, the pink square lying on its top); the game's star stays around it.
 * The stick's 8 frames (its turn) become the button pushed down and coming up: a mashing. Known by the decoded
 * texture's size and the hash of its stick cells' alpha (FNV-1a; host IW_TEX_PATCH_LOG=1 logs it for every texture of
 * that size). A change of the setting has the texture decoded again (gs_gles.c Slot.patched). IW_NO_TEX_PATCH=1: as
 * the game has it.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"

int qte_square_shown(void);   /* qte.c: the first player's setting (prompts follow the player with a pad) */

typedef struct {
    uint32_t w, h;
    uint16_t hx1, hy1;             /* the part hashed, from 0,0 (the stick's cells: beside and below them, other
                                      pictures and whatever GS memory holds, not the same from one fight to the next) */
    uint64_t hash;                 /* its decoded pixels' alpha, hashed (the colours could differ with the palette) */
    uint16_t cw, ch, cols, cells;  /* the stick's animation: cells of cw x ch, cols a row, from 0,0 */
} TexPatch;
/* the HUD picture (256 x 256, 8-bit, the fight's): the stick turning in 8 cells of 60 x 48, 4 a row, then the star,
   the "V" (build 149/150 hashed whole rows: their last 16 columns are another picture's, and a fight of the
   player's own kept its stick: when tired, getting up) */
static const TexPatch k_tex_patch[] = {
    {256, 256, 240, 96, 0x980268986ce26a1dull, 60, 48, 4, 8},
    {0, 0, 0, 0, 0, 0, 0, 0, 0}};

static inline uint32_t mix(uint32_t a, uint32_t b, float t) {   /* RGBA (GS alpha, 0x80 opaque) a..b by t */
    uint32_t o = 0;
    for (int s = 0; s < 32; s += 8) {
        float x = (float)((a >> s) & 255) * (1.0f - t) + (float)((b >> s) & 255) * t;
        o |= (uint32_t)(x + 0.5f) << s;
    }
    return o;
}
static inline uint32_t rgba(int r, int g, int b, int a) { return (uint32_t)r | (uint32_t)g << 8 | (uint32_t)b << 16 | (uint32_t)a << 24; }

/* the HUD's texels on the screen: 1.4 times as wide as tall (the PS2's 512 x 448 shown 4:3, then the HUD spread to
   16:9): the button drawn that much narrower, round on the screen */
#define ASPECT 1.4f
/* The Square button as the game draws its quick-time buttons (the Dragon Rush / ultimate prompts: a round button seen
   at an angle from above, its top an ellipse with the symbol lying on it, the side a dark band below), ours, drawn in
   screen units (x * ASPECT) and 4 x 4 samples a texel. press 0: up; 1: pushed down (the side all but gone, the top
   lower and a little darker). The yellow star (another sprite) stays behind it. */
static void paint_button(uint32_t *px, uint32_t tw, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h, float press) {
    for (uint32_t y = 0; y < h; y++)   /* (the stick gone) */
        memset(&px[(y0 + y) * tw + x0], 0, w * 4);
    const float W = (float)w * ASPECT, cx = W * 0.5f;
    const float Rx = W * 0.42f - 1.5f * press, Ry = Rx * 0.34f;   /* the top's ellipse: wide and flat, seen low */
    const float yb = (float)h * 0.62f;                    /* the bottom ellipse's centre (the housing: fixed) */
    const float H = 9.0f - 6.5f * press;                  /* the side's height */
    const float yt = yb - H;                              /* the top's centre */
    const float ol = 1.2f;                                /* the outline */
    const float su = 0.55f, sv = 0.60f;                   /* the square: half size across and deep (of the radii) */
    const float tu = 0.20f, tv = 0.34f;                   /* its lines: the deep ones look thicker */
    const float skew = 0.10f;                             /* leaning, as the game's symbols do (seen from the left) */
    const float shade = 1.0f - 0.22f * press;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            float ar = 0, ag = 0, ab = 0, cov = 0;
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++) {
                    float X = ((float)x + (sx + 0.5f) * 0.25f) * ASPECT - cx, Y = (float)y + (sy + 0.5f) * 0.25f;
                    float u = X / Rx, vt = (Y - yt) / Ry, vb = (Y - yb) / Ry;
                    float et = u * u + vt * vt, eb = u * u + vb * vb;
                    int in_top = et <= 1.0f, in_body = in_top || eb <= 1.0f || (fabsf(u) <= 1.0f && Y >= yt && Y <= yb);
                    float uo = X / (Rx + ol), vto = (Y - yt) / (Ry + ol), vbo = (Y - yb) / (Ry + ol);
                    int in_out = uo * uo + vto * vto <= 1.0f || uo * uo + vbo * vbo <= 1.0f || (fabsf(uo) <= 1.0f && Y >= yt && Y <= yb);
                    if (!in_out) continue;
                    float r, g, b;
                    /* metal: light along the middle, dark towards the sides */
                    float metal = cosf(u * 1.35f);
                    if (!in_body) {
                        r = g = b = 12;
                    } else if (in_top) {
                        float l = 0.38f + 0.55f * metal - 0.12f * vt;
                        r = g = 40 + 120 * l; b = r + 8;
                        if (et > 0.84f) { r *= 0.55f; g *= 0.55f; b *= 0.55f; }   /* its rim */
                        /* the square, raised: pink, its inner edge on the far and left sides in shadow */
                        float us = u + skew * vt;
                        float au = fabsf(us), av = fabsf(vt);
                        int ring = au <= su + tu * 0.5f && av <= sv + tv * 0.5f && (au >= su - tu * 0.5f || av >= sv - tv * 0.5f);
                        int inner = au < su - tu * 0.5f && av < sv - tv * 0.5f;
                        if (ring) {
                            float hl = (vt < -(sv - tv * 0.5f) || us < -(su - tu * 0.5f)) ? 24.0f : 0.0f;
                            r = 206 + hl; g = 108 + hl; b = 204 + hl;
                        } else if (inner && (vt < -(sv - tv * 0.5f) + 0.22f || us < -(su - tu * 0.5f) + 0.12f)) {
                            r = 20; g = 16; b = 22;
                        }
                    } else {
                        float l = 0.15f + 0.45f * metal;
                        r = g = 26 + 90 * l; b = r + 6;
                    }
                    ar += r * shade; ag += g * shade; ab += b * shade; cov += 1;
                }
            if (cov == 0) continue;
            uint32_t c = rgba((int)(ar / cov), (int)(ag / cov), (int)(ab / cov), 0x80);
            uint32_t *p = &px[(y0 + y) * tw + x0 + x];
            *p = cov >= 16 ? c : mix(*p, c, cov / 16.0f);
        }
}

/* the turning's 8 frames as presses (the game runs through them as fast as it turned the stick): up, up, going down,
   down, down, coming up, up, up */
static const float k_press[8] = {0.0f, 0.0f, 0.5f, 1.0f, 1.0f, 0.5f, 0.0f, 0.0f};

/* (gs_gles.c, once per texture lookup) the setting's state: a change has the patched textures decoded again */
int tex_patch_gen(void) { return qte_square_shown(); }

/* the decoded texture: changed in place when it is one of those (1: one of those, changed or not) */
int tex_patch_decoded(uint32_t *px, uint32_t tw, uint32_t th) {
    static int off = -1;
    if (off < 0) off = getenv("IW_NO_TEX_PATCH") != NULL;
    if (off) return 0;
    /* (build 208: every texture of the patch's size decoded hashed the patch's whole box, 240 x 96 alphas, 5% of the GS
       thread's instructions in the ARM model of a fight, most of them for the characters' 256 x 256 textures; once the
       patch's texture has been met, a sparse hash of the box learned from it (every other alpha of every other row) turns
       the others away first; before, the sparse hashes of the last 64 boxes that were not it) */
    static uint32_t learned_sig[8];
    static uint8_t learned[8];
    /* (build 212: once learned, 32 of the box's alphas compared first, spread over it: the characters' 256 x 256 textures,
       ~11 decoded a fight picture, each had the sparse hash's 5760 alphas read to be turned away, ~5% of the GS
       thread's instructions in the ARM model) */
    static uint8_t learned_a[8][32];
    for (unsigned i = 0; k_tex_patch[i].w; i++) {
        const TexPatch *t = &k_tex_patch[i];
        if (t->w != tw || t->h != th)
            continue;
        if (i < 8 && learned[i]) {
            int same = 1;
            for (uint32_t k = 0; k < 32 && same; k++) {
                uint32_t y = (k * 7u) % t->hy1, x = (k * 37u + 3u) % t->hx1;
                same = (uint8_t)(px[y * tw + x] >> 24) == learned_a[i][k];
            }
            if (!same)
                continue;
        }
        uint32_t sig = 2166136261u;
        for (uint32_t y = 0; y < t->hy1; y += 2)
            for (uint32_t x = 0; x < t->hx1; x += 2) sig = (sig ^ (px[y * tw + x] >> 24)) * 16777619u;
        if (i < 8 && learned[i] && sig != learned_sig[i])
            continue;
        /* (before it has been met: the sparse hashes of boxes that were not it, the last 64, turned away too) */
        static uint32_t miss_sig[64];
        static uint8_t miss_n;
        int seen = 0;
        for (unsigned k = 0; k < 64 && !seen; k++)
            seen = miss_sig[k] == sig && sig != 0;
        if (seen)
            continue;
        uint64_t hh = 1469598103934665603ull;
        for (uint32_t y = 0; y < t->hy1; y++)
            for (uint32_t x = 0; x < t->hx1; x++) hh = (hh ^ (px[y * tw + x] >> 24)) * 1099511628211ull;
#ifndef PLATFORM_VITA
        if (getenv("IW_TEX_PATCH_LOG")) rt_log("tex patch: %ux%u %ux%u hash %016llx", tw, th, t->hx1, t->hy1, (unsigned long long)hh);
#endif
        if (hh != t->hash) {
            miss_sig[miss_n++ & 63] = sig;
            continue;
        }
        if (i < 8 && !learned[i]) {
            learned_sig[i] = sig;
            for (uint32_t k = 0; k < 32; k++) {
                uint32_t y = (k * 7u) % t->hy1, x = (k * 37u + 3u) % t->hx1;
                learned_a[i][k] = (uint8_t)(px[y * tw + x] >> 24);
            }
            learned[i] = 1;
        }
        if (qte_square_shown()) {   /* (the cells in turn up and pressed: the turning's frames a mashing) */
            /* (build 207: painted once, kept: each cell is cleared first, so the painting is the same every time; the
               HUD's picture is decoded again for every fight picture it is uploaded in, and the painting was 2% of the
               GS thread's work in the ARM model of a fight) */
            static uint32_t *cells;
            uint32_t cw = (uint32_t)t->cols * t->cw, chh = (uint32_t)((t->cells + t->cols - 1) / t->cols) * t->ch;
            if (!cells && (cells = calloc((size_t)tw * chh, 4)) != NULL)
                for (uint32_t k = 0; k < t->cells; k++)
                    paint_button(cells, tw, (k % t->cols) * t->cw, (k / t->cols) * t->ch, t->cw, t->ch, k_press[k & 7]);
            if (cells)
                for (uint32_t y = 0; y < chh && y < th; y++)
                    memcpy(&px[y * tw], &cells[y * tw], cw * 4);
        }
        return 1;
    }
    return 0;
}
