/* (build 237) the side border of the menus in 4:3 (menus=border), as the Tenkaichi 3 ports have it: two pictures, the
 * border along the picture (trim.png) and the plain panel (fill.png), on the left as they are and mirrored on the right.
 * The trim is drawn as high as the picture and at its own width-to-height proportion, the panel stretched over the rest,
 * so a side of any width keeps the border's shape. The program carries z3xox's gold set from the PC Tenkaichi3Decomp
 * (assets/bars, 34 x 720 and 126 x 720, AGPL-3.0, credited in the README; written into bars_png.h by
 * tools/bars_png.py: nothing ships beside it).
 *
 * The player's own: a trim.png and / or a fill.png in ux0:data/iw/bars/ (or in ux0:data/iw/ itself); either one alone
 * replaces only its piece. Any size. Read once, when the border is first drawn (the log names what was used).
 *
 * Both are made here for the screen's size: decoded (stb_image), laid over black by their alpha (the sides are drawn
 * opaque), and resampled on the CPU to the exact pixels they cover (an area average when smaller, linear when larger),
 * so the GPU draws them texel for texel, sharp. The render thread calls this the first time it draws the border, and
 * again only if the screen's size changes. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"

#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STBI_NO_THREAD_LOCALS
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#include "third_party/stb_image.h"
#include "bars_png.h"

typedef struct {
    uint8_t *px;   /* RGBA, rows from the top, opaque */
    int w, h;
    char from[160];
} BarPic;

static uint8_t *file_read(const char *p, int *n) {
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    uint8_t *b = NULL;
    if (fseek(f, 0, SEEK_END) == 0) {
        long len = ftell(f);
        if (len > 0 && len <= (16L << 20) && fseek(f, 0, SEEK_SET) == 0 && (b = (uint8_t *)malloc((size_t)len))) {
            if (fread(b, 1, (size_t)len, f) != (size_t)len) {
                free(b);
                b = NULL;
            } else {
                *n = (int)len;
            }
        }
    }
    fclose(f);
    return b;
}

/* the player's picture if there is one that decodes, else the built-in one */
static int pic_load(BarPic *p, const char *name, const unsigned char *def, int defn) {
    char path[2][192];
    snprintf(path[0], sizeof path[0], "%s/bars/%s", plat_data_dir(), name);
    snprintf(path[1], sizeof path[1], "%s/%s", plat_data_dir(), name);
    int c;
    for (int k = 0; k < 2; k++) {
        int n = 0;
        uint8_t *b = file_read(path[k], &n);
        if (!b) continue;
        p->px = stbi_load_from_memory(b, n, &p->w, &p->h, &c, 4);
        free(b);
        if (p->px && p->w > 0 && p->h > 0 && p->w <= 8192 && p->h <= 8192) {
            snprintf(p->from, sizeof p->from, "yours, %s", path[k]);
            return 1;
        }
        rt_log("menus in 4:3: %s could not be read as a PNG (%s): the built-in one instead", path[k],
               stbi_failure_reason() ? stbi_failure_reason() : "too large");
        if (p->px) stbi_image_free(p->px);
        p->px = NULL;
    }
    p->px = stbi_load_from_memory(def, defn, &p->w, &p->h, &c, 4);
    snprintf(p->from, sizeof p->from, "the built-in gold, z3xox's");
    return p->px != NULL;
}

/* one line of n values at stride s, src_n long, into dst_n: an area average when smaller, linear when larger */
static void resample_line(const float *src, int src_n, int ss, float *dst, int dst_n, int ds) {
    float scale = (float)src_n / (float)dst_n;
    for (int i = 0; i < dst_n; i++) {
        float acc[4] = {0, 0, 0, 0};
        if (scale > 1.0f) {
            float a = (float)i * scale, b = a + scale, wsum = 0.0f;
            for (int j = (int)a; j < src_n && (float)j < b; j++) {
                float lo = (float)j > a ? (float)j : a, hi = (float)(j + 1) < b ? (float)(j + 1) : b, w = hi - lo;
                if (w <= 0.0f) continue;
                for (int c = 0; c < 4; c++) acc[c] += w * src[j * ss + c];
                wsum += w;
            }
            for (int c = 0; c < 4; c++) dst[i * ds + c] = wsum > 0.0f ? acc[c] / wsum : 0.0f;
        } else {
            float x = ((float)i + 0.5f) * scale - 0.5f;
            if (x < 0.0f) x = 0.0f;
            int j = (int)x;
            if (j > src_n - 1) j = src_n - 1;
            int k = j + 1 < src_n ? j + 1 : j;
            float f = x - (float)j;
            for (int c = 0; c < 4; c++) dst[i * ds + c] = src[j * ss + c] * (1.0f - f) + src[k * ss + c] * f;
        }
    }
}

/* the picture's columns x0..x0+cw (of its own width) resized to w x h, over black by its alpha; NULL: no memory */
static uint8_t *pic_make(const BarPic *p, int x0, int cw, int w, int h) {
    float *src = (float *)malloc((size_t)cw * p->h * 4 * sizeof(float));
    float *mid = (float *)malloc((size_t)w * p->h * 4 * sizeof(float));
    float *out = (float *)malloc((size_t)w * h * 4 * sizeof(float));
    uint8_t *px = (uint8_t *)malloc((size_t)w * h * 4);
    if (!src || !mid || !out || !px) {
        free(src); free(mid); free(out); free(px);
        return NULL;
    }
    for (int y = 0; y < p->h; y++)
        for (int x = 0; x < cw; x++) {
            const uint8_t *s = p->px + ((size_t)y * p->w + x0 + x) * 4;
            float a = s[3] / 255.0f, *d = src + ((size_t)y * cw + x) * 4;
            d[0] = s[0] * a; d[1] = s[1] * a; d[2] = s[2] * a; d[3] = 255.0f;
        }
    for (int y = 0; y < p->h; y++)   /* across */
        resample_line(src + (size_t)y * cw * 4, cw, 4, mid + (size_t)y * w * 4, w, 4);
    for (int x = 0; x < w; x++)      /* down */
        resample_line(mid + (size_t)x * 4, p->h, w * 4, out + (size_t)x * 4, h, w * 4);
    for (size_t i = 0; i < (size_t)w * h * 4; i++) {
        float v = out[i] + 0.5f;
        px[i] = v <= 0.0f ? 0 : v >= 255.0f ? 255 : (uint8_t)v;
    }
    free(src); free(mid); free(out);
    return px;
}

static BarPic s_trim, s_fill;
static int s_loaded;   /* 0 not yet, 1 both, -1 not available */

/* For a screen scr_h pixels high whose sides are side_w pixels wide: the trim (*tw x scr_h, its width in proportion,
   at most side_w: then its inner part) and the panel (*fw = side_w - *tw, x scr_h; NULL when 0), RGBA, rows from the
   top, opaque; the caller frees both. 0: no border (black instead). */
int bars_make(int scr_h, int side_w, uint8_t **trim, int *tw, uint8_t **fill, int *fw) {
    *trim = *fill = NULL;
    *tw = *fw = 0;
    if (scr_h <= 0 || side_w <= 0) return 0;
    if (!s_loaded) {
        int a = pic_load(&s_trim, "trim.png", k_bars_trim_png, (int)sizeof k_bars_trim_png);
        int b = pic_load(&s_fill, "fill.png", k_bars_fill_png, (int)sizeof k_bars_fill_png);
        s_loaded = a && b ? 1 : -1;
        if (s_loaded > 0)
            rt_log("menus in 4:3: the border: trim.png %d x %d (%s), fill.png %d x %d (%s)", s_trim.w, s_trim.h,
                   s_trim.from, s_fill.w, s_fill.h, s_fill.from);
        else
            rt_log("menus in 4:3: the border's pictures did not decode (black bars instead)");
    }
    if (s_loaded < 0) return 0;
    int w = (int)((float)scr_h * (float)s_trim.w / (float)s_trim.h + 0.5f), x0 = 0, cw = s_trim.w;
    if (w < 1) w = 1;
    if (w > side_w) {   /* a side narrower than the border: the border's inner part (its right on the left side) */
        cw = (int)((float)s_trim.w * (float)side_w / (float)w + 0.5f);
        if (cw < 1) cw = 1;
        x0 = s_trim.w - cw;
        w = side_w;
    }
    *trim = pic_make(&s_trim, x0, cw, w, scr_h);
    if (!*trim) return 0;
    *tw = w;
    if (side_w > w) {
        *fill = pic_make(&s_fill, 0, s_fill.w, side_w - w, scr_h);
        if (!*fill) {
            free(*trim);
            *trim = NULL;
            return 0;
        }
        *fw = side_w - w;
    }
    rt_log("menus in 4:3: the border made for a screen %d high: the trim %d x %d, the panel %d x %d", scr_h, *tw, scr_h,
           *fw, scr_h);
    return 1;
}

/* (build 243) a PNG of the program's own decoded to RGBA (the Vita Settings page's words, ux.c); free() it */
uint8_t *ux_png_decode(const unsigned char *png, int n, int *w, int *h) {
    int c;
    return stbi_load_from_memory(png, n, w, h, &c, 4);
}
