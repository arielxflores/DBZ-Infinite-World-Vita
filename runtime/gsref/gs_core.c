/*
 * Graphics Synthesizer, reference implementation in software.
 *
 * The game's drawing code runs unchanged and produces what it produced on the PS2: one DMA chain per frame on the
 * VIF1 channel, carrying GIF packets (register writes, primitives, texture uploads) for the GS and data for the
 * VU1 vertex programs. This file interprets the chain and draws the GS part into an ordinary RGBA image:
 *     DMA chain  ->  VIF1 commands  ->  GIF packets  ->  GS registers and vertices  ->  rasteriser.
 * It is the readable, dependency-free reference: screenshots for tests, and the specification by example for the
 * GPU renderer, which will take over from the "GS registers and vertices" stage.
 *
 * Not here yet: the VU1 vertex programs (3D models: their data is skipped), reading the frame buffer back as a
 * texture, mip-mapping, fog, dithering, bilinear filtering.
 * GS memory is emulated with its real layout (4 MB, pages / blocks / columns per pixel format): the game uploads
 * 4-bit and 8-bit textures as 32-bit images whose bytes are already arranged for the indexed formats, and it
 * draws into memory that it later uses as a texture, so uploads, textures, palettes and frame buffers must all
 * address the same memory the same way.
 *
 * Compiled with the host's float unit (this is not simulation code). BT3_GS=1 (or any value) enables the
 * software rasteriser; BT3_GS=gpu sends the primitives to the GPU back end (gs_gpu.c) and opens a window.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#include "gs_internal.h"
#include "hv_block.h"
#include "port_addr.h"
#include "pc_debug.h"
void rt_log(const char *fmt, ...);
int rt_log_once(const char *key, const char *fmt, ...);

#define SURF_W 1024
#define SURF_H 1024

/* ------------------------------------------------------------------------------------------------ GS state */

typedef struct Target {
    uint32_t fbp;
    uint32_t *z;    /* depth, one word per pixel (kept outside GS memory) */
    unsigned drawn; /* pixels written since the last frame end */
} Target;

GsState gGs;
uint32_t gGsPageGen[512];
unsigned gGsStateSerial = 1; /* bumped when anything the GPU back end's draw state reads changes */
unsigned gGsUploadSeq = 1;   /* bumped when GS memory is written (uploads, palette paints) */
static uint32_t sBlockWriter[16384]; /* the upload that last wrote each 256-byte block (see upload_record) */
static uint64_t sBlockId[16384];
static void pend_need_pages(uint32_t first, uint32_t n);
static void pend_need_all(void);
static inline void block_owner(uint32_t blk, uint32_t seq);
typedef struct Pend Pend;
static void pend_need_rect(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t y, uint32_t h);
static int upload_record(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint64_t hash,
                         const Pend *pend);
unsigned gGsFbUploads; /* bit 0 / 1: pixels were uploaded into display buffer 0 / 0x70 since the back end last looked */
unsigned gGsFrame;
#define gs gGs
#define Vertex GsVertex
#define sFrame gGsFrame
static int sGpu; /* 1: the GPU back end draws (BT3_GS=gpu), 0: the software rasteriser below */

static Target sTargets[16];
static int sTargetCount;
static unsigned sMissingTex;
static unsigned sPix[5]; /* per frame: outside scissor, failed alpha test, failed depth test, colour written, depth written */
static int sDrawFrom;       /* BT3_GS_FROM=<frame>: draw only from this frame on (the reference is slow) */
static int sProbeX = -1, sProbeY = -1;
static int sDumpFrame = -1, sDumpEnd = -1; /* BT3_GS_DUMP=<frame>: list that frame's primitives */
#define DUMPING (sDumpFrame >= 0 && (int)sFrame >= sDumpFrame && (int)sFrame < sDumpEnd)   /* (one load when off: it is looked at every VIF command) */
static unsigned sStat[8]; /* per frame: DMA tags, VIF codes, DIRECT quadwords, GIF tags, register writes, vertices, image quadwords, unknown VIF */

/* ---- GS local memory: 4 MB. A buffer pointer counts 256-byte blocks, a buffer width counts 64 pixels. Where a
   pixel lives depends on its format: pages of 32 blocks, blocks in a format-specific order inside the page,
   "columns" inside the block. The tables are the hardware's; the two indexed ones are generated from their first
   column (odd columns exchange the two halves of every group of eight). ---- */
static uint32_t sVram[1 << 20];
static const uint8_t kBlock32[4][8] = {{0, 1, 4, 5, 16, 17, 20, 21}, {2, 3, 6, 7, 18, 19, 22, 23}, {8, 9, 12, 13, 24, 25, 28, 29}, {10, 11, 14, 15, 26, 27, 30, 31}};
static const uint8_t kBlock16[8][4] = {{0, 2, 8, 10}, {1, 3, 9, 11}, {4, 6, 12, 14}, {5, 7, 13, 15}, {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};
static const uint8_t kBlock16S[8][4] = {{0, 2, 16, 18}, {1, 3, 17, 19}, {8, 10, 24, 26}, {9, 11, 25, 27}, {4, 6, 20, 22}, {5, 7, 21, 23}, {12, 14, 28, 30}, {13, 15, 29, 31}};
static const uint8_t kCol32[8][8] = {{0, 1, 4, 5, 8, 9, 12, 13}, {2, 3, 6, 7, 10, 11, 14, 15}, {16, 17, 20, 21, 24, 25, 28, 29}, {18, 19, 22, 23, 26, 27, 30, 31},
                                     {32, 33, 36, 37, 40, 41, 44, 45}, {34, 35, 38, 39, 42, 43, 46, 47}, {48, 49, 52, 53, 56, 57, 60, 61}, {50, 51, 54, 55, 58, 59, 62, 63}};
static const uint8_t kCol16[8][16] = {
    {0, 2, 8, 10, 16, 18, 24, 26, 1, 3, 9, 11, 17, 19, 25, 27}, {4, 6, 12, 14, 20, 22, 28, 30, 5, 7, 13, 15, 21, 23, 29, 31},
    {32, 34, 40, 42, 48, 50, 56, 58, 33, 35, 41, 43, 49, 51, 57, 59}, {36, 38, 44, 46, 52, 54, 60, 62, 37, 39, 45, 47, 53, 55, 61, 63},
    {64, 66, 72, 74, 80, 82, 88, 90, 65, 67, 73, 75, 81, 83, 89, 91}, {68, 70, 76, 78, 84, 86, 92, 94, 69, 71, 77, 79, 85, 87, 93, 95},
    {96, 98, 104, 106, 112, 114, 120, 122, 97, 99, 105, 107, 113, 115, 121, 123}, {100, 102, 108, 110, 116, 118, 124, 126, 101, 103, 109, 111, 117, 119, 125, 127}};
static const uint8_t kCol8First[4][16] = {{0, 4, 16, 20, 32, 36, 48, 52, 2, 6, 18, 22, 34, 38, 50, 54}, {8, 12, 24, 28, 40, 44, 56, 60, 10, 14, 26, 30, 42, 46, 58, 62},
                                          {33, 37, 49, 53, 1, 5, 17, 21, 35, 39, 51, 55, 3, 7, 19, 23}, {41, 45, 57, 61, 9, 13, 25, 29, 43, 47, 59, 63, 11, 15, 27, 31}};
static const uint8_t kCol4First[4][32] = {
    {0, 8, 32, 40, 64, 72, 96, 104, 2, 10, 34, 42, 66, 74, 98, 106, 4, 12, 36, 44, 68, 76, 100, 108, 6, 14, 38, 46, 70, 78, 102, 110},
    {16, 24, 48, 56, 80, 88, 112, 120, 18, 26, 50, 58, 82, 90, 114, 122, 20, 28, 52, 60, 84, 92, 116, 124, 22, 30, 54, 62, 86, 94, 118, 126},
    {65, 73, 97, 105, 1, 9, 33, 41, 67, 75, 99, 107, 3, 11, 35, 43, 69, 77, 101, 109, 5, 13, 37, 45, 71, 79, 103, 111, 7, 15, 39, 47},
    {81, 89, 113, 121, 17, 25, 49, 57, 83, 91, 115, 123, 19, 27, 51, 59, 85, 93, 117, 125, 21, 29, 53, 61, 87, 95, 119, 127, 23, 31, 55, 63}};
static uint8_t sCol8[16][16];
static uint16_t sCol4[16][32];

/* For the uploads: where the pixel (x, y) lies inside its page, as an index of pixels of its own size. A page is
   64 x 32 pixels of 32 bits, 64 x 64 of 16, 128 x 64 of 8, 128 x 128 of 4; the page's own number comes on top. */
static uint16_t sIn32[32][64], sIn16[2][64][64], sIn8[64][128], sIn4[128][128];

static void tables_init(void) {
    int y, x;
    for (y = 0; y < 128; y++) {
        for (x = 0; x < 128; x++) {
            if (y < 32 && x < 64) {
                sIn32[y][x] = (uint16_t)((kBlock32[(y >> 3) & 3][(x >> 3) & 7] << 6) + kCol32[y & 7][x & 7]);
            }
            if (y < 64 && x < 64) {
                sIn16[0][y][x] = (uint16_t)((kBlock16[(y >> 3) & 7][(x >> 4) & 3] << 7) + kCol16[y & 7][x & 15]);
                sIn16[1][y][x] = (uint16_t)((kBlock16S[(y >> 3) & 7][(x >> 4) & 3] << 7) + kCol16[y & 7][x & 15]);
            }
        }
    }
    for (y = 0; y < 16; y++) {
        int col = y >> 2;
        for (x = 0; x < 16; x++) {
            int sx = (col & 1) ? (x ^ 4) : x;
            sCol8[y][x] = (uint8_t)(kCol8First[y & 3][sx] + col * 64);
        }
        for (x = 0; x < 32; x++) {
            int sx = (col & 1) ? (x ^ 4) : x;
            sCol4[y][x] = (uint16_t)(kCol4First[y & 3][sx] + col * 128);
        }
    }
    for (y = 0; y < 128; y++) { /* (after the two tables above, which these use) */
        for (x = 0; x < 128; x++) {
            if (y < 64) {
                sIn8[y][x] = (uint16_t)((kBlock32[(y >> 4) & 3][(x >> 4) & 7] << 8) + sCol8[y & 15][x & 15]);
            }
            sIn4[y][x] = (uint16_t)((kBlock16[(y >> 4) & 7][(x >> 5) & 3] << 9) + sCol4[y & 15][x & 31]);
        }
    }
}

/* Reads (write = 0) or writes the pixel (x, y) of a buffer at bp, width bw, format psm. Value: the stored bits. */
static uint32_t vram_rw(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y, int write, uint32_t v) {
    uint32_t a, *w;

    uint32_t zx = 0; /* the depth formats (0x30..0x3A) are the colour formats with the blocks of a page in another order */

    if (bw == 0) {
        bw = 1;
    }
    if ((psm & 0x30) == 0x30) {
        zx = 0x18;
        psm &= 0x0F;
    }
    switch (psm) {
    case 0x02: case 0x0A: /* 16 bits */
        a = ((bp + ((y >> 1) & ~0x1Fu) * bw + ((x >> 1) & ~0x1Fu) +
              ((psm == 0x0A ? kBlock16S : kBlock16)[(y >> 3) & 7][(x >> 4) & 3] ^ zx)) << 7) + kCol16[y & 7][x & 15];
        w = &sVram[(a >> 1) & 0xFFFFF];
        if (write) { *w = (*w & ~(0xFFFFu << ((a & 1) * 16))) | (v & 0xFFFF) << ((a & 1) * 16); return 0; }
        return (*w >> ((a & 1) * 16)) & 0xFFFF;
    case 0x13: /* 8 bits */
        a = ((bp + ((y >> 1) & ~0x1Fu) * (bw >> 1) + ((x >> 2) & ~0x1Fu) + kBlock32[(y >> 4) & 3][(x >> 4) & 7]) << 8) + sCol8[y & 15][x & 15];
        w = &sVram[(a >> 2) & 0xFFFFF];
        if (write) { *w = (*w & ~(0xFFu << ((a & 3) * 8))) | (v & 0xFF) << ((a & 3) * 8); return 0; }
        return (*w >> ((a & 3) * 8)) & 0xFF;
    case 0x14: /* 4 bits */
        a = ((bp + ((y >> 2) & ~0x1Fu) * (bw >> 1) + ((x >> 2) & ~0x1Fu) + kBlock16[(y >> 4) & 7][(x >> 5) & 3]) << 9) + sCol4[y & 15][x & 31];
        w = &sVram[(a >> 3) & 0xFFFFF];
        if (write) { *w = (*w & ~(0xFu << ((a & 7) * 4))) | (v & 0xF) << ((a & 7) * 4); return 0; }
        return (*w >> ((a & 7) * 4)) & 0xF;
    default: /* 32 bits, and the formats that live inside a 32-bit pixel */
        a = ((bp + (y & ~0x1Fu) * bw + ((x >> 1) & ~0x1Fu) + (kBlock32[(y >> 3) & 3][(x >> 3) & 7] ^ zx)) << 6) + kCol32[y & 7][x & 7];
        w = &sVram[a & 0xFFFFF];
        switch (psm) {
        case 0x01: if (write) { *w = (*w & 0xFF000000u) | (v & 0xFFFFFF); return 0; } return *w & 0xFFFFFF;
        case 0x1B: if (write) { *w = (*w & 0x00FFFFFFu) | v << 24; return 0; } return *w >> 24;
        case 0x24: if (write) { *w = (*w & 0xF0FFFFFFu) | (v & 15) << 24; return 0; } return (*w >> 24) & 15;
        case 0x2C: if (write) { *w = (*w & 0x0FFFFFFFu) | (v & 15) << 28; return 0; } return *w >> 28;
        default: if (write) { *w = v; return 0; } return *w;
        }
    }
}

const uint8_t *Gs_BlockPtr(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y) {
    uint32_t bn;

    if (bw == 0) {
        bw = 1;
    }
    if (psm == 0x13) {
        bn = bp + ((y >> 1) & ~0x1Fu) * (bw >> 1) + ((x >> 2) & ~0x1Fu) + kBlock32[(y >> 4) & 3][(x >> 4) & 7];
    } else if (psm == 0x14) {
        bn = bp + ((y >> 2) & ~0x1Fu) * (bw >> 1) + ((x >> 2) & ~0x1Fu) + kBlock16[(y >> 4) & 7][(x >> 5) & 3];
    } else {
        bn = bp + (y & ~0x1Fu) * bw + ((x >> 1) & ~0x1Fu) + kBlock32[(y >> 3) & 3][(x >> 3) & 7];
    }
    return (const uint8_t *)sVram + ((bn & 0x3FFF) << 8);
}

/* The emulated GS as the game left it: its memory and registers. A snapshot of the game's state (gs/state.c) does
   not hold these, and a game put back to an earlier moment would find the textures of whatever ran in between in
   GS memory (it only uploads a menu's textures when the menu is loaded). Kept when the game switches to an
   online session, brought back when it returns. */
static struct { uint32_t *vram; GsState gs; uint32_t gen[512]; int valid; } sKept;

static uint32_t sMoved;

extern void GsVu1_StateKeep(int restore);
void Gs_StateKeep(void) {
    /* gs_vu1.c: the vertex unit's memory and programs */
    if (sKept.vram == NULL) {
        sKept.vram = malloc(sizeof(sVram));
    }
    memcpy(sKept.vram, sVram, sizeof(sVram));
    sKept.gs = gGs;
    memcpy(sKept.gen, gGsPageGen, sizeof(sKept.gen));
    sKept.valid = 1;
    GsVu1_StateKeep(0);
}

extern void GsVu1_StateKeep(int restore);
void gs_regsig_reset(void);
extern void GsGpu_PagesMoved(uint32_t delta);
void Gs_StateBack(void) {
    int i;
    if (!sKept.valid) {
        return;
    }
    memcpy(sVram, sKept.vram, sizeof(sVram));
    gGs = sKept.gs;
    {
        gs_regsig_reset();
    }
    /* The pages' upload generations as they were, all moved on by one amount that no page has had: nothing
       decoded from the pages in between is taken for them. A page that was never uploaded to stays at 0, which
       is how the frame buffers are told from texture memory (the rectangle case of the drawing code: with every
       page moved, a full-screen pass went into GS memory instead of the picture, which came back darker). */
    sMoved += 0x01000000u;
    gGsUploadSeq++;   /* (the pages changed: gs_gles.c's memo of a state's texture slot) */
    for (i = 0; i < 512; i++) {
        gGsPageGen[i] = sKept.gen[i] != 0 ? sKept.gen[i] + sMoved : 0;
    }
    GsVu1_StateKeep(1);
    if (sGpu) {
        /* gs_gpu.c */
        GsGpu_PagesMoved(0x01000000u);
    }
}

uint32_t Gs_VramRead(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y) {
    return vram_rw(bp, bw, psm, x, y, 0, 0);
}

/* A hash of one 8 KB page of GS memory, recomputed only after an upload touched the page. The GPU back end keys
   its texture cache on these, so a texture the game uploads again unchanged (it streams the stage's textures to
   one address many times per frame) is recognised instead of decoded again. */
uint32_t Gs_PageHash(uint32_t page) {
    static uint32_t hash[512], seen[512];
    static uint8_t valid[512];
    uint32_t h = 2166136261u, i;
    const uint32_t *w;

    page &= 511;
    if (valid[page] && seen[page] == gGsPageGen[page]) {
        return hash[page];
    }
    w = &sVram[page * 2048];
    {   /* four independent 64-bit lanes (the processor runs them side by side), folded at the end */
        uint64_t l[4] = {0x9E3779B97F4A7C15ull, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull, 0x27D4EB2F165667C5ull}, q;
#ifdef __SIZEOF_INT128__
        /* 16 bytes per multiplication (the two halves of the 128-bit product folded together): twice the pace
           of the loop below. The game sends several megabytes of textures to the same addresses in every frame
           of a fight, and all of it is hashed; this was 7% of a frame. */
        static const uint64_t kMul[4] = {0xA0761D6478BD642Full, 0xE7037ED1A0B428DBull, 0x8EBC6AF09C88C6E3ull, 0x589965CC75374CC3ull};
        for (i = 0; i < 2048; i += 16) {
            uint32_t j;
            for (j = 0; j < 4; j++) {
                uint64_t b;
                unsigned __int128 m;
                memcpy(&q, &w[i + j * 4], 8);
                memcpy(&b, &w[i + j * 4 + 2], 8);
                m = (unsigned __int128)(l[j] ^ q) * (kMul[j] ^ b);
                l[j] = (uint64_t)m ^ (uint64_t)(m >> 64) ^ q; /* (^ q: a zero factor does not lose the lane) */
            }
        }
#else
        for (i = 0; i < 2048; i += 8) {
            uint32_t j;
            for (j = 0; j < 4; j++) {
                memcpy(&q, &w[i + j * 2], 8);
                l[j] = (l[j] ^ q) * 0x9FB21C651E98DF25ull;
                l[j] ^= l[j] >> 32;
            }
        }
#endif
        q = (l[0] ^ (l[1] << 13 | l[1] >> 51) ^ (l[2] << 29 | l[2] >> 35) ^ (l[3] << 47 | l[3] >> 17)) * 0x9FB21C651E98DF25ull;
        h = (uint32_t)(q ^ q >> 32);
    }
    hash[page] = h;
    seen[page] = gGsPageGen[page];
    valid[page] = 1;
    return h;
}

static Target *target_get(uint32_t fbp) {
    int i;
    for (i = 0; i < sTargetCount; i++) {
        if (sTargets[i].fbp == fbp) {
            return &sTargets[i];
        }
    }
    if (sTargetCount == 16) {
        return &sTargets[0];
    }
    sTargets[sTargetCount].fbp = fbp;
    sTargets[sTargetCount].z = calloc(SURF_W * SURF_H, 4);
    return &sTargets[sTargetCount++];
}

/* ------------------------------------------------------------------------------------------------ textures */

int Gs_PsmBits(uint32_t psm) {
    if ((psm & 0x30) == 0x30) {
        psm &= 0x0F; /* a depth buffer read as a texture: 32, 24 or 16 bits like the colour formats */
    }
    switch (psm) {
    case 0x00: return 32;
    case 0x01: return 24;
    case 0x02: case 0x0A: return 16;
    case 0x13: case 0x1B: return 8;
    case 0x14: case 0x24: case 0x2C: return 4;
    default: return 32;
    }
}

/* A stored colour of format psm as R, G, B, A (TEXA supplies alpha where the format has none or one bit). */
uint32_t Gs_Expand(uint32_t c, uint32_t psm) {
    uint32_t ta0 = gs.texa & 0xFF, ta1 = (gs.texa >> 32) & 0xFF, aem = (gs.texa >> 15) & 1;

    if ((psm & 0x30) == 0x30) {
        psm &= 0x0F;
    }

    if (psm == 0x00) {
        return c;
    }
    if (psm == 0x01) {
        c &= 0xFFFFFF;
        return c | ((aem && c == 0 ? 0 : ta0) << 24);
    }
    {
        uint32_t r = (c & 31) << 3, g = ((c >> 5) & 31) << 3, b = ((c >> 10) & 31) << 3;
        uint32_t a = (c & 0x8000) ? ta1 : (aem && (c & 0x7FFF) == 0 ? 0 : ta0);
        return r | g << 8 | b << 16 | a << 24;
    }
}

static uint32_t texel(int ctx, int u, int v) {
    uint64_t t0 = gs.tex0[ctx], cl = gs.clamp[ctx];
    uint32_t tbp = t0 & 0x3FFF, tbw = (t0 >> 14) & 0x3F, psm = (t0 >> 20) & 0x3F, tw = 1u << ((t0 >> 26) & 15), th = 1u << ((t0 >> 30) & 15);
    uint32_t cbp = (t0 >> 37) & 0x3FFF, cpsm = (t0 >> 51) & 15, csa = (t0 >> 56) & 31;
    uint32_t wms = cl & 3, wmt = (cl >> 2) & 3;
    int minu = (cl >> 4) & 0x3FF, maxu = (cl >> 14) & 0x3FF, minv = (cl >> 24) & 0x3FF, maxv = (cl >> 34) & 0x3FF;
    uint32_t c;

    if (wms == 0) { u &= (int)tw - 1; } else if (wms == 1) { u = u < 0 ? 0 : u >= (int)tw ? (int)tw - 1 : u; }
    else if (wms == 2) { u = u < minu ? minu : u > maxu ? maxu : u; } else { u = (u & minu) | maxu; }
    if (wmt == 0) { v &= (int)th - 1; } else if (wmt == 1) { v = v < 0 ? 0 : v >= (int)th ? (int)th - 1 : v; }
    else if (wmt == 2) { v = v < minv ? minv : v > maxv ? maxv : v; } else { v = (v & minv) | maxv; }
    c = vram_rw(tbp, tbw, psm, (uint32_t)u, (uint32_t)v, 0, 0);
    if (Gs_PsmBits(psm) > 8) {
        return Gs_Expand(c, psm);
    }
    /* Palette (CSM1): a 16-colour palette is an 8 x 2 block at CBP, a 256-colour one 16 x 16 read in the GS's order.
       CSA only moves a 16-colour palette inside the GS's internal buffer, not in memory. */
    (void)csa;
    if (Gs_PsmBits(psm) == 8) {
        c = (c & 0xE7) | ((c & 8) << 1) | ((c & 0x10) >> 1);
        return Gs_Expand(vram_rw(cbp, 1, cpsm, c & 15, c >> 4, 0, 0), cpsm);
    }
    return Gs_Expand(vram_rw(cbp, 1, cpsm, c & 7, c >> 3, 0, 0), cpsm);
}

/* For the GPU back end: decode w x h texels of the texture TEX0 describes (TEXA for 24 / 16-bit alpha), RGBA. */
void Gs_DecodeTexture(uint64_t t0, uint64_t texa, uint32_t w, uint32_t h, uint32_t *out) {
    uint64_t keep = gs.texa;
    uint32_t tbp = t0 & 0x3FFF, tbw = (t0 >> 14) & 0x3F, psm = (t0 >> 20) & 0x3F;
    uint32_t cbp = (t0 >> 37) & 0x3FFF, cpsm = (t0 >> 51) & 15;
    int bits = Gs_PsmBits(psm);
    {   /* deferred uploads under the texture and its palette into GS memory first */
        uint32_t rowbytes = (tbw ? tbw : 1) * 64 * (uint32_t)bits / 8, n = (h * rowbytes + 8191) / 8192 + 1;
        pend_need_pages(tbp / 32, n > 512 ? 512 : n);   /* (all of it: a 512x512 movie frame is 128 pages) */
        if (bits <= 8)
            pend_need_pages(cbp / 32, 2);
    }
    uint32_t clut[256];
    gs.texa = texa;
    if (bits == 8) {   /* (8H too) */
        for (uint32_t c = 0; c < 256; c++) {
            uint32_t k = (c & 0xE7) | ((c & 8) << 1) | ((c & 0x10) >> 1);
            clut[c] = Gs_Expand(vram_rw(cbp, 1, cpsm, k & 15, k >> 4, 0, 0), cpsm);
        }
    } else if (bits == 4) {
        for (uint32_t c = 0; c < 16; c++)
            clut[c] = Gs_Expand(vram_rw(cbp, 1, cpsm, c & 7, c >> 3, 0, 0), cpsm);
    }
#ifdef IW_PC_DEBUG
    {   /* IW_TEX_PROBE=tbp (hex, PC): the palette of each decode of that texture (its first 64) to
           probe_<tbp>_<n>.clut (256 RGBA words, by index) */
        static int probe[4] = {-2, -1, -1, -1}, n;
        if (probe[0] == -2) {
            const char *e = getenv("IW_TEX_PROBE");
            probe[0] = -1;
            for (int k = 0; e && *e && k < 4; k++) {
                probe[k] = (int)strtoul(e, (char **)&e, 16);
                while (*e == ',') e++;
            }
        }
        if ((probe[0] == 0xFFFF || probe[0] == (int)tbp || probe[1] == (int)tbp || probe[2] == (int)tbp || probe[3] == (int)tbp) && bits <= 8 && n < 400) {
            char fn[64];
            snprintf(fn, sizeof fn, "probe_%04x_%04x_%03d.clut", tbp, cbp, n++);
            FILE *f = fopen(fn, "wb");
            if (f) { fwrite(clut, 4, bits == 8 ? 256 : 16, f); fclose(f); }
            rt_log("tex probe: %04x psm %02x cbp %04x cpsm %x %ux%u -> %s", tbp, psm, cbp, cpsm, w, h, fn);
        }
    }
#endif
    /* the common formats a row at a time with the transfer's tables (the same addresses as vram_rw) */
    const uint8_t *vram8 = (const uint8_t *)sVram;
    const uint16_t *vram16 = (const uint16_t *)sVram;
    uint32_t bw = tbw ? tbw : 1;
    if (psm == 0x13) {
        for (uint32_t y = 0; y < h; y++) {
            const uint16_t *in = sIn8[y & 63];
            uint32_t base = (tbp + (y >> 6) * 32 * (bw >> 1)) << 8;
            uint32_t *o = out + y * w;
            for (uint32_t x = 0; x < w; x++)
                o[x] = clut[vram8[(base + ((x >> 7) << 13) + in[x & 127]) & 0x3FFFFF]];
        }
    } else if (psm == 0x14) {
        for (uint32_t y = 0; y < h; y++) {
            const uint16_t *in = sIn4[y & 127];
            uint32_t base = (tbp + (y >> 7) * 32 * (bw >> 1)) << 9;
            uint32_t *o = out + y * w;
            for (uint32_t x = 0; x < w; x++) {
                uint32_t a = base + ((x >> 7) << 14) + in[x & 127];
                o[x] = clut[(vram8[(a >> 1) & 0x3FFFFF] >> ((a & 1) * 4)) & 15];
            }
        }
    } else if (psm == 0x00 || psm == 0x01 || psm == 0x1B || psm == 0x24 || psm == 0x2C) {
        for (uint32_t y = 0; y < h; y++) {
            const uint16_t *in = sIn32[y & 31];
            uint32_t base = (tbp + (y >> 5) * 32 * bw) << 6;
            uint32_t *o = out + y * w;
            for (uint32_t x = 0; x < w; x++) {
                uint32_t c = sVram[(base + ((x >> 6) << 11) + in[x & 63]) & 0xFFFFF];
                switch (psm) {
                case 0x00: o[x] = c; break;
                case 0x01: o[x] = Gs_Expand(c & 0xFFFFFF, psm); break;
                case 0x1B: o[x] = clut[c >> 24]; break;
                case 0x24: o[x] = clut[(c >> 24) & 15]; break;
                default: o[x] = clut[c >> 28]; break;
                }
            }
        }
    } else if (psm == 0x02 || psm == 0x0A) {
        for (uint32_t y = 0; y < h; y++) {
            const uint16_t *in = sIn16[psm == 0x0A][y & 63];
            uint32_t base = (tbp + (y >> 6) * 32 * bw) << 7;
            uint32_t *o = out + y * w;
            for (uint32_t x = 0; x < w; x++)
                o[x] = Gs_Expand(vram16[(base + ((x >> 6) << 12) + in[x & 63]) & 0x1FFFFF], psm);
        }
    } else {
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                uint32_t c = vram_rw(tbp, tbw, psm, x, y, 0, 0);
                out[y * w + x] = bits > 8 ? Gs_Expand(c, psm) : clut[c & (bits == 8 ? 255 : 15)];
            }
    }
    gs.texa = keep;
}

/* a hash of n 8 KB pages of GS memory from page p (texture caching by content) */
uint64_t Gs_PagesHash(uint32_t p, uint32_t n) {
    uint64_t h = 1469598103934665603ull;
    pend_need_pages(p, n);
    for (uint32_t k = 0; k < n; k++) {
        const uint64_t *w = (const uint64_t *)&sVram[((p + k) & 511) * 2048];
        uint64_t a = 0, b = 0, c = 0, d = 0;
        for (int i = 0; i < 1024; i += 4) {   /* four lanes: the multiplies overlap */
            a = (a ^ w[i]) * 0x9E3779B97F4A7C15ull;
            b = (b ^ w[i + 1]) * 0xC2B2AE3D27D4EB4Full;
            c = (c ^ w[i + 2]) * 0x165667B19E3779F9ull;
            d = (d ^ w[i + 3]) * 0x27D4EB2F165667C5ull;
        }
        h = (h ^ a ^ (b << 1) ^ (c << 2) ^ (d << 3)) * 1099511628211ull;
    }
    return h;
}

/* ------------------------------------------------------------------------------------------------ pixels */

static void pixel(Target *sf, int ctx, int x, int y, uint32_t z, uint32_t src) {
    uint64_t test = gs.test[ctx], al = gs.alpha[ctx], zb = gs.zbuf[ctx], pr = gs.prim;
    uint64_t sc = gs.scissor[ctx], fr = gs.frame[ctx];
    uint32_t fbp = (fr & 0x1FF) << 5, fbw = (fr >> 16) & 0x3F, fpsm = (fr >> 24) & 0x3F;
    uint32_t d, sr, sg, sb, sa, out[3], zbp, zpsm, zmax;
    int i, write_rgb = 1, write_z = !((zb >> 32) & 1);

    /* BT3_GS_PROBE=x,y: in the BT3_GS_DUMP frame, report every primitive that reaches this pixel */
    if (DUMPING && x == sProbeX && y == sProbeY) {
        uint64_t t0 = gs.tex0[ctx];
        fprintf(stderr, "  probe: prim %llx z %08x src %08x | tex %04x psm %02x %ux%u tcc %u tfx %u cbp %04x | alpha %llx test %llx frame %llx zbuf %llx clamp %llx | depth there %08x\n",
                (unsigned long long)gs.prim, z, src, (unsigned)(t0 & 0x3FFF), (unsigned)((t0 >> 20) & 0x3F), 1u << ((t0 >> 26) & 15),
                1u << ((t0 >> 30) & 15), (unsigned)((t0 >> 34) & 1), (unsigned)((t0 >> 35) & 3), (unsigned)((t0 >> 37) & 0x3FFF),
                (unsigned long long)gs.alpha[ctx], (unsigned long long)gs.test[ctx], (unsigned long long)gs.frame[ctx],
                (unsigned long long)gs.zbuf[ctx], (unsigned long long)gs.clamp[ctx],
                vram_rw((uint32_t)(gs.zbuf[ctx] & 0x1FF) << 5, (uint32_t)((gs.frame[ctx] >> 16) & 0x3F), 0x30 | (uint32_t)((gs.zbuf[ctx] >> 24) & 15), (uint32_t)x, (uint32_t)y, 0, 0));
    }

    if (x < (int)(sc & 0x7FF) || x > (int)((sc >> 16) & 0x7FF) || y < (int)((sc >> 32) & 0x7FF) || y > (int)((sc >> 48) & 0x7FF) ||
        x < 0 || y < 0 || x >= SURF_W || y >= SURF_H) {
        sPix[0]++;
        return;
    }
    sa = src >> 24;
    if (test & 1) { /* alpha test */
        uint32_t ref = (test >> 4) & 0xFF;
        int pass;
        switch ((test >> 1) & 7) {
        case 0: pass = 0; break;
        case 1: pass = 1; break;
        case 2: pass = sa < ref; break;
        case 3: pass = sa <= ref; break;
        case 4: pass = sa == ref; break;
        case 5: pass = sa >= ref; break;
        case 6: pass = sa > ref; break;
        default: pass = sa != ref; break;
        }
        if (!pass) {
            switch ((test >> 12) & 3) {
            case 0: sPix[1]++; return;             /* keep */
            case 1: write_z = 0; break;            /* frame buffer only */
            case 2: write_rgb = 0; break;          /* z only */
            default: write_z = 0; break;           /* RGB only */
            }
        }
    }
    /* The depth buffer lives in GS memory like everything else (the game clears it by drawing into it as a frame
       buffer and reads it as a texture): ZBUF.ZBP, the frame's width, format 0x30 + ZBUF.PSM. */
    zbp = (uint32_t)(zb & 0x1FF) << 5;
    zpsm = 0x30 | (uint32_t)((zb >> 24) & 15);
    zmax = Gs_PsmBits(zpsm) == 32 ? 0xFFFFFFFFu : Gs_PsmBits(zpsm) == 24 ? 0xFFFFFFu : 0xFFFFu;
    if (z > zmax) {
        z = zmax;
    }
    if ((test >> 16) & 1) { /* depth test */
        uint32_t zd = vram_rw(zbp, fbw, zpsm, (uint32_t)x, (uint32_t)y, 0, 0);
        switch ((test >> 17) & 3) {
        case 0: sPix[2]++; return;
        case 1: break;
        case 2: if (z < zd) { sPix[2]++; return; } break;
        default: if (z <= zd) { sPix[2]++; return; } break;
        }
    }
    d = vram_rw(fbp, fbw, fpsm, (uint32_t)x, (uint32_t)y, 0, 0);
    if (Gs_PsmBits(fpsm) == 16) {
        d = (d & 31) << 3 | ((d >> 5) & 31) << 11 | ((d >> 10) & 31) << 19 | ((d & 0x8000) ? 0x80000000u : 0);
    } else if (fpsm == 1) {
        d |= 0x80000000u;
    }
    sr = src & 0xFF; sg = (src >> 8) & 0xFF; sb = (src >> 16) & 0xFF;
    out[0] = sr; out[1] = sg; out[2] = sb;
    if ((pr >> 6) & 1) { /* blending: ((A - B) * C >> 7) + D */
        uint32_t s[3] = {sr, sg, sb};
        uint32_t c = ((al >> 4) & 3) == 0 ? sa : ((al >> 4) & 3) == 1 ? d >> 24 : (uint32_t)((al >> 32) & 0xFF);
        for (i = 0; i < 3; i++) {
            int dc = (int)((d >> (8 * i)) & 0xFF);
            int a = (al & 3) == 0 ? (int)s[i] : (al & 3) == 1 ? dc : 0;
            int b = ((al >> 2) & 3) == 0 ? (int)s[i] : ((al >> 2) & 3) == 1 ? dc : 0;
            int dd = ((al >> 6) & 3) == 0 ? (int)s[i] : ((al >> 6) & 3) == 1 ? dc : 0;
            int v = (((a - b) * (int)c) >> 7) + dd;
            out[i] = v < 0 ? 0 : v > 255 ? 255 : (uint32_t)v;
        }
    }
    if (write_rgb) {
        /* FRAME.FBMSK: bits that are set are NOT written. The game depends on it (it moves single channels
           between the depth buffer, the frame's alpha byte and work buffers, sometimes through a 16-bit view
           of 32-bit memory). The mask is given for 32-bit pixels and narrows with the format. */
        uint32_t c = out[0] | out[1] << 8 | out[2] << 16 | sa << 24, m = (uint32_t)(fr >> 32), old;
        if (Gs_PsmBits(fpsm) == 16) {
            c = out[0] >> 3 | (out[1] >> 3) << 5 | (out[2] >> 3) << 10 | (sa & 0x80) << 8;
            m = ((m >> 3) & 0x1F) | ((m >> 6) & 0x3E0) | ((m >> 9) & 0x7C00) | ((m >> 16) & 0x8000);
        }
        if (m != 0) {
            old = vram_rw(fbp, fbw, fpsm, (uint32_t)x, (uint32_t)y, 0, 0);
            c = (old & m) | (c & ~m);
        }
        vram_rw(fbp, fbw, fpsm, (uint32_t)x, (uint32_t)y, 1, c);
        sf->drawn++;
        sPix[3]++;
    }
    if (write_z) {
        vram_rw(zbp, fbw, zpsm, (uint32_t)x, (uint32_t)y, 1, z);
    }
}

/* Vertex colour and texture combined (TEX0.TFX / TCC). */
/* PRIM.FGE: the colour (not alpha) towards FOGCOL by the fog coefficient: (F * C + (255 - F) * FOGCOL) >> 8 */
static uint32_t fog(uint32_t c, uint32_t f) {
    uint32_t out = c & 0xFF000000u;
    for (int i = 0; i < 3; i++) {
        uint32_t cc = (c >> (8 * i)) & 0xFF, fc = (uint32_t)(gs.fogcol >> (8 * i)) & 0xFF;
        out |= ((f * cc + (255 - f) * fc) >> 8) << (8 * i);
    }
    return out;
}

static uint32_t shade_tex(int ctx, uint32_t vc, float s, float t, float q, int u, int v);
static uint32_t shade(int ctx, uint32_t vc, float s, float t, float q, int u, int v, uint32_t f) {
    uint32_t c = shade_tex(ctx, vc, s, t, q, u, v);
    return (gs.prim >> 5) & 1 ? fog(c, f) : c;
}

static uint32_t shade_tex(int ctx, uint32_t vc, float s, float t, float q, int u, int v) {
    uint64_t pr = gs.prim, t0 = gs.tex0[ctx];
    uint32_t tc, c[4], out = 0, tfx = (t0 >> 35) & 3, tcc = (t0 >> 34) & 1;
    int i;

    if (!((pr >> 4) & 1)) {
        return vc;
    }
    if ((pr >> 8) & 1) {
        tc = texel(ctx, u >> 4, v >> 4);
    } else {
        float w = q != 0.0f ? 1.0f / q : 1.0f;
        tc = texel(ctx, (int)(s * w * (float)(1u << ((t0 >> 26) & 15))), (int)(t * w * (float)(1u << ((t0 >> 30) & 15))));
    }
    for (i = 0; i < 3; i++) {
        uint32_t cv = (vc >> (8 * i)) & 0xFF, ct = (tc >> (8 * i)) & 0xFF, av = vc >> 24;
        c[i] = tfx == 0 ? (ct * cv) >> 7 : tfx == 1 ? ct : ((ct * cv) >> 7) + av;
        if (c[i] > 255) { c[i] = 255; }
        out |= c[i] << (8 * i);
    }
    {
        uint32_t av = vc >> 24, at = tc >> 24;
        c[3] = !tcc ? av : tfx == 0 ? (at * av) >> 7 : tfx == 2 ? at + av : at;
        if (c[3] > 255) { c[3] = 255; }
    }
    return out | c[3] << 24;
}

/* ------------------------------------------------------------------------------------------------ primitives */

static uint32_t vcol(const Vertex *v) {
    return v->r | v->g << 8 | v->b << 16 | (uint32_t)v->a << 24;
}

static void draw_sprite(Target *sf, int ctx, const Vertex *a, const Vertex *b) {
    float x0 = a->x, x1 = b->x, y0 = a->y, y1 = b->y;
    int xa, xb, ya, yb, x, y;
    uint32_t col = vcol(b);

    if (x0 > x1) { const Vertex *t = a; a = b; b = t; x0 = a->x; x1 = b->x; }
    xa = (int)(x0 + 0.9375f); xb = (int)(x1 + 0.9375f);
    if (y0 <= y1) { ya = (int)(y0 + 0.9375f); yb = (int)(y1 + 0.9375f); } else { ya = (int)(y1 + 0.9375f); yb = (int)(y0 + 0.9375f); }
    for (y = ya; y < yb; y++) {
        float fy = y1 != y0 ? ((float)y - y0) / (y1 - y0) : 0.0f;
        for (x = xa; x < xb; x++) {
            float fx = x1 != x0 ? ((float)x - x0) / (x1 - x0) : 0.0f;
            pixel(sf, ctx, x, y, b->z, shade(ctx, col, a->s + (b->s - a->s) * fx, a->t + (b->t - a->t) * fy, b->q,
                                             (int)((float)a->u + (float)(b->u - a->u) * fx), (int)((float)a->v + (float)(b->v - a->v) * fy), b->f));
        }
    }
}

static float edge(const Vertex *a, const Vertex *b, float x, float y) {
    return (b->x - a->x) * (y - a->y) - (b->y - a->y) * (x - a->x);
}

static void draw_triangle(Target *sf, int ctx, const Vertex *a, const Vertex *b, const Vertex *c) {
    float area = edge(a, b, c->x, c->y);
    int gouraud = (gs.prim >> 3) & 1;
    float minx = a->x, maxx = a->x, miny = a->y, maxy = a->y;
    int x, y;

    if (area == 0.0f) {
        return;
    }
    if (b->x < minx) { minx = b->x; } if (c->x < minx) { minx = c->x; }
    if (b->x > maxx) { maxx = b->x; } if (c->x > maxx) { maxx = c->x; }
    if (b->y < miny) { miny = b->y; } if (c->y < miny) { miny = c->y; }
    if (b->y > maxy) { maxy = b->y; } if (c->y > maxy) { maxy = c->y; }
    if (minx < 0) { minx = 0; } if (miny < 0) { miny = 0; }
    if (maxx > SURF_W - 1) { maxx = SURF_W - 1; } if (maxy > SURF_H - 1) { maxy = SURF_H - 1; }
    for (y = (int)miny; y <= (int)maxy; y++) {
        for (x = (int)minx; x <= (int)maxx; x++) {
            /* weights in double precision and results rounded, not truncated: with float weights that sum to just
               under 1 a flat triangle's depth came out one unit low on some pixels, and the fighters' black outline
               hull (drawn at almost the same depth as the body) showed through as speckles */
            double w0 = (double)edge(b, c, (float)x, (float)y) / (double)area, w1 = (double)edge(c, a, (float)x, (float)y) / (double)area, w2 = 1.0 - w0 - w1;
            uint32_t col;

            if (w0 < 0.0 || w1 < 0.0 || w2 < -1e-9) {
                continue;
            }
            if (gouraud) {
                col = (uint32_t)(a->r * w0 + b->r * w1 + c->r * w2 + 0.5) | (uint32_t)(a->g * w0 + b->g * w1 + c->g * w2 + 0.5) << 8 |
                      (uint32_t)(a->b * w0 + b->b * w1 + c->b * w2 + 0.5) << 16 | (uint32_t)(a->a * w0 + b->a * w1 + c->a * w2 + 0.5) << 24;
            } else {
                col = vcol(c);
            }
            pixel(sf, ctx, x, y, (uint32_t)((double)a->z * w0 + (double)b->z * w1 + (double)c->z * w2 + 0.5),
                  shade(ctx, col, (float)(a->s * w0 + b->s * w1 + c->s * w2), (float)(a->t * w0 + b->t * w1 + c->t * w2),
                        (float)(a->q * w0 + b->q * w1 + c->q * w2), (int)(a->u * w0 + b->u * w1 + c->u * w2),
                        (int)(a->v * w0 + b->v * w1 + c->v * w2), (uint32_t)(a->f * w0 + b->f * w1 + c->f * w2 + 0.5)));
        }
    }
}

static void draw_line(Target *sf, int ctx, const Vertex *a, const Vertex *b) {
    float dx = b->x - a->x, dy = b->y - a->y;
    int n = (int)((dx < 0 ? -dx : dx) > (dy < 0 ? -dy : dy) ? (dx < 0 ? -dx : dx) : (dy < 0 ? -dy : dy)), i;

    for (i = 0; i <= n; i++) {
        float f = n ? (float)i / (float)n : 0.0f;
        pixel(sf, ctx, (int)(a->x + dx * f), (int)(a->y + dy * f), b->z, (gs.prim >> 5) & 1 ? fog(vcol(b), b->f) : vcol(b));
    }
}

/* A vertex arrives (XYZ2 / XYZF2 with kick = 1, XYZ3 / XYZF3 with kick = 0). */
static void vertex(uint32_t x, uint32_t y, uint32_t z, int kick, uint32_t f) {
    int ctx = (gs.prim >> 9) & 1, type = gs.prim & 7;
    Target *sf;
    Vertex v;

    if (GS_NO_PICTURE && !(type == 6 && ((gs.frame[ctx] >> 16) & 0x3F) == 1)) {
        /* A frame that is only being re-run draws nothing, so its vertices are not even collected: all but the
           sprites into TEXTURE memory (the rectangle case below, which changes what later frames read). */
        return;
    }
    sStat[5]++;
    v.x = ((float)(int)x - (float)(uint32_t)(gs.xyoffset[ctx] & 0xFFFF)) / 16.0f;   /* (32-bit: a 64-bit one is a library call on the A9) */
    v.y = ((float)(int)y - (float)(uint32_t)((gs.xyoffset[ctx] >> 32) & 0xFFFF)) / 16.0f;
    v.z = z;
    v.r = gs.rgbaq & 0xFF; v.g = (gs.rgbaq >> 8) & 0xFF; v.b = (gs.rgbaq >> 16) & 0xFF; v.a = (gs.rgbaq >> 24) & 0xFF;
    memcpy(&v.s, &gs.st, 4);
    { uint32_t tt = (uint32_t)(gs.st >> 32); memcpy(&v.t, &tt, 4); }
    v.q = gs.q;
    v.u = gs.uv & 0x3FFF; v.v = (gs.uv >> 16) & 0x3FFF;
    v.f = (uint8_t)f;
    {
        static uint32_t next_id;
        v.id = ++next_id;
    }
    if (gs.vcount < 3) {
        gs.vtx[gs.vcount++] = v;
    } else {
        gs.vtx[0] = gs.vtx[1]; gs.vtx[1] = gs.vtx[2]; gs.vtx[2] = v;
    }
    gs.strip++;
    if (sGpu && sDrawFrom == 0 && !DUMPING) {
        /* the GPU back end, nothing being debugged: straight to it */
        static int plain = -1;
        if (plain < 0) {
            plain = getenv("BT3_GS_STOP") == NULL && getenv("BT3_GS_ZDUMP") == NULL;
        }
        if (plain) {
            switch (type) {
            case 0: if (kick) GsGpu_Draw(0, ctx, &v); gs.vcount = 0; return;
            case 1: if (gs.vcount == 2) { if (kick) GsGpu_Draw(1, ctx, gs.vtx); gs.vcount = 0; } return;
            case 2: if (gs.vcount == 2) { if (kick) GsGpu_Draw(1, ctx, gs.vtx); gs.vtx[0] = gs.vtx[1]; gs.vcount = 1; } return;
            case 3: if (gs.vcount == 3) { if (kick) GsGpu_Draw(3, ctx, gs.vtx); gs.vcount = 0; } return;
            case 4: if (gs.vcount == 3 && kick) GsGpu_Draw(3, ctx, gs.vtx); return;
            case 5:
                if (gs.vcount == 3) {
                    if (kick) GsGpu_Draw(3, ctx, gs.vtx);
                    gs.vtx[1] = gs.vtx[2];
                    gs.vcount = 2;
                }
                return;
            case 6:
                if (gs.vcount == 2 && !(kick && ((gs.frame[ctx] >> 16) & 0x3F) == 1 && gGsPageGen[gs.frame[ctx] & 0x1FF] != 0)) {
                    if (kick) GsGpu_Draw(6, ctx, gs.vtx);
                    gs.vcount = 0;
                    return;
                }
                break;   /* (a palette paint into GS memory: below) */
            default: return;
            }
        }
    }
    sf = target_get(gs.frame[ctx] & 0x1FF);
    {   /* BT3_GS_STOP=<n>: in the frame named by BT3_GS_FROM, draw only the first n primitives (to find what covers what) */
        static int stop = -1;
        static unsigned count, frame = 0xFFFFFFFFu;
        if (stop < 0) { stop = getenv("BT3_GS_STOP") != NULL ? atoi(getenv("BT3_GS_STOP")) : 0; }
        if (frame != sFrame) { frame = sFrame; count = 0; }
        /* counted in complete primitives, the unit of the BT3_GS_DUMP listing */
        if (kick && gs.vcount >= (type == 6 || type == 1 || type == 2 ? 2 : type == 0 ? 1 : 3)) { count++; }
        if (stop > 0 && (int)sFrame == sDrawFrom && count > (unsigned)stop) { kick = 0; }
    }
    if ((int)sFrame < sDrawFrom) {
        kick = 0; /* BT3_GS_FROM: uploads and state are processed, nothing is drawn yet */
    }
    if (DUMPING && kick && gs.vcount >= (type == 6 || type == 1 || type == 2 ? 2 : type == 0 ? 1 : 3)) {
        const Vertex *p0 = &gs.vtx[0], *p1 = &gs.vtx[gs.vcount - 1];
        fprintf(stderr, "  prim %d ctx %d fbp %03x abe %d tme %d fst %d | (%.1f,%.1f)-(%.1f,%.1f) z %08x uv (%d,%d)-(%d,%d) st (%.3f,%.3f) q %.3f "
                        "rgba %02x%02x%02x%02x | tbp %04x psm %02x tw %d th %d cbp %04x | xyoff %d,%d scis %d..%d,%d..%d alpha %llx test %llx frame %llx zbuf %llx\n",
                type, ctx, (unsigned)(gs.frame[ctx] & 0x1FF), (int)((gs.prim >> 6) & 1), (int)((gs.prim >> 4) & 1), (int)((gs.prim >> 8) & 1),
                p0->x, p0->y, p1->x, p1->y, p1->z, p0->u >> 4, p0->v >> 4, p1->u >> 4, p1->v >> 4, p1->s, p1->t, p1->q, p1->r, p1->g, p1->b, p1->a,
                (unsigned)(gs.tex0[ctx] & 0x3FFF), (unsigned)((gs.tex0[ctx] >> 20) & 0x3F), 1 << ((gs.tex0[ctx] >> 26) & 15),
                1 << ((gs.tex0[ctx] >> 30) & 15), (unsigned)((gs.tex0[ctx] >> 37) & 0x3FFF),
                (int)(gs.xyoffset[ctx] & 0xFFFF) >> 4, (int)((gs.xyoffset[ctx] >> 32) & 0xFFFF) >> 4,
                (int)(gs.scissor[ctx] & 0x7FF), (int)((gs.scissor[ctx] >> 16) & 0x7FF), (int)((gs.scissor[ctx] >> 32) & 0x7FF),
                (int)((gs.scissor[ctx] >> 48) & 0x7FF), (unsigned long long)gs.alpha[ctx], (unsigned long long)gs.test[ctx],
                (unsigned long long)gs.frame[ctx], (unsigned long long)gs.zbuf[ctx]);
        if ((gs.prim >> 4) & 1) {
            uint32_t tx = texel(ctx, 8, 8), cb = (uint32_t)((gs.tex0[ctx] >> 37) & 0x3FFF), cp = (uint32_t)((gs.tex0[ctx] >> 51) & 15);
            fprintf(stderr, "    tex: tbw %u cpsm %x csm %u csa %u tcc %u tfx %u texa %llx | texel(8,8) %08x | clut[0..3] %08x %08x %08x %08x\n",
                    (unsigned)((gs.tex0[ctx] >> 14) & 0x3F), cp, (unsigned)((gs.tex0[ctx] >> 55) & 1), (unsigned)((gs.tex0[ctx] >> 56) & 31),
                    (unsigned)((gs.tex0[ctx] >> 34) & 1), (unsigned)((gs.tex0[ctx] >> 35) & 3), (unsigned long long)gs.texa, tx,
                    vram_rw(cb, 1, cp, 0, 0, 0, 0), vram_rw(cb, 1, cp, 1, 0, 0, 0), vram_rw(cb, 1, cp, 2, 0, 0, 0), vram_rw(cb, 1, cp, 3, 0, 0, 0));
            /* BT3_GS_TEXDUMP=1: each sprite's texture as decoded (CLUT applied) to tex_<tbp>_<cbp>.pam (RGBA) */
            if (type == 6 && getenv("BT3_GS_TEXDUMP") != NULL) {
                char name[64];
                uint32_t tw = 1u << ((gs.tex0[ctx] >> 26) & 15), th = 1u << ((gs.tex0[ctx] >> 30) & 15), u, v;
                snprintf(name, sizeof name, "tex_%04x_%04x.pam", (unsigned)(gs.tex0[ctx] & 0x3FFF), cb);
                if (tw > 512) tw = 512;
                if (th > 512) th = 512;
                FILE *tf = fopen(name, "wb");
                if (tf) {
                    fprintf(tf, "P7\nWIDTH %u\nHEIGHT %u\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n", tw, th);
                    for (v = 0; v < th; v++)
                        for (u = 0; u < tw; u++) {
                            uint32_t c = texel(ctx, (int)u, (int)v);
                            fwrite(&c, 4, 1, tf);
                        }
                    fclose(tf);
                }
            }
        }
    }
    /* BT3_GS_ZDUMP=<frame>: when that frame first draws through the depth tint's table (CLUT 0x3E64), write the
       depth page (512 x 448 words: depth in the low 24 bits, the byte the effects index on top) to zdump.bin */
    if (kick && type == 6 && gs.vcount == 2 && getenv("BT3_GS_ZDUMP") != NULL && (int)sFrame == atoi(getenv("BT3_GS_ZDUMP")) &&
        ((gs.tex0[ctx] >> 37) & 0x3FFF) == 0x3E64) {
        static int done;
        if (!done) {
            FILE *f = fopen("zdump.bin", "wb");
            uint32_t x, y;
            done = 1;
            for (y = 0; y < 448; y++) {
                for (x = 0; x < 512; x++) {
                    uint32_t w = Gs_VramRead(0xE0 * 32, 8, 0, x, y);
                    fwrite(&w, 4, 1, f);
                }
            }
            fclose(f);
        }
    }
    switch (type) {
    case 0: if (kick) { if (sGpu) { GsGpu_Draw(0, ctx, &v); } else { pixel(sf, ctx, (int)v.x, (int)v.y, v.z, vcol(&v)); } } gs.vcount = 0; break;
    case 1: if (gs.vcount == 2) { if (kick) { if (sGpu) { GsGpu_Draw(1, ctx, gs.vtx); } else { draw_line(sf, ctx, &gs.vtx[0], &gs.vtx[1]); } } gs.vcount = 0; } break;
    case 2: if (gs.vcount == 2) { if (kick) { if (sGpu) { GsGpu_Draw(1, ctx, gs.vtx); } else { draw_line(sf, ctx, &gs.vtx[0], &gs.vtx[1]); } } gs.vtx[0] = gs.vtx[1]; gs.vcount = 1; } break;
    case 3: if (gs.vcount == 3) { if (kick) { if (sGpu) { GsGpu_Draw(3, ctx, gs.vtx); } else { draw_triangle(sf, ctx, &gs.vtx[0], &gs.vtx[1], &gs.vtx[2]); } } gs.vcount = 0; } break;
    case 4: if (gs.vcount == 3 && kick) { if (sGpu) { GsGpu_Draw(3, ctx, gs.vtx); } else { draw_triangle(sf, ctx, &gs.vtx[0], &gs.vtx[1], &gs.vtx[2]); } } break;
    case 5:
        if (gs.vcount == 3) {
            if (kick) { if (sGpu) { GsGpu_Draw(3, ctx, gs.vtx); } else { draw_triangle(sf, ctx, &gs.vtx[0], &gs.vtx[1], &gs.vtx[2]); } }
            gs.vtx[1] = gs.vtx[2]; /* fan: keep the first vertex */
            gs.vcount = 2;
        }
        break;
    case 6:
        if (gs.vcount == 2) {
            /* A rectangle drawn into TEXTURE memory (a page the game uploads to, addressed as a 64-pixel-wide
               buffer): the game paints over its fighters' palettes this way, to give them all one alpha before the
               see-through pass. That has to happen in GS memory, where the GPU back end reads palettes from. */
            uint32_t fb = (uint32_t)(gs.frame[ctx] & 0x1FF);
            if (kick && sGpu && ((gs.frame[ctx] >> 16) & 0x3F) == 1 && gGsPageGen[fb] != 0) {
                pend_need_pages(fb, 2);
                draw_sprite(sf, ctx, &gs.vtx[0], &gs.vtx[1]);
                gGsPageGen[fb]++;
                gGsPageGen[(fb + 1) & 511]++;
                for (int b = 0; b < 64; b++)
                    block_owner(((fb & 511) * 32 + (uint32_t)b) & 0x3FFF, 0);
                memset(&sBlockId[(fb & 511) * 32], 0, 64 * sizeof(uint64_t));
                gGsStateSerial++;
                gGsUploadSeq++;
            } else if (kick) {
                if (sGpu) { GsGpu_Draw(6, ctx, gs.vtx); } else { draw_sprite(sf, ctx, &gs.vtx[0], &gs.vtx[1]); }
            }
            gs.vcount = 0;
        }
        break;
    default: break;
    }
}

/* ------------------------------------------------------------------------------------------------ registers */

void gs_csr_event(uint32_t bits);   /* gs.c */

/* a GS -> EE transfer (TRXDIR 1): the pixels read out through VIF1 (gs_readback) */
static struct { int active; uint32_t sbp, sbw, spsm, sx, sy, w, h, pos; } sRead;

extern uint64_t gGsReadPendUs, gGsReadUs;
int GsRef_GpuMode(void) { return sGpu; }
/* (gs.c's fast reads back, the game's thread: racy, as the GS thread may be writing) nothing in the pages a read of
   lines y..y+h of the buffer at bp would read: no upload owns a block there and every word is 0: 1 */
int GsRef_RectEmpty(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t y, uint32_t h) {
    uint32_t bits = (uint32_t)Gs_PsmBits(psm);
    if (bits == 24) bits = 32;
    uint32_t rowbytes = (bw ? bw : 1) * 64 * bits / 8;
    uint32_t first = bp / 32 + (y * rowbytes) / 8192, last = bp / 32 + ((y + h) * rowbytes + 8191) / 8192;
    if (last - first >= 512)
        return 0;
    for (uint32_t pg = first; pg <= last; pg++) {
        uint32_t k = pg & 511;
        const uint32_t *bw_ = &sBlockWriter[k * 32];
        for (int b = 0; b < 32; b++)
            if (bw_[b]) return 0;
        const uint32_t *w = &sVram[k * 2048];
        uint32_t any = 0;
        for (int i = 0; i < 2048; i += 4)
            any |= w[i] | w[i + 1] | w[i + 2] | w[i + 3];
        if (any) return 0;
    }
    return 1;
}
extern volatile uint32_t g_ab_mask;   /* (gs.c: the perf report's waits line, the reads' time writing uploads, reading) */
extern uint64_t rt_now_us(void);
uint32_t GsRef_ReadImage(uint8_t *dst, uint32_t bytes) {
    /* the deferred uploads into the pages read, into GS memory first (only those: all of them, at each of the
       mountains' and the islands' ~2.5 reads a second, were ~600 uploads' worth of pixels written one by one, 100 ms
       and more a read on the Vita; IW_RB_ALL=1: all, as before) */
    static int all = -1;
    if (all < 0) all = getenv("IW_RB_ALL") ? atoi(getenv("IW_RB_ALL")) : 0;
    uint64_t t0 = rt_now_us();
    if (!sRead.active)
        ;
    else if (all || (g_ab_mask & (1u << 24)))   /* (IW_AB=rbrect: all of them by turns) */
        pend_need_all();
    else
        pend_need_rect(sRead.sbp, sRead.sbw, sRead.spsm, sRead.sy, sRead.h);
    uint64_t t1 = rt_now_us();
    gGsReadPendUs += t1 - t0;
    uint32_t n = 0;
    int bits = Gs_PsmBits(sRead.spsm);
    if (sRead.active && sRead.w) {
        /* (the position as a column and a line, counted on: no division a pixel, the Vita has no divide instruction) */
        uint32_t total = sRead.w * sRead.h, col = sRead.pos % sRead.w, row = sRead.pos / sRead.w;
        while (n + 4 <= bytes) {
            if (sRead.pos >= total) { sRead.active = 0; break; }
            uint32_t c = vram_rw(sRead.sbp, sRead.sbw, sRead.spsm, sRead.sx + col, sRead.sy + row, 0, 0);
            if (bits == 32) { memcpy(dst + n, &c, 4); n += 4; }
            else if (bits == 24) { memcpy(dst + n, &c, 3); n += 3; }
            else if (bits == 16) { uint16_t h = (uint16_t)c; memcpy(dst + n, &h, 2); n += 2; }
            else { dst[n++] = (uint8_t)c; }
            sRead.pos++;
            if (++col == sRead.w) { col = 0; row++; }
        }
    } else
        sRead.active = 0;
    gGsReadUs += rt_now_us() - t1;
#ifndef PLATFORM_VITA
    {   /* IW_RB_LOG=1 (PC): each read back, what it read */
        static int on = -1;
        if (on < 0) on = getenv("IW_RB_LOG") ? atoi(getenv("IW_RB_LOG")) : 0;
        static unsigned nlog;
        if (on && nlog++ < 300) {
            extern uint32_t g_cur_task;
            uint32_t nz = 0, h = 2166136261u;
            for (uint32_t i = 0; i < n; i++) { nz += dst[i] != 0; h = (h ^ dst[i]) * 16777619u; }
            uint64_t t2 = rt_now_us();
            rt_log("readback: %u bytes asked, %u read: page %04x width %u psm %02x at %u,%u size %ux%u; %u bytes not 0, hash %08x; task %x; %u us writing uploads, %u reading",
                   bytes, n, sRead.sbp, sRead.sbw, sRead.spsm, sRead.sx, sRead.sy, sRead.w, sRead.h, nz, h, g_cur_task,
                   (unsigned)(t1 - t0), (unsigned)(t2 - t1));
        }
    }
#endif
    return n;
}

static void transfer_write(const uint8_t *p, uint32_t bytes);
/* (build 194) an upload into a render target collected in pieces that were all one word (the stage intro's cross fade
   writes its 512 x 448 read back, zeros, into the frame every drawn step: 0.9 MB through the GS thread each, which on
   the Vita was 42% of that thread through the intro, the draw thread waiting on it half the time, 14 pictures a
   second): the pieces are only checked, not copied or hashed; the pages are filled and the GPU fills the target
   without reading them again. IW_UNI_UPLOAD=0: as before. */
static int sUniKnown;          /* transfer_write's whole rectangle is sUniC all over (its bytes not there) */
static uint32_t sUniC;
static int sStageToTarget;     /* the upload being collected goes into a render target or a display buffer */
static int sUniOn = -1;
static int sUniRun;            /* every piece so far was sUniC all over (its bytes not copied) */
unsigned gGsUniUploads;        /* (the render line) such uploads */
static int words_all(const uint8_t *p, uint32_t n, uint32_t c) {
    const uint8_t *e = p + (n & ~15u);
    uint32_t w;
    for (; p < e; p += 16) {
        uint32_t a[4];
        memcpy(a, p, 16);
        if ((a[0] ^ c) | (a[1] ^ c) | (a[2] ^ c) | (a[3] ^ c))
            return 0;
    }
    for (e += n & 15u; p < e; p += 4) {
        memcpy(&w, p, 4);
        if (w != c)
            return 0;
    }
    return 1;
}
static void words_fill(uint8_t *d, uint32_t n, uint32_t c) {
    if (!c) {
        memset(d, 0, n);
        return;
    }
    for (uint32_t k = 0; k + 4 <= n; k += 4)
        memcpy(d + k, &c, 4);
}
static void transfer_stage_begin(void);
int GsGpu_Packed(const uint64_t *q, uint32_t loops, uint32_t nreg, uint64_t regs, uint32_t qwc);
static uint8_t *sStage;           /* where the upload being collected goes: sStageBuf, or straight into the pool */
static uint32_t sStageLen;
static int sStaging;
static void stage_release(void);
extern void GsGpu_ReadBack(uint32_t sbp, uint32_t sbw, uint32_t spsm, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
extern int rt_log_once(const char *key, const char *fmt, ...);
static void transfer_begin(void) {
    if ((gs.trxdir & 3) == 1) {
        sRead.active = 1;
        sRead.sbp = gs.bitbltbuf & 0x3FFF;
        sRead.sbw = (gs.bitbltbuf >> 16) & 0x3F;
        sRead.spsm = (gs.bitbltbuf >> 24) & 0x3F;
        sRead.sx = gs.trxpos & 0x7FF;
        sRead.sy = (gs.trxpos >> 16) & 0x7FF;
        sRead.w = gs.trxreg & 0xFFF;
        sRead.h = (gs.trxreg >> 32) & 0xFFF;
        sRead.pos = 0;
        if (sGpu) {
            /* (the GPU's copy of the picture read, taken now, in draw order: gs.c answers the read with FB_MARKER words,
               which the GPU back end puts this copy in for when they are written back) */
            GsGpu_ReadBack(sRead.sbp, sRead.sbw, sRead.spsm, sRead.sx, sRead.sy, sRead.w, sRead.h);
            rt_log_once("gsread", "GS: picture read back from GS memory (%ux%u at page %04x): the GPU's copy is not read",
                        sRead.w, sRead.h, sRead.sbp);
        }
    }
    if ((gs.trxdir & 3) == 2) {   /* (local -> local: not done; logged) */
        char key[64];
        snprintf(key, sizeof key, "l2l%llx%llx%llx", (unsigned long long)gs.bitbltbuf, (unsigned long long)gs.trxpos,
                 (unsigned long long)gs.trxreg);
        rt_log_once(key, "GS: local -> local copy: sbp %04x sbw %u spsm %02x -> dbp %04x dbw %u dpsm %02x, from %u,%u to %u,%u size %ux%u",
                    (unsigned)(gs.bitbltbuf & 0x3FFF), (unsigned)((gs.bitbltbuf >> 16) & 0x3F), (unsigned)((gs.bitbltbuf >> 24) & 0x3F),
                    (unsigned)((gs.bitbltbuf >> 32) & 0x3FFF), (unsigned)((gs.bitbltbuf >> 48) & 0x3F), (unsigned)((gs.bitbltbuf >> 56) & 0x3F),
                    (unsigned)(gs.trxpos & 0x7FF), (unsigned)((gs.trxpos >> 16) & 0x7FF), (unsigned)((gs.trxpos >> 32) & 0x7FF),
                    (unsigned)((gs.trxpos >> 48) & 0x7FF), (unsigned)(gs.trxreg & 0xFFF), (unsigned)((gs.trxreg >> 32) & 0xFFF));
    }
    if (DUMPING && (gs.trxdir & 3) != 0) {
        fprintf(stderr, "  transfer dir %u: sbp %04x sbw %u spsm %02x -> dbp %04x dbw %u dpsm %02x, from %u,%u to %u,%u size %ux%u\n",
                (unsigned)(gs.trxdir & 3), (unsigned)(gs.bitbltbuf & 0x3FFF), (unsigned)((gs.bitbltbuf >> 16) & 0x3F),
                (unsigned)((gs.bitbltbuf >> 24) & 0x3F), (unsigned)((gs.bitbltbuf >> 32) & 0x3FFF), (unsigned)((gs.bitbltbuf >> 48) & 0x3F),
                (unsigned)((gs.bitbltbuf >> 56) & 0x3F), (unsigned)(gs.trxpos & 0x7FF), (unsigned)((gs.trxpos >> 16) & 0x7FF),
                (unsigned)((gs.trxpos >> 32) & 0x7FF), (unsigned)((gs.trxpos >> 48) & 0x7FF), (unsigned)(gs.trxreg & 0xFFF),
                (unsigned)((gs.trxreg >> 32) & 0xFFF));
    }
    if (sStaging && sStageLen) {
        /* the last upload did not finish: what came of it, as it is */
        pend_need_rect((gs.bitbltbuf >> 32) & 0x3FFF, (gs.bitbltbuf >> 48) & 0x3F, (gs.bitbltbuf >> 56) & 0x3F, gs.ty, gs.th);
        transfer_write(sStage, sStageLen);
        upload_record((gs.bitbltbuf >> 32) & 0x3FFF, (gs.bitbltbuf >> 48) & 0x3F, (gs.bitbltbuf >> 56) & 0x3F, gs.tx, gs.ty,
                      gs.tw, gs.th, 0, NULL);
    }
    sStaging = 0;
    gs.transfer = (gs.trxdir & 3) == 0; /* only host -> GS */
    gs.tx = (gs.trxpos >> 32) & 0x7FF;
    gs.ty = (gs.trxpos >> 48) & 0x7FF;
    gs.tw = gs.trxreg & 0xFFF;
    gs.th = (gs.trxreg >> 32) & 0xFFF;
    gs.tpos = 0;
    transfer_stage_begin();
    if (DUMPING) {
        fprintf(stderr, "  upload dbp %04x dbw %u psm %02x at %u,%u size %ux%u\n", (unsigned)((gs.bitbltbuf >> 32) & 0x3FFF),
                (unsigned)((gs.bitbltbuf >> 48) & 0x3F), (unsigned)((gs.bitbltbuf >> 56) & 0x3F), gs.tx, gs.ty, gs.tw, gs.th);
    }
}

extern void GsGpu_Transfer(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint8_t *src);
static void transfer_write(const uint8_t *p, uint32_t bytes) {
    uint32_t dbp = (gs.bitbltbuf >> 32) & 0x3FFF, dbw = (gs.bitbltbuf >> 48) & 0x3F, dpsm = (gs.bitbltbuf >> 56) & 0x3F;
    uint32_t bits, total, i;

    if (!gs.transfer || gs.tw == 0) {
        return;
    }
    /* A picture uploaded straight into a display buffer (the movies: page 0, 512 wide, the second buffer 448 lines
       down): the GPU back end has to copy it from GS memory into that buffer's texture at the end of the frame. */
    if (dbp == 0 && dbw == 8 && Gs_PsmBits(dpsm) == 32) {
        unsigned bit = gs.ty < 448 ? 1u : 2u;
        if (!(gGsFbUploads & bit) && sGpu) {
            GsGpu_FbUpload(bit == 2); /* its place among the frame's draws: after the clear, before a fade */
        }
        gGsFbUploads |= bit;
    }
    bits = (uint32_t)Gs_PsmBits(dpsm);
    total = gs.tw * gs.th;
    /* (the whole rectangle in this call: its pixels as they lie in p, row after row, for the GPU's copy below) */
    const uint8_t *whole = gs.tpos == 0 && (uint64_t)bytes * 8 >= (uint64_t)total * bits ? p : NULL;
    i = 0;
    if (whole && dpsm == 0x00 && sGpu && sUniKnown && !(gs.tx & 63) && !(gs.tw & 63) && !(gs.ty & 31) && !(gs.th & 31) &&
        dbw && !(dbp & 31) && gs.tx + gs.tw <= dbw * 64u) {
        /* (build 194: transfer_data_ saw every piece of it the one word: the pages filled, nothing read) */
        for (uint32_t py = gs.ty >> 5; py < (gs.ty + gs.th) >> 5; py++)
            for (uint32_t px = gs.tx >> 6; px < (gs.tx + gs.tw) >> 6; px++) {
                uint32_t *pg = &sVram[(((dbp + py * 32u * dbw) << 6) + (px << 11)) & 0xFFFFF];
                for (uint32_t w = 0; w < 2048; w++) pg[w] = sUniC;
            }
        gs.tpos = total;
        i = total;
    } else if (whole && dpsm == 0x00 && sGpu && !(gs.tx & 63) && !(gs.tw & 63) && !(gs.ty & 31) && !(gs.th & 31) && dbw &&
        !(dbp & 31) && gs.tx + gs.tw <= dbw * 64u) {
        /* One colour over whole pages (the stage intro's cross fade writes 512 x 448 of FB_MARKER, gs.c, back into
           070 every step, seven strips of 64 rows; build 169 read each pixel back again for the GPU's copy: the GS
           thread ~30 ms a step on the Vita through a dissolve): every word of each 8 KB page the same, whatever the
           swizzle, so the pages are filled as they lie. */
        uint32_t c0;
        memcpy(&c0, p, 4);
        uint32_t k = 1;
        for (; k < total; k++) {
            uint32_t c;
            memcpy(&c, p + 4u * k, 4);
            if (c != c0) break;
        }
        if (k == total) {
            for (uint32_t py = gs.ty >> 5; py < (gs.ty + gs.th) >> 5; py++)
                for (uint32_t px = gs.tx >> 6; px < (gs.tx + gs.tw) >> 6; px++) {
                    uint32_t *pg = &sVram[(((dbp + py * 32u * dbw) << 6) + (px << 11)) & 0xFFFFF];
                    for (uint32_t w = 0; w < 2048; w++) pg[w] = c0;
                }
            gs.tpos = total;
            i = total;
        }
    }
    /* The formats textures and palettes come in, a row at a time with the tables (the game uploads the stage's
       textures again and again in every frame: this loop was a quarter of the renderer's time). The same writes
       as vram_rw makes. */
    if (i < total && (dpsm == 0x00 || dpsm == 0x02 || dpsm == 0x0A || dpsm == 0x13 || dpsm == 0x14)) {
        uint32_t bw = dbw ? dbw : 1, count = bytes * 8 / bits;
        uint8_t *vram8 = (uint8_t *)sVram; /* (little-endian hosts only, as everything here) */
        uint16_t *vram16 = (uint16_t *)sVram;
        while (i < count && gs.tpos < total) {
            uint32_t col = gs.tpos % gs.tw, y = gs.ty + gs.tpos / gs.tw, x = gs.tx + col, run = gs.tw - col, j;
            if (run > count - i) {
                run = count - i;
            }
            if (dpsm == 0x13) {
                const uint16_t *in = sIn8[y & 63];
                uint32_t base = (dbp + (y >> 6) * 32 * (bw >> 1)) << 8;
                for (j = 0; j < run; j++, x++) {
                    vram8[(base + ((x >> 7) << 13) + in[x & 127]) & 0x3FFFFF] = p[i + j];
                }
            } else if (dpsm == 0x14) {
                const uint16_t *in = sIn4[y & 127];
                uint32_t base = (dbp + (y >> 7) * 32 * (bw >> 1)) << 9;
                for (j = 0; j < run; j++, x++) {
                    uint32_t a = base + ((x >> 7) << 14) + in[x & 127], k = i + j;
                    uint8_t *b = &vram8[(a >> 1) & 0x3FFFFF];
                    uint32_t c = (p[k >> 1] >> ((k & 1) * 4)) & 15;
                    *b = (a & 1) ? (uint8_t)((*b & 0x0F) | c << 4) : (uint8_t)((*b & 0xF0) | c);
                }
            } else if (dpsm == 0x00) {
                const uint16_t *in = sIn32[y & 31];
                uint32_t base = (dbp + (y >> 5) * 32 * bw) << 6;
                for (j = 0; j < run; j++, x++) {
                    memcpy(&sVram[(base + ((x >> 6) << 11) + in[x & 63]) & 0xFFFFF], &p[(i + j) * 4], 4);
                }
            } else {
                const uint16_t *in = sIn16[dpsm == 0x0A][y & 63];
                uint32_t base = (dbp + (y >> 6) * 32 * bw) << 7;
                for (j = 0; j < run; j++, x++) {
                    memcpy(&vram16[(base + ((x >> 6) << 12) + in[x & 63]) & 0x1FFFFF], &p[(i + j) * 2], 2);
                }
            }
            i += run;
            gs.tpos += run;
        }
    }
    for (; i * bits < bytes * 8 && gs.tpos < total; gs.tpos++, i++) {
        uint32_t x = gs.tx + gs.tpos % gs.tw, y = gs.ty + gs.tpos / gs.tw, c;

        switch (bits) {
        case 32: c = p[i * 4] | p[i * 4 + 1] << 8 | p[i * 4 + 2] << 16 | (uint32_t)p[i * 4 + 3] << 24; break;
        case 24: c = p[i * 3] | p[i * 3 + 1] << 8 | p[i * 3 + 2] << 16; break;
        case 16: c = p[i * 2] | p[i * 2 + 1] << 8; break;
        case 8: c = p[i]; break;
        default: c = (p[i / 2] >> ((i & 1) * 4)) & 15; break;
        }
        vram_rw(dbp, dbw, dpsm, x, y, 1, c);
    }
    if (sGpu && gs.tpos >= total) {
        extern int g_xfer_solid;
        extern uint32_t g_xfer_solid_c;
        g_xfer_solid = sUniKnown && whole && dpsm == 0x00;   /* (one colour all over: GsGpu_Transfer reads nothing) */
        g_xfer_solid_c = sUniC;
        GsGpu_Transfer(dbp, dbw, dpsm, gs.tx, gs.ty, gs.tw, gs.th, whole);
        g_xfer_solid = 0;
    }
    /* which pages changed: every page the rectangle can touch (pages are 8 KB = 32 blocks) */
    {
        uint32_t rowbytes = (dbw ? dbw : 1) * 64 * bits / 8, first = dbp / 32 + (gs.ty * rowbytes) / 8192;
        uint32_t last = dbp / 32 + ((gs.ty + gs.th) * rowbytes + 8191) / 8192;
        for (i = first; i <= last; i++) {
            gGsPageGen[i & 511]++;
        }
        gGsStateSerial++;
        gGsUploadSeq++;
    }
}

/* ---- Uploads the game repeats: it sends many textures again in every frame. An upload is collected whole, and
   when it brings the same bytes to the same place as last time and nothing has written there since (the pages'
   generations are what they were after that upload), GS memory already holds them: nothing is written, nothing
   changes, and the GPU back end keeps its decoded textures. ---- */
static uint32_t sStageCap, sStageTotal;
static uint8_t *sStageBuf;
static int sStageInPool;          /* sStage is the pool's bytes at sStageOff */
static uint32_t sStageOff;
static uint32_t sStagePieces;
static int sStageDeferrable;       /* the upload being collected can be deferred (format, not into a target) */
static int sStageDirect;           /* sStage is the GIF packet's own bytes (the upload came whole) */
static void stage_alloc(void);
static struct { uint64_t key, hash; uint32_t gens; } sUpSeen[512];
unsigned gGsUploadsSkipped, gGsUploadsWritten;
uint64_t gGsUploadBytes;
extern int GsGpu_TargetAt(uint32_t dbp);

/* The hash that knows an upload by its bytes: eight 32-bit lanes, each (lane ^ word) * odd constant (a bijection,
   so a difference in one word always shows), folded into 64 bits at the end. Lanes of 32 bits so that the Vita's
   NEON does 32 bytes in four instructions (64-bit multiplies cost several each on its 32-bit cores). Computed as the
   bytes come in (stage_hash_more after each piece, while the piece is still in the cache). */
static const uint32_t kHashK[8] = {0x9E3779B1u, 0x85EBCA77u, 0xC2B2AE3Du, 0x27D4EB2Fu,
                                   0x165667B1u, 0xD3A2646Du, 0xFD7046C5u, 0xB55A4F09u};
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
/* (with the cache lines asked for well ahead: the Vita's cores do not prefetch, and waiting for each line from
   memory in turn hashed at 50 MB/s, the title screen's 33 MB/s of repeated textures taking most of the GS thread) */
static void hash_blocks(uint32_t l[8], const uint8_t *p, uint32_t nblk) {
    uint32x4_t a = vld1q_u32(l), b = vld1q_u32(l + 4);
    const uint32x4_t ka = vld1q_u32(kHashK), kb = vld1q_u32(kHashK + 4);
    for (uint32_t k = 0; k < 24 && k < nblk; k++)
        __builtin_prefetch(p + k * 32);
    for (uint32_t i = 0; i < nblk; i++, p += 32) {
        __builtin_prefetch(p + 768);
        a = vmulq_u32(veorq_u32(a, vreinterpretq_u32_u8(vld1q_u8(p))), ka);
        b = vmulq_u32(veorq_u32(b, vreinterpretq_u32_u8(vld1q_u8(p + 16))), kb);
    }
    vst1q_u32(l, a);
    vst1q_u32(l + 4, b);
}
#else
static void hash_blocks(uint32_t l[8], const uint8_t *p, uint32_t nblk) {
    for (uint32_t i = 0; i < nblk; i++, p += 32) {
        uint32_t w[8];
        memcpy(w, p, 32);
        for (int j = 0; j < 8; j++)
            l[j] = (l[j] ^ w[j]) * kHashK[j];
    }
}
#endif
static uint64_t hash_end(const uint32_t l[8], const uint8_t *tail, uint32_t ntail, uint32_t n) {
    uint64_t h = 0x9E3779B97F4A7C15ull;
    for (int j = 0; j < 8; j++)
        h = (h ^ l[j]) * 0xC2B2AE3D27D4EB4Full;
    for (uint32_t i = 0; i < ntail; i++)
        h = (h ^ tail[i]) * 1099511628211ull;
    h ^= n;
    return h ^ (h >> 29);
}
static void hash_init(uint32_t l[8]) {
    for (int j = 0; j < 8; j++)
        l[j] = 0x811C9DC5u + (uint32_t)j * 0x01000193u;
}
static uint32_t sHl[8];
static uint32_t sHashPos;
static void stage_hash_begin(void) {
    hash_init(sHl);
    sHashPos = 0;
}
/* A big picture uploaded whole from where it lies (the start screen sends its 1.5 MB of pictures again every frame,
   the same bytes: hashing them all was a fifth of the GS thread there, read back from main memory): one 32-byte
   block in four hashed (a quarter of the cache lines read; a picture that changes, changes more than that misses).
   IW_HASH_FULL=1: all of them. */
#define SPARSE_MIN (256u << 10)
static int sHashSparse;
static void stage_hash_more(void) {
    if (sStageToTarget)
        return;   /* (build 194: a target's upload is written as it comes, its hash never asked for) */
    uint32_t nb = (sStageLen - sHashPos) / 32;
    if (sHashPos == 0) {
        static int full = -1;
        if (full < 0) full = getenv("IW_HASH_FULL") != NULL;
        sHashSparse = !full && sStageDirect && sStageTotal >= SPARSE_MIN && sStageLen == sStageTotal;
    }
    if (sHashSparse) {
        for (uint32_t b = 0; b + 4 <= nb; b += 4)
            hash_blocks(sHl, sStage + sHashPos + b * 32, 1);
        nb &= ~3u;
    } else {
        hash_blocks(sHl, sStage + sHashPos, nb);
    }
    sHashPos += nb * 32;
}
static void stage_hash_reset_to(const uint8_t *p, uint32_t n) {   /* (the bytes changed in place: hashed again from the start) */
    (void)p;
    (void)n;
    hash_init(sHl);
    sHashPos = 0;
}
static uint64_t stage_hash_end(void) {
    stage_hash_more();
    uint64_t h = hash_end(sHl, sStage + sHashPos, sStageLen - sHashPos, sStageLen);
    return sHashSparse ? h ^ 0x5350415253450000ull : h;   /* (never equal to a whole one's) */
}

/* (the same, all at once: for checking) */
static uint64_t bytes_hash(const uint8_t *p, uint32_t n) {
    uint32_t l[8];
    hash_init(l);
    hash_blocks(l, p, n / 32);
    return hash_end(l, p + (n & ~31u), n & 31u, n);
}
uint64_t Gs_BytesHash(const uint8_t *p, uint32_t n) { return bytes_hash(p, n); }

static uint32_t upload_gens(uint32_t dbp, uint32_t dbw, uint32_t bits, uint32_t ty, uint32_t th) {
    uint32_t rowbytes = (dbw ? dbw : 1) * 64 * bits / 8, first = dbp / 32 + (ty * rowbytes) / 8192;
    uint32_t last = dbp / 32 + ((ty + th) * rowbytes + 8191) / 8192, sum = 0;
    for (uint32_t i = first; i <= last; i++)
        sum = sum * 31 + gGsPageGen[i & 511];
    return sum;
}

/* ---- Which upload each 256-byte block of GS memory last came from, so that a texture can be known by the
   upload that made it (its bytes' hash) instead of by decoding or hashing GS memory: the game sends many textures
   again every frame, several into the same place in turn. ---- */
/* ---- Deferred uploads. Textures are known by what the uploads put into their blocks (sBlockId), so GS memory
   itself is only read when a texture is new (decoded) or not known that way (hashed), and for palettes. An upload
   of a format the block tables follow is therefore kept in a pool and written into GS memory only when something
   reads one of its blocks; one that later uploads cover completely is never written at all. Each block is written
   from the upload that owns it now (sBlockWriter), so the order they are written in does not matter. ---- */
struct Pend { uint32_t seq, off, len, dbp, dbw, dpsm, tx, ty, tw, th, owned; uint8_t pending, shared; };
#define PEND_N 4096
static Pend sPend[PEND_N];
#define POOL_BYTES (8u << 20)
static uint8_t *sPool;
static uint32_t sPoolHead, sPoolTail;   /* bytes allocated / freed, counting on */
static uint32_t sPendLo = 1;            /* the oldest upload whose pool bytes may still be needed */
static uint32_t sUpSeqN = 1;
unsigned gGsUploadsDeferred, gGsUploadsMaterialized;

static Pend *pend_of(uint32_t seq) {
    Pend *e = &sPend[seq % PEND_N];
    return (seq && e->seq == seq && e->pending) ? e : NULL;
}

/* the upload's pixels in the blocks it still owns, into GS memory */
static void pend_write(Pend *e) {
    uint8_t where = g_gs_where;
    g_gs_where = GSW_PEND;
    const uint8_t *p = sPool + (e->off % POOL_BYTES);
    uint8_t *vram8 = (uint8_t *)sVram;
    uint32_t bw = e->dbw ? e->dbw : 1, seq = e->seq;
    for (uint32_t r = 0; r < e->th; r++) {
        uint32_t y = e->ty + r;
        if (e->dpsm == 0x13) {
            const uint16_t *in = sIn8[y & 63];
            uint32_t base = (e->dbp + (y >> 6) * 32 * (bw >> 1)) << 8;
            const uint8_t *src = p + r * e->tw;
            for (uint32_t c = 0; c < e->tw; c++) {
                uint32_t x = e->tx + c, a = (base + ((x >> 7) << 13) + in[x & 127]) & 0x3FFFFF;
                if (sBlockWriter[a >> 8] == seq) vram8[a] = src[c];
            }
        } else if (e->dpsm == 0x14) {
            const uint16_t *in = sIn4[y & 127];
            uint32_t base = (e->dbp + (y >> 7) * 32 * (bw >> 1)) << 9;
            for (uint32_t c = 0; c < e->tw; c++) {
                uint32_t x = e->tx + c, a = base + ((x >> 7) << 14) + in[x & 127], k = r * e->tw + c;
                uint32_t byte = (a >> 1) & 0x3FFFFF;
                if (sBlockWriter[byte >> 8] != seq) continue;
                uint8_t *b = &vram8[byte];
                uint32_t v = (p[k >> 1] >> ((k & 1) * 4)) & 15;
                *b = (a & 1) ? (uint8_t)((*b & 0x0F) | v << 4) : (uint8_t)((*b & 0xF0) | v);
            }
        } else {   /* 0x00 */
            const uint16_t *in = sIn32[y & 31];
            uint32_t base = (e->dbp + (y >> 5) * 32 * bw) << 6;
            const uint8_t *src = p + r * e->tw * 4;
            for (uint32_t c = 0; c < e->tw; c++) {
                uint32_t x = e->tx + c, wi = (base + ((x >> 6) << 11) + in[x & 63]) & 0xFFFFF;
                if (sBlockWriter[wi >> 6] == seq) memcpy(&sVram[wi], src + c * 4, 4);
            }
        }
    }
    e->pending = 0;
    e->owned = 0;
    gGsUploadsMaterialized++;
    g_gs_where = where;
}

/* GS memory in these pages is about to be read (or written by something else): the uploads that own blocks there */
static void pend_need_pages(uint32_t first, uint32_t n) {
    if (n > 512) n = 512;
    for (uint32_t k = 0; k < n; k++) {
        const uint32_t *w = &sBlockWriter[((first + k) & 511) * 32];
        for (int b = 0; b < 32; b++) {
            Pend *e = pend_of(w[b]);
            if (e) pend_write(e);
        }
    }
}
static void pend_need_all(void) {
    for (uint32_t seq = sPendLo; seq <= sUpSeqN; seq++) {
        Pend *e = pend_of(seq);
        if (e) {
            if (e->owned) pend_write(e);
            else e->pending = 0;
        }
    }
}
static void pend_need_rect(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t y, uint32_t h) {
    uint32_t bits = (uint32_t)Gs_PsmBits(dpsm);
    if (bits == 24) bits = 32;   /* (24 bits a pixel kept in 32: the pages laid out as 32's) */
    uint32_t rowbytes = (dbw ? dbw : 1) * 64 * bits / 8;
    uint32_t first = dbp / 32 + (y * rowbytes) / 8192, last = dbp / 32 + ((y + h) * rowbytes + 8191) / 8192;
    pend_need_pages(first, last - first + 1);
}

/* (rect_blocks' runs) k blocks the upload old owned are another's now (as k block_owner calls' first half) */
static inline void block_owner_drop(uint32_t old, uint32_t k) {
    Pend *o = pend_of(old);
    if (o && o->owned) {
        o->owned = o->owned > k ? o->owned - k : 0;
        if (!o->owned)
            o->pending = 0;   /* covered completely by later uploads: never written */
    }
}
static int s_rb_fast = 1, s_rb_check;
/* a block changes hands: the upload that owned it owns one fewer */
static inline void block_owner(uint32_t blk, uint32_t seq) {
    uint32_t old = sBlockWriter[blk];
    if (old != seq) {
        Pend *o = pend_of(old);
        if (o && o->owned && --o->owned == 0)
            o->pending = 0;   /* covered completely by later uploads: never written */
        Pend *n = pend_of(seq);
        if (n)
            n->owned++;
    }
    sBlockWriter[blk] = seq;
}

/* ---- Uploads of bytes already in the pool share them: the game sends the same few dozen textures again every
   frame (the title screen: 36 a frame, 1.5 MB, every one a repeat), in turn into the same places. An upload that
   came whole in one GIF packet is hashed where it lies; when the same bytes are in the pool from an upload still
   ahead of the pool's tail, it points at them instead of copying them (a "shared" upload). A shared upload's bytes
   are older than the uploads after it, so when the tail passes them it is written into GS memory then (while they
   are still there), before any newer upload can reuse their room. ---- */
#define DEDUP_N 2048
static struct { uint64_t h; uint32_t off, len; } sDedup[DEDUP_N];
static uint32_t sShared[PEND_N], sSharedN;
unsigned gGsUploadsShared;
uint64_t gGsUploadCopied;
static int dedup_find(uint64_t h, uint32_t len, uint32_t *off) {
    uint32_t k = (uint32_t)(h * 0x9E3779B97F4A7C15ull >> 53) % DEDUP_N;
    if (sDedup[k].h != h || sDedup[k].len != len)
        return 0;
    uint32_t o = sDedup[k].off;
    if ((int32_t)(o - sPoolTail) < 0 || (int32_t)(sPoolHead - (o + len)) < 0)
        return 0;   /* (its room went back to the pool) */
    *off = o;
    return 1;
}
static void dedup_put(uint64_t h, uint32_t len, uint32_t off) {
    uint32_t k = (uint32_t)(h * 0x9E3779B97F4A7C15ull >> 53) % DEDUP_N;
    sDedup[k].h = h;
    sDedup[k].len = len;
    sDedup[k].off = off;
}
/* shared uploads whose bytes the tail has passed: written now */
static void shared_check(void) {
    uint32_t j = 0;
    for (uint32_t i = 0; i < sSharedN; i++) {
        Pend *e = pend_of(sShared[i]);
        if (!e)
            continue;
        if ((int32_t)(e->off - sPoolTail) < 0) {
            if (e->owned) pend_write(e);
            e->pending = 0;
            continue;
        }
        sShared[j++] = sShared[i];
    }
    sSharedN = j;
}
static void shared_track(uint32_t seq) {
    if (sSharedN == PEND_N)
        shared_check();
    if (sSharedN < PEND_N)
        sShared[sSharedN++] = seq;
}

/* room in the pool: the oldest uploads give theirs back (written first when they still own blocks) */
static int pool_alloc(uint32_t len, uint32_t *off) {
    if (!sPool) {
        sPool = malloc(POOL_BYTES);
        if (!sPool) return 0;
    }
    if (len > POOL_BYTES / 4) return 0;
    uint32_t pos = sPoolHead % POOL_BYTES, pad = pos + len > POOL_BYTES ? POOL_BYTES - pos : 0;
    while (sPoolHead + pad + len - sPoolTail > POOL_BYTES) {
        if (sPendLo > sUpSeqN) { sPoolTail = sPoolHead; break; }
        Pend *e = &sPend[sPendLo % PEND_N];
        if (e->seq == sPendLo) {
            if (e->pending && e->owned) pend_write(e);
            e->pending = 0;
            if (e->len && e->off + e->len - sPoolTail <= POOL_BYTES * 2u)
                sPoolTail = e->off + e->len;
        }
        sPendLo++;
    }
    sPoolHead += pad;
    *off = sPoolHead;
    sPoolHead += len;
    if (sSharedN)
        shared_check();   /* (before the caller writes into the new room) */
    return 1;
}

typedef struct { uint32_t seq, dbp, dbw, dpsm, x, y, w, h; uint64_t hash; } UpRec;
#define UPLOG 2048
static UpRec sUpLog[UPLOG];
static struct { uint32_t seq; uint16_t fmt, w, h; } sCorner[16384];   /* (by block: the picture uploaded from its corner there) */
/* sBlockId: what each block holds: (upload bytes' hash, upload geometry); 0: unknown */

uint32_t gGsIdFailX, gGsIdFailY, gGsIdFailBlk;   /* (debugging: where a texture stopped being known) */
/* the blocks a rectangle of a buffer covers (32-bit layouts, 8-bit, 4-bit): marked with an id, or the ids folded */
extern void rt_log(const char *fmt, ...);
static int rect_blocks(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h,
                       uint32_t seq, uint64_t mark, uint64_t *fold) {
    uint32_t bwpx, bhpx;
    if (psm == 0x00 || psm == 0x01 || psm == 0x1B || psm == 0x24 || psm == 0x2C) { bwpx = 8; bhpx = 8; psm = 0x00; }
    else if (psm == 0x13) { bwpx = 16; bhpx = 16; }
    else if (psm == 0x14) { bwpx = 32; bhpx = 16; }
    else return 0;
    if (w == 0 || h == 0) return 0;
    const uint8_t *base = (const uint8_t *)sVram;
    uint64_t f = 0, last = 0;
    if (fold && s_rb_fast) {   /* (folding: Gs_TextureIdentity, each texture a draw state reads; the block numbers here) */
        uint32_t bw1 = bw ? bw : 1;
        for (uint32_t y = y0 & ~(bhpx - 1); y < y0 + h; y += bhpx) {
            uint32_t rowbase;
            if (psm == 0x13) rowbase = bp + ((y >> 1) & ~0x1Fu) * (bw1 >> 1);
            else if (psm == 0x14) rowbase = bp + ((y >> 2) & ~0x1Fu) * (bw1 >> 1);
            else rowbase = bp + (y & ~0x1Fu) * bw1;
            for (uint32_t x = x0 & ~(bwpx - 1); x < x0 + w; x += bwpx) {
                uint32_t bn;
                if (psm == 0x13) bn = rowbase + ((x >> 2) & ~0x1Fu) + kBlock32[(y >> 4) & 3][(x >> 4) & 7];
                else if (psm == 0x14) bn = rowbase + ((x >> 2) & ~0x1Fu) + kBlock16[(y >> 4) & 7][(x >> 5) & 3];
                else bn = rowbase + ((x >> 1) & ~0x1Fu) + kBlock32[(y >> 3) & 3][(x >> 3) & 7];
                uint64_t id = sBlockId[bn & 0x3FFF];
                if (!id) { gGsIdFailX = x; gGsIdFailY = y; gGsIdFailBlk = bn & 0x3FFF; return 0; }
                if (id != last) { f = (f ^ id) * 0x9E3779B97F4A7C15ull; last = id; }
            }
        }
        *fold = f;
#ifdef IW_PC_DEBUG
        if (s_rb_check) {   /* (PC: the old walk's answer) */
            uint64_t f2 = 0;
            s_rb_fast = 0;
            int r2 = rect_blocks(bp, bw, psm, x0, y0, w, h, seq, mark, &f2);
            s_rb_fast = 1;
            if (r2 != 1 || f2 != f) {
                rt_log("rect_blocks fold check: %d %016llx against %016llx (bp %04x bw %u psm %02x %ux%u)", r2,
                       (unsigned long long)f2, (unsigned long long)f, bp, bw, psm, w, h);
            }
        }
#endif
        return 1;
    }
    if (!fold && s_rb_fast) {
        /* (marking, the GS thread's every upload: the block numbers worked out here, a run of blocks that change
           hands from the same upload counted down at once; 600x450 8-bit pictures, 1100 blocks each, came several
           times a picture in stage select, each block's owner looked up in the uploads' table. IW_RB_FAST=0: as
           before; IW_RB_CHECK=1 (PC): the block numbers compared) */
        Pend *n = pend_of(seq);
        uint32_t nk = 0, run_old = 0, run_k = 0, bw1 = bw ? bw : 1;
        for (uint32_t y = y0 & ~(bhpx - 1); y < y0 + h; y += bhpx) {
            uint32_t rowbase;
            if (psm == 0x13) rowbase = bp + ((y >> 1) & ~0x1Fu) * (bw1 >> 1);
            else if (psm == 0x14) rowbase = bp + ((y >> 2) & ~0x1Fu) * (bw1 >> 1);
            else rowbase = bp + (y & ~0x1Fu) * bw1;
            for (uint32_t x = x0 & ~(bwpx - 1); x < x0 + w; x += bwpx) {
                uint32_t bn;
                if (psm == 0x13) bn = rowbase + ((x >> 2) & ~0x1Fu) + kBlock32[(y >> 4) & 3][(x >> 4) & 7];
                else if (psm == 0x14) bn = rowbase + ((x >> 2) & ~0x1Fu) + kBlock16[(y >> 4) & 7][(x >> 5) & 3];
                else bn = rowbase + ((x >> 1) & ~0x1Fu) + kBlock32[(y >> 3) & 3][(x >> 3) & 7];
                uint32_t blk = bn & 0x3FFF;
#ifdef IW_PC_DEBUG
                if (s_rb_check && blk != ((uint32_t)((Gs_BlockPtr(bp, bw, psm, x, y) - base) >> 8) & 0x3FFF)) {
                    rt_log("rect_blocks check: block %04x against %04x (bp %04x bw %u psm %02x at %u,%u)", blk,
                           (uint32_t)((Gs_BlockPtr(bp, bw, psm, x, y) - base) >> 8) & 0x3FFF, bp, bw, psm, x, y);
                }
#endif
                uint64_t id = mark + (uint64_t)((blk - bp) & 0x3FFF) * 0x9E3779B97F4A7C15ull;
                uint32_t old = sBlockWriter[blk];
                if (old != seq) {
                    if (old != run_old) {
                        if (run_k) block_owner_drop(run_old, run_k);
                        run_old = old;
                        run_k = 0;
                    }
                    run_k++;
                    nk++;
                    sBlockWriter[blk] = seq;
                }
                sBlockId[blk] = id ? id : 1;
            }
        }
        if (run_k) block_owner_drop(run_old, run_k);
        if (n) n->owned += nk;
        return 1;
    }
    for (uint32_t y = y0 & ~(bhpx - 1); y < y0 + h; y += bhpx)
        for (uint32_t x = x0 & ~(bwpx - 1); x < x0 + w; x += bwpx) {
            uint32_t blk = (uint32_t)((Gs_BlockPtr(bp, bw, psm, x, y) - base) >> 8) & 0x3FFF;
            if (fold) {
                uint64_t id = sBlockId[blk];
                if (!id) { gGsIdFailX = x; gGsIdFailY = y; gGsIdFailBlk = blk; return 0; }
                if (id != last) { f = (f ^ id) * 0x9E3779B97F4A7C15ull; last = id; }
            } else {
                /* the block's place in the upload, not its address: the same picture uploaded elsewhere (the game
                   moves its textures and palettes around from frame to frame) is the same blocks */
                uint64_t id = mark + (uint64_t)((blk - bp) & 0x3FFF) * 0x9E3779B97F4A7C15ull;
                block_owner(blk, seq);
                sBlockId[blk] = id ? id : 1;
            }
        }
    if (fold) *fold = f;
    return 1;
}

/* every block of the rectangle holds something no upload is known to have put there (32-bit layouts only) */
static int rect_unknown(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h) {
    if (!(psm == 0x00 || psm == 0x01 || psm == 0x1B || psm == 0x24 || psm == 0x2C) || w == 0 || h == 0)
        return 0;
    const uint8_t *base = (const uint8_t *)sVram;
    for (uint32_t y = y0 & ~7u; y < y0 + h; y += 8)
        for (uint32_t x = x0 & ~7u; x < x0 + w; x += 8)
            if (sBlockId[(uint32_t)((Gs_BlockPtr(bp, bw, 0x00, x, y) - base) >> 8) & 0x3FFF])
                return 0;
    return 1;
}

/* an upload went into GS memory (or into the pool: pend): its blocks are now its (hash 0: not known). 1: tracked */
static int upload_record(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint64_t hash,
                         const Pend *pend) {
    static int rb_init;
    if (!rb_init) {
        rb_init = 1;
        s_rb_fast = !(getenv("IW_RB_FAST") && atoi(getenv("IW_RB_FAST")) == 0);
#ifdef IW_PC_DEBUG
        s_rb_check = getenv("IW_RB_CHECK") != NULL;
#endif
    }
    uint32_t seq = ++sUpSeqN;
    Pend *slot = &sPend[seq % PEND_N];
    if (slot->pending && slot->owned)
        pend_write(slot);   /* (an upload from 4096 uploads ago, still not written) */
    if (pend) {
        *slot = *pend;
        slot->seq = seq;
        slot->owned = 0;
        slot->pending = 1;
    } else {
        memset(slot, 0, sizeof *slot);
        slot->seq = seq;
        slot->off = sPoolHead;
    }
    uint64_t id = 0;
    if (hash) {
        id = (hash ^ ((uint64_t)dbw << 14 | (uint64_t)dpsm << 20 | (uint64_t)x << 26 | (uint64_t)y << 37)) *
             0xC2B2AE3D27D4EB4Full;   /* (not dbp: see rect_blocks) */
        id ^= ((uint64_t)w << 32 | h) * 0x165667B19E3779F9ull;
        if (!id) id = 1;
    }
    if (!id || !rect_blocks(dbp, dbw, dpsm, x, y, w, h, seq, id, NULL)) {
        /* not known, or a format this does not follow: the pages it touched are unknown */
        slot->pending = 0;
        uint32_t bits = (uint32_t)Gs_PsmBits(dpsm), rowbytes = (dbw ? dbw : 1) * 64 * bits / 8;
        uint32_t first = dbp / 32 + (y * rowbytes) / 8192, last = dbp / 32 + ((y + h) * rowbytes + 8191) / 8192;
        for (uint32_t pg = first; pg <= last; pg++) {
            for (int b = 0; b < 32; b++)
                block_owner((pg & 511) * 32 + (uint32_t)b, 0);
            memset(&sBlockId[(pg & 511) * 32], 0, 32 * sizeof(uint64_t));
        }
        return 0;
    }
    UpRec *r = &sUpLog[seq % UPLOG];
    r->seq = seq; r->dbp = dbp; r->dbw = dbw; r->dpsm = dpsm; r->x = x; r->y = y; r->w = w; r->h = h; r->hash = hash;
    if (x == 0 && y == 0) {   /* (a picture from its corner: its size kept by its first block, for as long as that block is its) */
        uint32_t b = dbp & 0x3FFF;
        sCorner[b].seq = seq;
        sCorner[b].fmt = (uint16_t)(dbw | dpsm << 8);
        sCorner[b].w = (uint16_t)w;
        sCorner[b].h = (uint16_t)h;
    }
    return 1;
}

/* the texture TEX0 describes, known by what the uploads put into its blocks (and its palette's): 0 when a block
   it reads holds something not known that way */
void Gs_IdentityExplain(uint64_t t0) {
    uint32_t tbp = t0 & 0x3FFF;
    uint32_t seq = sBlockWriter[tbp & 0x3FFF];
    const UpRec *r = &sUpLog[seq % UPLOG];
    rt_log("  identity: failed at %u,%u (block %04x, owner %u); first block owner %u%s: dbp %04x dbw %u psm %02x at %u,%u %ux%u",
           gGsIdFailX, gGsIdFailY, gGsIdFailBlk, sBlockWriter[gGsIdFailBlk], seq, r->seq == seq ? "" : " (gone)", r->dbp, r->dbw,
           r->dpsm, r->x, r->y, r->w, r->h);
}
uint64_t Gs_TextureIdentity(uint64_t t0, uint64_t texa) {
    uint32_t tbp = t0 & 0x3FFF, tbw = (t0 >> 14) & 0x3F, psm = (t0 >> 20) & 0x3F;
    uint32_t tw = 1u << ((t0 >> 26) & 15), th = 1u << ((t0 >> 30) & 15), cbp = (t0 >> 37) & 0x3FFF, cpsm = (t0 >> 51) & 15;
    if (tw > 1024) tw = 1024;
    if (th > 1024) th = 1024;
    /* a texture larger than the picture uploaded into it (powers of two): only the picture's part is read */
    uint32_t seq = sBlockWriter[tbp & 0x3FFF];
    const UpRec *r = &sUpLog[seq % UPLOG];
    uint32_t w = tw, h = th;
    /* (only when that upload is the picture, not one piece of it: a movie frame comes as 896 16x16 uploads, and
       knowing it by its corner alone found an old frame whenever the corner had not changed) */
    if (seq && r->seq == seq && r->dbp == tbp && r->dbw == tbw && r->dpsm == psm && r->x == 0 && r->y == 0 &&
        (uint64_t)r->w * r->h * 4 >= (uint64_t)tw * th) {
        if (r->w < w) w = r->w;
        if (r->h < h) h = r->h;
    }
    uint64_t id;
    if (!rect_blocks(tbp, tbw, psm, 0, 0, w, h, 0, 0, &id)) {
        /* known down to some row and never written below it (a 512x448 movie frame in a 512x512 texture, uploaded
           in pieces): known by its upper part, the rows a picture of that size draws from */
        uint32_t fy = gGsIdFailY;
        if (gGsIdFailX != 0 || fy < h / 2 || !rect_unknown(tbp, tbw, psm, 0, fy, w, h - fy) ||
            !rect_blocks(tbp, tbw, psm, 0, 0, w, fy, 0, 0, &id))
            return 0;
        h = fy;
    }
    id = (id ^ ((uint64_t)w << 32 | h)) * 0x9E3779B97F4A7C15ull;
    if (Gs_PsmBits(psm) <= 8) {
        uint32_t cw = Gs_PsmBits(psm) == 8 ? 16 : 8, ch = Gs_PsmBits(psm) == 8 ? 16 : 2;
        uint64_t cid;
        if (cpsm != 0 || !rect_blocks(cbp, 1, 0x00, 0, 0, cw, ch, 0, 0, &cid)) return 0;
        id = (id ^ cid) * 1099511628211ull;
    }
    (void)texa;
    id <<= 1;   /* even: never the same as the GPU back end's hash of GS memory (odd) */
    return id ? id : 2;
}

/* the hash of the upload TEX0's picture came from whole (as gs_core.c had it after upload_replace.c: the changed
   picture's), 0 when not one upload's (the GPU back end: the Options' Vita picture, moved where drawn) */
/* the size of the picture TEX0's texture came from, when one upload put it at the texture's corner whole (0: not
   known; the GPU back end's boxes take in a picture's own edge texels only) */
int Gs_TextureUploadSize(uint64_t t0, uint32_t *w, uint32_t *h) {
    uint32_t tbp = t0 & 0x3FFF, tbw = (t0 >> 14) & 0x3F, psm = (t0 >> 20) & 0x3F;
    uint32_t seq = sBlockWriter[tbp & 0x3FFF];
    /* (by the corner block's own record: the upload log is a ring of 2048, and a picture uploaded again and again
       the same is skipped (same_as_before), its first upload long out of the ring when its texture is made again) */
    if (seq && sCorner[tbp].seq == seq && sCorner[tbp].fmt == (uint16_t)(tbw | psm << 8)) {
        *w = sCorner[tbp].w;
        *h = sCorner[tbp].h;
        return 1;
    }
    *w = *h = 0;
    return 0;
}
uint64_t Gs_TextureUploadHash(uint64_t t0) {
    uint32_t tbp = t0 & 0x3FFF, tbw = (t0 >> 14) & 0x3F, psm = (t0 >> 20) & 0x3F;
    uint32_t seq = sBlockWriter[tbp & 0x3FFF];
    const UpRec *r = &sUpLog[seq % UPLOG];
    if (seq && r->seq == seq && r->dbp == tbp && r->dbw == tbw && r->dpsm == psm && r->x == 0 && r->y == 0)
        return r->hash;
    return 0;
}

/* this upload (bytes hash h) is what the blocks it covers already hold: they all still belong to one earlier upload
   of the same place, size and bytes */
static int same_as_before(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h,
                          uint64_t hash) {
    uint32_t bwpx, bhpx, psm = dpsm;
    if (dpsm == 0x00) { bwpx = 8; bhpx = 8; }
    else if (dpsm == 0x13) { bwpx = 16; bhpx = 16; }
    else if (dpsm == 0x14) { bwpx = 32; bhpx = 16; }
    else return 0;
    if (w == 0 || h == 0) return 0;
    const uint8_t *base = (const uint8_t *)sVram;
    uint32_t blk0 = (uint32_t)((Gs_BlockPtr(dbp, dbw, psm, x0, y0) - base) >> 8) & 0x3FFF;
    uint32_t seq = sBlockWriter[blk0];
    if (!seq) return 0;
    const UpRec *r = &sUpLog[seq % UPLOG];
    if (r->seq != seq || r->hash != hash || r->dbp != dbp || r->dbw != dbw || r->dpsm != dpsm || r->x != x0 ||
        r->y != y0 || r->w != w || r->h != h)
        return 0;
    for (uint32_t y = y0 & ~(bhpx - 1); y < y0 + h; y += bhpx)
        for (uint32_t x = x0 & ~(bwpx - 1); x < x0 + w; x += bwpx)
            if (sBlockWriter[(uint32_t)((Gs_BlockPtr(dbp, dbw, psm, x, y) - base) >> 8) & 0x3FFF] != seq)
                return 0;
    return 1;
}

/* ---- Uploads the draw thread sends as tokens (gs.c's gs_stage_gif): a picture the game uploads again and again from
   where it lies in its memory (the start screen: 2 MB a frame, every one a repeat) is hashed there by the draw
   thread, and when it sent the same bytes lately it sends only the hash: the bytes it sent the first time are still
   in the pool, where that upload left them (with the hash the GS thread knew them by). The first time, a hint goes
   ahead of the bytes so that what the upload becomes is remembered under the draw thread's hash. A token whose bytes
   are not in the pool any more (or that comes out of step) is read from the game's memory as a whole upload. ---- */
#define TOK_N 4096
static struct { uint64_t th, hgs; uint32_t len, off; } sTok[TOK_N];
static uint64_t sTokHintH;
static uint32_t sTokHintLen;
unsigned gGsTokHits, gGsTokMiss, gGsTokRegs;
static uint32_t tok_slot(uint64_t th) { return (uint32_t)(th * 0x9E3779B97F4A7C15ull >> 52) & (TOK_N - 1); }
static int tok_find(uint64_t th, uint32_t len, uint32_t *off, uint64_t *hgs) {
    uint32_t k = tok_slot(th);
    for (int j = 0; j < 2; j++, k = (k + 1) & (TOK_N - 1)) {
        if (sTok[k].th != th || sTok[k].len != len)
            continue;
        uint32_t o = sTok[k].off;
        if ((int32_t)(o - sPoolTail) < 0 || (int32_t)(sPoolHead - (o + len)) < 0)
            return 0;   /* (its room went back to the pool) */
        *off = o;
        *hgs = sTok[k].hgs;
        return 1;
    }
    return 0;
}
static void tok_put(uint64_t th, uint32_t len, uint32_t off, uint64_t hgs) {
    uint32_t k = tok_slot(th);
    if (sTok[k].th != 0 && sTok[k].th != th && (sTok[(k + 1) & (TOK_N - 1)].th == 0 || sTok[(k + 1) & (TOK_N - 1)].th == th))
        k = (k + 1) & (TOK_N - 1);   /* (two ways) */
    sTok[k].th = th;
    sTok[k].len = len;
    sTok[k].off = off;
    sTok[k].hgs = hgs;
    gGsTokRegs++;
}
/* the draw thread's hash of a picture it may send as a token (the same rule as the uploads' own: a quarter of the
   blocks of a big one) */
uint64_t Gs_TokenHash(const uint8_t *p, uint32_t n) {
    uint32_t l[8];
    hash_init(l);
    uint32_t nb = n / 32;
    if (n >= SPARSE_MIN) {
        for (uint32_t b = 0; b + 4 <= nb; b += 4)
            hash_blocks(l, p + b * 32, 1);
        nb &= ~3u;
    } else
        hash_blocks(l, p, nb);
    uint64_t h = hash_end(l, p + nb * 32, n - nb * 32, n) ^ 0x544F4B454E000000ull;
    return h ? h : 1;
}
void Gs_GifHint(uint64_t th, uint32_t len) {
    sTokHintH = th;
    sTokHintLen = len;
}

#ifdef IW_PC_DEBUG
/* IW_UPLOAD_COUNT=lo-hi (PC): the uploads between those GS frames counted by kind and by the way they went (w: written
   at once, d: deferred, s: the same as before), logged at hi */
volatile uint32_t g_watch_task_step;
static void upload_count(uint32_t dbp, uint32_t dbw, uint32_t dpsm, char how, uint32_t len) {
    static int lo = -1, hi;
    static struct { uint32_t key, w, h, n; uint64_t bytes; char how; } t[256];
    static int nt, done;
    if (lo < 0) {
        lo = 0; hi = 0;
        const char *e = getenv("IW_UPLOAD_COUNT");
        if (e) sscanf(e, "%d-%d", &lo, &hi);
    }
    extern volatile uint32_t g_task_steps, g_watch_task_step;
    static int wf0 = -1;   /* (IW_WATCH_TASK set: lo-hi count the frames from that task's first step instead) */
    static int watch = -1;
    if (watch < 0) watch = getenv("IW_WATCH_TASK") != NULL;
    int ended = 0;
    if (watch) {
        if (!g_watch_task_step) return;
        if (g_task_steps - g_watch_task_step > 1u) { if (wf0 < 0 || !nt) return; ended = 1; }
        if (wf0 < 0) wf0 = (int)sFrame;
    } else wf0 = 0;
    if (!hi || done || (!ended && (int)sFrame - wf0 < lo)) return;
    if (ended || (int)sFrame - wf0 >= hi) {
        rt_log("upload count: GS frames %d-%d", wf0 + lo, (int)sFrame);
        done = 1;
        for (int i = 0; i < nt; i++)
            rt_log("upload count: dbp %03x dbw %u psm %02x %ux%u %c: %u (%llu KB)%s", t[i].key >> 14, (t[i].key >> 8) & 63, t[i].key & 63,
                   t[i].w, t[i].h, t[i].how, t[i].n, (unsigned long long)(t[i].bytes >> 10), GsGpu_TargetAt(t[i].key >> 14) ? " (a target there)" : "");
        return;
    }
    uint32_t key = dbp << 14 | dbw << 8 | dpsm;
    int i;
    for (i = 0; i < nt; i++)
        if (t[i].key == key && t[i].w == gs.tw && t[i].h == gs.th && t[i].how == how) break;
    if (i == nt && nt < 256) { nt++; t[i].key = key; t[i].w = gs.tw; t[i].h = gs.th; t[i].how = how; }
    if (i < 256) { t[i].n++; t[i].bytes += len; }
}
#define UPCOUNT(how) upload_count(dbp, dbw, dpsm, how, sStageLen)
#else
#define UPCOUNT(how) ((void)0)
#endif
extern int rt_log_once(const char *key, const char *fmt, ...);
extern const uint8_t *upload_replacement(uint64_t hash, const uint8_t *src, uint32_t len, uint64_t *new_hash);
extern void ps_task_list(char *out, size_t n);
extern void rt_log(const char *fmt, ...);
static void transfer_finish(void) {
    uint32_t dbp = (gs.bitbltbuf >> 32) & 0x3FFF, dbw = (gs.bitbltbuf >> 48) & 0x3F, dpsm = (gs.bitbltbuf >> 56) & 0x3F;
    uint64_t hint_h = sTokHintLen == sStageLen ? sTokHintH : 0;   /* (the draw thread's hash of these bytes) */
    sTokHintH = 0;
    sTokHintLen = 0;
    uint32_t bits = (uint32_t)Gs_PsmBits(dpsm);
    static int uplog = -1;
    if (uplog < 0)
        uplog = getenv("IW_UPLOAD_LOG") != NULL;
    if (uplog) {   /* (debugging: each kind of upload once) */
        char key[64];
        snprintf(key, sizeof key, "up%x/%x/%x/%ux%u+%u+%u", dbp, dbw, dpsm, gs.tw, gs.th, gs.tx, gs.ty);
        rt_log_once(key, "upload: dbp %03x dbw %u psm %02x %ux%u at %u,%u (%u of %u bytes)%s", dbp, dbw, dpsm, gs.tw, gs.th,
                    gs.tx, gs.ty, sStageLen, sStageTotal, GsGpu_TargetAt(dbp) ? " into a target" : "");
    }
    sStaging = 0;
    gGsUploadBytes += sStageLen;
    if (sStageLen < sStageTotal || !sGpu || (GsGpu_TargetAt(dbp) && bits >= 16) || (dbp == 0 && dbw == 8)) {
        /* partial, or a picture into a render target / display buffer (the GPU's copy takes it): written as it comes
           (palette textures uploaded where a target also lives are only ever read as textures) */
        pend_need_rect(dbp, dbw, dpsm, gs.ty, gs.th);
        UPCOUNT(sStageLen < sStageTotal ? 'p' : 't');
        if (sUniRun) {   /* (its pieces all one word, not copied: whole pages filled without them, else made real) */
            if (sStageLen == sStageTotal && dpsm == 0x00 && gs.tpos == 0 && !(gs.tx & 63) && !(gs.tw & 63) &&
                !(gs.ty & 31) && !(gs.th & 31) && dbw && !(dbp & 31) && gs.tx + gs.tw <= dbw * 64u) {
                sUniKnown = 1;
                gGsUniUploads++;
            } else
                words_fill(sStage, sStageLen, sUniC);
            sUniRun = 0;
        }
        transfer_write(sStage, sStageLen);
        sUniKnown = 0;
        gGsUploadsWritten++;
        upload_record(dbp, dbw, dpsm, gs.tx, gs.ty, gs.tw, gs.th, 0, NULL);
        stage_release();
        return;
    }
    {   /* (a picture read back from the GPU's frame, gs.c FB_MARKER, written where no target is: zeros, what such a
           read gave before; the targets' copies take it in GsGpu_Transfer) */
        uint32_t m;
        if (sStageLen >= 1024 && !(sStageLen & 3) && (memcpy(&m, sStage, 4), m == 0x7a5b3c01u) &&
            (memcpy(&m, sStage + sStageLen - 4, 4), m == 0x7a5b3c01u)) {
            uint32_t k = 0;
            for (; k < sStageLen; k += 4) { memcpy(&m, sStage + k, 4); if (m != 0x7a5b3c01u) break; }
            if (k == sStageLen) {
                if (sStageDirect || (!sStageInPool && sStage != sStageBuf)) {   /* (the GIF packet's own bytes: not ours) */
                    if (sStageCap < sStageLen) {
                        free(sStageBuf);
                        sStageCap = sStageLen;
                        sStageBuf = malloc(sStageCap);
                    }
                    sStage = sStageBuf;
                    sStageDirect = 0;
                }
                memset(sStage, 0, sStageLen);
                stage_hash_reset_to(sStage, sStageLen);
            }
        }
    }
    uint64_t h = stage_hash_end();
    {   /* a picture of the game's changed (upload_replace.c: its message pictures without the PS2's name) */
        uint64_t nh;
        const uint8_t *rep = upload_replacement(h, sStage, sStageLen, &nh);
#ifdef IW_PC_DEBUG
        if (h == 0x1fd05d12856851aaull && getenv("IW_PAD_UPLOAD_LOG"))
        {
            char tl[600];
            ps_task_list(tl, sizeof tl);
            rt_log("padpic: upload to dbp %x dbw %u psm %x at %u,%u %ux%u; tasks: %s", dbp, dbw, dpsm, gs.tx, gs.ty, gs.tw, gs.th, tl);
        }
#endif
        if (rep) {
            if (sStageDirect || (!sStageInPool && sStage != sStageBuf)) {   /* (the GIF packet's own bytes: not ours) */
                if (sStageCap < sStageLen) {
                    free(sStageBuf);
                    sStageCap = sStageLen;
                    sStageBuf = malloc(sStageCap);
                }
                sStage = sStageBuf;
                sStageDirect = 0;
            }
            memcpy(sStage, rep, sStageLen);
            h = nh;
        }
    }
#ifdef IW_PC_DEBUG
    {   /* IW_UPLOAD_DUMP=dir (PC): each palette picture uploaded whole (4 or 8 bits, 4096 pixels or more), once per
           content, as <hash>_<psm>_<w>x<h>_<dbp>.bin (finding the game's message pictures: tex_replace.c) */
        static const char *dir = (const char *)-1;
        if (dir == (const char *)-1) dir = getenv("IW_UPLOAD_DUMP");
        static int all = -1;   /* (IW_UPLOAD_DUMP_ALL=1: every format, palettes too) */
        if (all < 0) all = getenv("IW_UPLOAD_DUMP_ALL") != NULL;
        if (dir && (((dpsm == 0x13 || dpsm == 0x14) && gs.tw * gs.th >= 4096) || (all && sStageLen >= 64))) {
            char fn[512];
            snprintf(fn, sizeof fn, "%s/%016llx_%02x_%ux%u_%04x.bin", dir, (unsigned long long)bytes_hash(sStage, sStageLen), dpsm,
                     gs.tw, gs.th, dbp);
            FILE *f = fopen(fn, "rb");
            if (!f && (f = fopen(fn, "wb"))) fwrite(sStage, 1, sStageLen, f);
            if (f) fclose(f);
        }
    }
#endif
    {
        static int chk = -1;
        if (chk < 0) chk = getenv("IW_HASH_CHECK") != NULL;
        if (chk && h != bytes_hash(sStage, sStageLen)) {
            rt_log("GS: upload hash mismatch (%u bytes)", sStageLen);
        }
    }
    if (!h) h = 1;
    {   /* (temporary: how many uploads repeat bytes seen recently, and in how many pieces they came) */
        static int st = -1;
        if (st < 0) st = getenv("IW_UPLOAD_STATS") != NULL;
        if (st) {
            static uint64_t seen[16384];
            static unsigned n, rep, onepiece, frames; static uint64_t bytes, repbytes;
            static unsigned lastframe;
            extern uint32_t g_frame_count;
            uint32_t k = (uint32_t)(h * 0x9E3779B97F4A7C15ull >> 50);
            n++; bytes += sStageLen;
            if (seen[k] == h) { rep++; repbytes += sStageLen; }
            seen[k] = h;
            if (sStagePieces <= 1) onepiece++;
            if (g_frame_count - lastframe >= 300) {
                rt_log("uploads: %u (%llu KB), repeats %u (%llu KB), in one piece %u", n, (unsigned long long)(bytes >> 10), rep,
                       (unsigned long long)(repbytes >> 10), onepiece);
                n = rep = onepiece = 0; bytes = repbytes = 0; lastframe = g_frame_count;
            }
        }
    }
    if (same_as_before(dbp, dbw, dpsm, gs.tx, gs.ty, gs.tw, gs.th, h)) {
        /* the same bytes as the upload that still owns every block there: nothing changes (a movie sends its
           frame again at every vertical blank, 896 pieces of 16x16) */
        gs.tpos = gs.tw * gs.th;
        gGsUploadsSkipped++;
        UPCOUNT('s');
        stage_release();
        return;
    }
    Pend pe;
    uint32_t off;
    static int defer = -1;
    if (defer < 0) {
        defer = !(getenv("IW_GS_DEFER") && atoi(getenv("IW_GS_DEFER")) == 0);
    }
    int in_pool = sStageInPool, shared = 0;
    if (in_pool)
        off = sStageOff;   /* (collected there already) */
    else if (defer && sStageDirect && dedup_find(h, sStageLen, &off))
        shared = 1;        /* (the same bytes are there already) */
    if (defer && (dpsm == 0x00 || dpsm == 0x13 || dpsm == 0x14) && (in_pool || shared || pool_alloc(sStageLen, &off))) {
        if (!in_pool && !shared) {
            memcpy(sPool + (off % POOL_BYTES), sStage, sStageLen);
            gGsUploadCopied += sStageLen;
        }
        sStageInPool = 0;   /* (the pool bytes are the deferred upload's now) */
        memset(&pe, 0, sizeof pe);
        pe.off = off; pe.len = sStageLen; pe.dbp = dbp; pe.dbw = dbw; pe.dpsm = dpsm;
        pe.tx = gs.tx; pe.ty = gs.ty; pe.tw = gs.tw; pe.th = gs.th;
        pe.shared = (uint8_t)shared;
        if (upload_record(dbp, dbw, dpsm, gs.tx, gs.ty, gs.tw, gs.th, h, &pe)) {
            if (shared) {
                shared_track(sUpSeqN);
                gGsUploadsShared++;
            } else
                dedup_put(h, sStageLen, off);
            if (hint_h)
                tok_put(hint_h, sStageLen, off, h);
            gs.tpos = gs.tw * gs.th;
            gGsUploadsDeferred++;
            UPCOUNT(shared ? 'D' : 'd');
            /* the pages changed (as transfer_write's end) */
            uint32_t rowbytes = (dbw ? dbw : 1) * 64 * bits / 8, first = dbp / 32 + (gs.ty * rowbytes) / 8192;
            uint32_t last = dbp / 32 + ((gs.ty + gs.th) * rowbytes + 8191) / 8192;
            for (uint32_t i = first; i <= last; i++)
                gGsPageGen[i & 511]++;
            gGsStateSerial++;
            gGsUploadSeq++;
            return;
        }
        /* not tracked after all: written now (upload_record already made its pages unknown) */
    }
    pend_need_rect(dbp, dbw, dpsm, gs.ty, gs.th);
    UPCOUNT('w');
    transfer_write(sStage, sStageLen);
    gGsUploadsWritten++;
    upload_record(dbp, dbw, dpsm, gs.tx, gs.ty, gs.tw, gs.th, h, NULL);
    stage_release();
}

/* a token's upload: the bytes in the pool at off, known as hgs (as transfer_finish's deferred path, shared); 0: not
   possible here (the caller reads the bytes) */
static int transfer_known(uint64_t h, uint32_t off, uint32_t len) {
    uint32_t dbp = (gs.bitbltbuf >> 32) & 0x3FFF, dbw = (gs.bitbltbuf >> 48) & 0x3F, dpsm = (gs.bitbltbuf >> 56) & 0x3F;
    uint32_t bits = (uint32_t)Gs_PsmBits(dpsm);
    if (!sGpu || (GsGpu_TargetAt(dbp) && bits >= 16) || (dbp == 0 && dbw == 8) || !(dpsm == 0x00 || dpsm == 0x13 || dpsm == 0x14))
        return 0;
    sStaging = 0;
    sStageInPool = 0;
    gGsUploadBytes += len;
    if (same_as_before(dbp, dbw, dpsm, gs.tx, gs.ty, gs.tw, gs.th, h)) {
        gs.tpos = gs.tw * gs.th;
        gGsUploadsSkipped++;
#ifdef IW_PC_DEBUG
        upload_count(dbp, dbw, dpsm, 'S', len);
#endif
        return 1;
    }
    Pend pe;
    memset(&pe, 0, sizeof pe);
    pe.off = off; pe.len = len; pe.dbp = dbp; pe.dbw = dbw; pe.dpsm = dpsm;
    pe.tx = gs.tx; pe.ty = gs.ty; pe.tw = gs.tw; pe.th = gs.th;
    pe.shared = 1;
    if (upload_record(dbp, dbw, dpsm, gs.tx, gs.ty, gs.tw, gs.th, h, &pe)) {
        shared_track(sUpSeqN);
        gGsUploadsShared++;
        gGsUploadsDeferred++;
#ifdef IW_PC_DEBUG
        upload_count(dbp, dbw, dpsm, 'K', len);
#endif
        uint32_t rowbytes = (dbw ? dbw : 1) * 64 * bits / 8, first = dbp / 32 + (gs.ty * rowbytes) / 8192;
        uint32_t last = dbp / 32 + ((gs.ty + gs.th) * rowbytes + 8191) / 8192;
        for (uint32_t i = first; i <= last; i++)
            gGsPageGen[i & 511]++;
        gGsStateSerial++;
        gGsUploadSeq++;
    } else {   /* (not tracked: written now, from the pool) */
        pend_need_rect(dbp, dbw, dpsm, gs.ty, gs.th);
#ifdef IW_PC_DEBUG
        upload_count(dbp, dbw, dpsm, 'W', len);
#endif
        transfer_write(sPool + (off % POOL_BYTES), len);
        gGsUploadsWritten++;
        upload_record(dbp, dbw, dpsm, gs.tx, gs.ty, gs.tw, gs.th, h, NULL);
    }
    gs.tpos = gs.tw * gs.th;
    return 1;
}

uint64_t gGsXferUs;   /* time in uploads (the perf line) */
static void transfer_data_(const uint8_t *p, uint32_t bytes);
extern uint64_t rt_now_us(void);
static void transfer_data(const uint8_t *p, uint32_t bytes) {
    uint64_t t0 = rt_now_us();
    uint8_t w = g_gs_where;
    g_gs_where = GSW_UPLOAD;
    transfer_data_(p, bytes);
    g_gs_where = w;
    gGsXferUs += rt_now_us() - t0;
}
static void transfer_data_(const uint8_t *p, uint32_t bytes) {
    if (!gs.transfer || gs.tw == 0) {
        return;
    }
    if (!sStaging) {
        if (gs.tpos == 0)
            pend_need_rect((gs.bitbltbuf >> 32) & 0x3FFF, (gs.bitbltbuf >> 48) & 0x3F, (gs.bitbltbuf >> 56) & 0x3F, gs.ty, gs.th);
        transfer_write(p, bytes);
        if (gs.tpos >= gs.tw * gs.th)
            upload_record((gs.bitbltbuf >> 32) & 0x3FFF, (gs.bitbltbuf >> 48) & 0x3F, (gs.bitbltbuf >> 56) & 0x3F,
                          gs.tx, gs.ty, gs.tw, gs.th, 0, NULL);
        return;
    }
    uint32_t n = bytes;
    if (sStageLen + n > sStageTotal) {
        n = sStageTotal - sStageLen;
    }
    if (sStageLen == 0) {
        if (sStageDeferrable && n == sStageTotal) {
            /* the whole upload in this piece: hashed where it is, copied only if its bytes are new */
            sStage = (uint8_t *)p;
            sStageLen = n;
            sStagePieces = 1;
            sStageDirect = 1;
            stage_hash_more();
            transfer_finish();
            sStageDirect = 0;
            return;
        }
        stage_alloc();
        /* (a 32-bit upload into a target: one word all over so far? its pieces then only checked) */
        sUniRun = sUniOn > 0 && sStageToTarget && ((gs.bitbltbuf >> 56) & 0x3F) == 0x00 && n >= 4 && !(n & 3) &&
                  !(sStageTotal & 3);
        if (sUniRun)
            memcpy(&sUniC, p, 4);
    }
    if (sUniRun) {
        if (words_all(p, n, sUniC)) {
            sStageLen += n;
            sStagePieces++;
            if (sStageLen >= sStageTotal)
                transfer_finish();
            return;
        }
        words_fill(sStage, sStageLen, sUniC);   /* (not one word after all: the pieces so far made real) */
        sUniRun = 0;
    }
    memcpy(sStage + sStageLen, p, n);
    gGsUploadCopied += n;
    sStageLen += n;
    sStagePieces++;
    stage_hash_more();
    if (sStageLen >= sStageTotal) {
        transfer_finish();
    }
}

/* a transfer starts: host -> GS uploads are collected whole (up to 4 MB) */
static void transfer_stage_begin(void) {
    if (!gs.transfer || gs.tw == 0 || !sGpu) {
        return;
    }
    uint32_t dpsm = (gs.bitbltbuf >> 56) & 0x3F, bits = (uint32_t)Gs_PsmBits(dpsm);
    uint64_t total = ((uint64_t)gs.tw * gs.th * bits + 7) / 8;
    if (total == 0 || total > (4u << 20)) {
        return;
    }
    sStageTotal = (uint32_t)total;
    sStageLen = 0;
    sStaging = 1;
    sStagePieces = 0;
    stage_hash_begin();
    /* an upload that will be deferred: hashed where it lies if it comes whole (transfer_data), else collected
       straight into the pool (one copy of the bytes, not two) */
    uint32_t dbp = (gs.bitbltbuf >> 32) & 0x3FFF, dbw = (gs.bitbltbuf >> 48) & 0x3F;
    static int defer = -1;
    if (defer < 0)
        defer = !(getenv("IW_GS_DEFER") && atoi(getenv("IW_GS_DEFER")) == 0);
    sStageInPool = 0;
    sStageDeferrable = defer && (dpsm == 0x00 || dpsm == 0x13 || dpsm == 0x14) && !(GsGpu_TargetAt(dbp) && bits >= 16) &&
                       !(dbp == 0 && dbw == 8);
    sStageToTarget = (GsGpu_TargetAt(dbp) && bits >= 16) || (dbp == 0 && dbw == 8);
    if (sUniOn < 0)
        sUniOn = !(getenv("IW_UNI_UPLOAD") && atoi(getenv("IW_UNI_UPLOAD")) == 0);
    sUniRun = 0;
}

/* where an upload that comes in pieces is collected (at its first piece) */
static void stage_alloc(void) {
    uint32_t off;
    if (sStageDeferrable && pool_alloc(sStageTotal, &off)) {
        sStage = sPool + (off % POOL_BYTES);
        sStageOff = off;
        sStageInPool = 1;
        return;
    }
    if (sStageCap < sStageTotal) {
        free(sStageBuf);
        sStageCap = sStageTotal;
        sStageBuf = malloc(sStageCap);
    }
    sStage = sStageBuf;
}

/* the upload collected into the pool is not kept there after all: its room back when it is the latest */
static void stage_release(void) {
    if (sStageInPool && sPoolHead == sStageOff + sStageTotal)
        sPoolHead = sStageOff;
    sStageInPool = 0;
}

/* The draw state's registers as one signature (build 162; gs_gles.c draw_begin): each register's hash (of the bits
   the GPU back end reads: CLAMP's wrap modes, TEST's lower word, ...) XORed in, kept up as they change. The VU1
   programs switch between a few states with every batch (an object and its outline: ~2500 changes a picture), and
   each change had the state's key built and hashed again, a quarter of the GS thread (r152a's "draw states"). */
uint64_t gGsRegSig;
static inline uint64_t reg_mask(uint32_t id) {
    switch (id) {
    case 0x08: case 0x09: return 0xFull;                    /* CLAMP: WMS, WMT */
    case 0x14: case 0x15: return 0x60ull;                   /* TEX1: MMAG, MMIN's linear bit */
    case 0x3D: return 0xFFFFFFull;                          /* FOGCOL */
    case 0x40: case 0x41: return 0x07FF07FF07FF07FFull;     /* SCISSOR */
    case 0x42: case 0x43: return 0xFF000000FFull;           /* ALPHA */
    case 0x47: case 0x48: return 0x7FFFFull;                /* TEST */
    default: return ~0ull;
    }
}
static inline uint64_t reg_sig(uint32_t id, uint64_t v) {
    uint64_t x = (v & reg_mask(id)) ^ ((uint64_t)(id + 1) * 0x9E3779B97F4A7C15ull);
    x ^= x >> 31;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 29;
    return x;
}
/* (all of it worked out again: after the registers were put back whole) */
void gs_regsig_reset(void) {
    uint64_t g = reg_sig(0x100, gs.prim) ^ reg_sig(0x100, 0) ^ reg_sig(0x3B, gs.texa) ^ reg_sig(0x3B, 0) ^ reg_sig(0x3D, gs.fogcol) ^ reg_sig(0x3D, 0);
    for (uint32_t c = 0; c < 2; c++)
        g ^= reg_sig(0x06 + c, gs.tex0[c]) ^ reg_sig(0x06 + c, 0) ^ reg_sig(0x08 + c, gs.clamp[c]) ^ reg_sig(0x08 + c, 0) ^
             reg_sig(0x14 + c, gs.tex1[c]) ^ reg_sig(0x14 + c, 0) ^ reg_sig(0x40 + c, gs.scissor[c]) ^ reg_sig(0x40 + c, 0) ^
             reg_sig(0x42 + c, gs.alpha[c]) ^ reg_sig(0x42 + c, 0) ^ reg_sig(0x47 + c, gs.test[c]) ^ reg_sig(0x47 + c, 0) ^
             reg_sig(0x4A + c, gs.fba[c]) ^ reg_sig(0x4A + c, 0) ^ reg_sig(0x4C + c, gs.frame[c]) ^ reg_sig(0x4C + c, 0) ^
             reg_sig(0x4E + c, gs.zbuf[c]) ^ reg_sig(0x4E + c, 0);
    gGsRegSig = g;
}
#define SETRI(id, field, value) do { uint64_t v_ = (value); if ((field) != v_) { gGsRegSig ^= reg_sig((id), (field)) ^ reg_sig((id), v_); (field) = v_; gGsStateSerial++; } } while (0)
#define SETR(field, value) SETRI(addr, field, value)

/* PRMODECONT.AC = 1: the attributes (shading, texturing, fogging, blending, ...) are PRIM's own; AC = 0: they come
   from PRMODE and PRIM only gives the primitive type. The game switches to PRMODE for its shadow passes. */
static void prim_update(void) {
    uint64_t p = (gs.prmodecont & 1) ? gs.primRaw : (gs.primRaw & 7) | (gs.prmode & 0x7F8);
    if (p != gs.prim) {
        gGsRegSig ^= reg_sig(0x100, gs.prim) ^ reg_sig(0x100, p);
        gs.prim = p;
        gGsStateSerial++;
    }
}

#ifdef IW_PC_DEBUG
/* (PC: the registers the GPU's path does not model, once each when the game asks for something other than their
   default: DIMX / DTHE dithering, COLCLAMP 0 (colours wrap), PABE, FBA 1) */
static void __attribute__((noinline)) gs_unmodelled(uint32_t addr, uint64_t d) {
    static const char *const nm[16] = {[4] = "DIMX", [5] = "DTHE", [6] = "COLCLAMP", [9] = "PABE", [10] = "FBA_1", [11] = "FBA_2"};
    extern volatile uint32_t g_task_steps;
    char key[32];
    snprintf(key, sizeof key, "unmod%02x", addr);
    rt_log_once(key, "GS: %s = %llx asked for (not done by the GPU's path), FRAME_1 %llx, step %u", nm[addr & 15] ? nm[addr & 15] : "?",
                (unsigned long long)d, (unsigned long long)gs.frame[0], g_task_steps);
}
#endif

static void reg_write(uint32_t addr, uint64_t d) {
    sStat[4]++;
    if (DUMPING && (addr == 0x4C || addr == 0x4D || addr == 0x18 || addr == 0x19 || addr == 0x40 || addr == 0x41 ||
                                       addr == 0x4E || addr == 0x4F || addr == 0x1A || addr == 0x1B)) {
        fprintf(stderr, "  reg %02x = %llx\n", addr, (unsigned long long)d);
    }
    switch (addr) {
    case 0x00: gs.primRaw = d; prim_update(); gs.vcount = 0; gs.strip = 0; break;
    case 0x01: gs.rgbaq = d; { uint32_t q = (uint32_t)(d >> 32); memcpy(&gs.q, &q, 4); } break;
    case 0x02: gs.st = d; break;
    case 0x03: gs.uv = d; break;
    case 0x04: vertex(d & 0xFFFF, (d >> 16) & 0xFFFF, (uint32_t)((d >> 32) & 0xFFFFFF), 1, (uint32_t)(d >> 56)); break;
    case 0x05: vertex(d & 0xFFFF, (d >> 16) & 0xFFFF, (uint32_t)(d >> 32), 1, (uint32_t)(gs.fog >> 56)); break;
    case 0x06: case 0x07: SETR(gs.tex0[addr - 6], d); break;
    case 0x08: case 0x09: SETR(gs.clamp[addr - 8], d); break;
    case 0x0A: gs.fog = d; break;
    case 0x0C: vertex(d & 0xFFFF, (d >> 16) & 0xFFFF, (uint32_t)((d >> 32) & 0xFFFFFF), 0, (uint32_t)(d >> 56)); break;
    case 0x0D: vertex(d & 0xFFFF, (d >> 16) & 0xFFFF, (uint32_t)(d >> 32), 0, (uint32_t)(gs.fog >> 56)); break;
    case 0x3D: SETR(gs.fogcol, d); break;
    case 0x14: case 0x15: SETR(gs.tex1[addr - 0x14], d); break;
    case 0x16: case 0x17: SETRI(addr - 0x16 + 6, gs.tex0[addr - 0x16], (gs.tex0[addr - 0x16] & ~0x1FFFFFE003F00000ull) | (d & 0x1FFFFFE003F00000ull)); break; /* TEX2: PSM and CLUT fields */
    case 0x18: case 0x19: gs.xyoffset[addr - 0x18] = d; break;
    case 0x1A: gs.prmodecont = d; prim_update(); break;
    case 0x1B: gs.prmode = d; prim_update(); break;
    case 0x3B: SETR(gs.texa, d); break;
    case 0x40: case 0x41: SETR(gs.scissor[addr - 0x40], d); break;
    case 0x42: case 0x43: SETR(gs.alpha[addr - 0x42], d); break;
    case 0x47: case 0x48: SETR(gs.test[addr - 0x47], d); break;
    case 0x4A: case 0x4B:
#ifdef IW_PC_DEBUG
        if (d & 1) gs_unmodelled(addr, d);
#endif
        SETR(gs.fba[addr - 0x4A], d & 1); break;
#ifdef IW_PC_DEBUG
    case 0x44: case 0x45: case 0x46: case 0x49:
        if (addr == 0x46 ? (d & 1) == 0 : (d & 1) != 0) gs_unmodelled(addr, d);
        break;
#endif
    case 0x4C: case 0x4D: {
        extern volatile uint32_t g_frame_sets_all;
        g_frame_sets_all++;
        SETR(gs.frame[addr - 0x4C], d);
        break;
    }
    case 0x4E: case 0x4F: SETR(gs.zbuf[addr - 0x4E], d); break;
    case 0x50: gs.bitbltbuf = d; break;
    case 0x51: gs.trxpos = d; break;
    case 0x52: gs.trxreg = d; break;
    case 0x53: gs.trxdir = d; transfer_begin(); break;
    case 0x60: gs_csr_event(1); break;   /* SIGNAL (the ID / mask part is not modelled) */
    case 0x61: {   /* FINISH (not again when hw.c's scan of the transfer signalled it at its kick: IW_RB_FAST) */
        extern volatile uint32_t g_finish_early;
        uint32_t e = __atomic_load_n(&g_finish_early, __ATOMIC_ACQUIRE);
        while (e && !__atomic_compare_exchange_n(&g_finish_early, &e, e - 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            ;
        if (!e)
            gs_csr_event(2);
        break;
    }
    case 0x7F: if (sGpu) { GsGpu_Native((int)d); } break; /* not a GS register: the port's marker (gs_marker.c) */
    default: break;
    }
}

void Gs_RegWrite(uint32_t addr, uint64_t d) {
    reg_write(addr, d);
}

int GsGpu_Enabled(void) {
    return sGpu;
}

/* ------------------------------------------------------------------------------------------------ GIF */

int GsGpu_HV(uint64_t tag_lo, uint64_t tag_hi, const uint8_t *data, uint32_t n, uint32_t flags);
int Gs_GpuOn(void) { return sGpu && sDrawFrom == 0; }
volatile uint8_t g_gs_where, g_draw_where;

/* The homogeneous fast path's block (gs_vu1.c, tools/vu/vuhfp.py): a batch's vertices before the division by w,
   after the GIF tag its packet had (PRE / PRIM written as for that tag). To the GPU as they are; when the GPU's
   path cannot take them (flat shading through PRMODE, a debugging mode), as the packet would have been: divided
   here, through the registers. */
int GsGpu_NV(uint64_t tag_lo, uint64_t tag_hi, const uint8_t *data, uint32_t n, uint32_t flags);
static void hv_block(uint64_t rlo, uint64_t rhi, const uint8_t *data, uint32_t n, uint32_t flags);
/* A native block (hv_block.h) the GPU's native path does not take: each strip's vertices made as the GPU's programs
   would make them (nv_vertex), a fast-path block of its own (PRIM written before each, as its batch's tag did) */
extern const uint8_t *nv_seg_cpu(uint32_t id, uint32_t n);
extern void nv_seg_keep(const uint8_t *v, uint32_t n);
extern const uint8_t *gpu_raw_at(uint32_t idx);
static void nv_block(uint64_t rlo, uint64_t rhi, const uint8_t *data, uint32_t n, uint32_t flags) {
    NvHead u;
    memcpy(&u, data, sizeof u);
    const uint8_t *vx = data + NV_HEAD;
    const uint32_t *st = (const uint32_t *)(vx + 48u * u.ni);
    static uint8_t rec[96 * 36];
    uint32_t inl = 0;
    (void)n;
    for (uint32_t s = 0; s < u.ns; s++) {
        uint32_t ref = st[s] >> 16, c = st[s] & 0xFFFFu;
        const uint8_t *v;
        if (flags & NV_DIRECT) {   /* (in the raw ring) */
            c = st[2 * s] & 0x7FFFu;
            v = gpu_raw_at(st[2 * s + 1]);
        } else if (ref == NV_INLINE) {   /* (its vertices kept for the strips that refer to them later in the picture) */
            v = vx + 48u * inl;
            inl += c;
            nv_seg_keep(v, c);
        } else
            v = nv_seg_cpu(ref, c);
        if (!v || c > 96)
            continue;
        for (uint32_t k = 0; k < c; k++) {
            float q[12];
            uint32_t w[9];
            memcpy(q, v + 48u * k, 48);
            nv_vertex(&u, q, w);
            memcpy(rec + 36u * k, w, 36);
        }
        hv_block((rlo & ~0x7FFFull) | c, rhi, rec, c, flags & (HV_CULL | HV_STU));
    }
}
extern void *gpu_arena_at(uint32_t base);
static void hv_block(uint64_t rlo, uint64_t rhi, const uint8_t *data, uint32_t n, uint32_t flags) {
    if (((rlo >> 46) & 1) && ((rlo >> 58) & 3) == 0)
        reg_write(0, (rlo >> 47) & 0x7FF);
    if (flags & HV_NATIVE) {
        if (sGpu && sDrawFrom == 0 && !DUMPING && !GS_NO_PICTURE) {
            g_gs_where = GSW_HV;
            int ok = GsGpu_NV(rlo, rhi, data, n, flags);
            g_gs_where = GSW_GIF;
            if (ok)
                return;
        }
        nv_block(rlo, rhi, data, n, flags);
        return;
    }
    if (sGpu && sDrawFrom == 0 && !DUMPING && !GS_NO_PICTURE) {
        g_gs_where = GSW_HV;
        int ok = GsGpu_HV(rlo, rhi, data, n, flags);
        g_gs_where = GSW_GIF;
        if (ok)
            return;
    }
    if (flags & HV_ARENA) {   /* (the vertices in the GPU arena: read from there, one after another) */
        uint32_t b;
        memcpy(&b, data + 16, 4);
        data = (const uint8_t *)gpu_arena_at(b);
        flags &= HV_CULL | HV_STU;
    }
    uint32_t type = (uint32_t)(gs.prim & 7);
    uint32_t nreg = (uint32_t)(rlo >> 60) & 15, has_st = 0, xyz2 = 0;
    if (!nreg) nreg = 16;
    for (uint32_t r = 0; r < nreg; r++) {
        uint32_t id = (uint32_t)(rhi >> (4 * r)) & 15;
        if (id == 2) has_st = 1;
        if (id == 5) xyz2 = 1;
    }
    for (uint32_t k = 0; k < n; k++) {
        uint32_t vw[9];
        hv_vertex(data, flags, k, vw);
        float pos[4], st[3];
        uint32_t col, f;
        memcpy(pos, vw, 16);
        memcpy(st, vw + 4, 12);
        col = vw[7];
        f = vw[8];
        if ((flags & 2) && pos[3] != 0.0f) {
            /* (s t q left undivided for the GPU) */
            float iw0 = 1.0f / pos[3];
            st[0] *= iw0; st[1] *= iw0; st[2] *= iw0;
        }
        if (has_st) {
            uint32_t s32, t32;
            memcpy(&s32, &st[0], 4);
            memcpy(&t32, &st[1], 4);
            gs.st = s32 | (uint64_t)t32 << 32;
            gs.q = st[2];
        }
        reg_write(1, (uint64_t)col | (uint64_t)*(uint32_t *)&gs.q << 32);
        float iw = pos[3] != 0.0f ? 1.0f / pos[3] : 0.0f;
        uint32_t x = (uint32_t)(int32_t)(pos[0] * iw * 16.0f) & 0xFFFF, y = (uint32_t)(int32_t)(pos[1] * iw * 16.0f) & 0xFFFF;
        double z = (double)pos[2] * (double)iw * (xyz2 ? 16.0 : 1.0);
        uint32_t zi = z <= 0.0 ? 0u : z >= 4294967295.0 ? 0xFFFFFFFFu : (uint32_t)z;
        int kick = !((f >> 8) & 1);
        if ((flags & 1) && k >= 2 && (type == 3 || type == 4) && (type == 4 || k % 3 == 2)) {
            /* the facing test: a triangle wound clockwise on screen is not drawn (a strip's every other one the other
               way round) */
            float q[3][4];
            for (int j = 0; j < 3; j++) {
                uint32_t qw[9];
                hv_vertex(data, flags, k - 2 + j, qw);
                memcpy(q[j], qw, 16);
            }
            if (q[0][3] != 0.0f && q[1][3] != 0.0f && q[2][3] != 0.0f) {
                float x0 = q[0][0] / q[0][3], y0 = q[0][1] / q[0][3], x1 = q[1][0] / q[1][3], y1 = q[1][1] / q[1][3];
                float x2 = q[2][0] / q[2][3], y2 = q[2][1] / q[2][3];
                float a = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
                if (type == 4 && (k & 1)) a = -a;
                if (a < 0.0f) kick = 0;
            }
        }
        if (xyz2)
            vertex(x, y, zi, kick, (uint32_t)(gs.fog >> 56));
        else
            vertex(x, y, zi & 0xFFFFFF, kick, f & 0xFF);
    }
}

/* One run of GIF data (whole quadwords). */
static uint64_t sGifTagLo, sGifTagHi;   /* Gs_Gif's current tag: persists across runs */
static uint32_t sGifLoops, sGifReg;     /* loops left, register index within the loop */
static void transfer_data(const uint8_t *p, uint32_t bytes);
/* a token for the next len bytes of IMAGE data (gs.c): the upload from the pool when its bytes are there, else from
   where they lay in the game's memory (src) */
extern int rt_log_once(const char *key, const char *fmt, ...);
extern uint64_t rt_now_us(void);
void Gs_GifToken(uint64_t th, uint32_t len, const uint8_t *src) {
    if (sGifLoops == 0 || ((sGifTagLo >> 58) & 3) != 2 || len % 16 || len / 16 > sGifLoops) {
        rt_log_once("giftok", "GS: an upload token out of step with the GIF packets (%u bytes, %u loops left)", len, sGifLoops);
        Gs_Gif(src, len / 16);
        return;
    }
    uint64_t t0 = rt_now_us();
    uint8_t w = g_gs_where;
    g_gs_where = GSW_UPLOAD;
    uint32_t off;
    uint64_t hgs;
    int done = 0;
    if (gs.transfer && gs.tw != 0 && sStaging && sStageLen == 0 && sStageDeferrable && len == sStageTotal &&
        tok_find(th, len, &off, &hgs))
        done = transfer_known(hgs, off, len);
    if (done)
        gGsTokHits++;
    else {
        gGsTokMiss++;
        sTokHintH = th;   /* (what it becomes, remembered for the next time) */
        sTokHintLen = len;
        transfer_data_(src, len);
        sTokHintH = 0;
        sTokHintLen = 0;
    }
    sGifLoops -= len / 16;
    g_gs_where = w;
    gGsXferUs += rt_now_us() - t0;
}
extern uint64_t rt_now_us(void);
void Gs_Gif(const uint8_t *p, uint32_t qwc) {
#define tag_lo sGifTagLo
#define tag_hi sGifTagHi
#define loops sGifLoops
#define reg sGifReg
    const uint64_t *q = (const uint64_t *)p;

    while (qwc != 0) {
        uint32_t flg, nreg;

        if (loops == 0) {
            sStat[3]++;
            /* (the queue's bytes asked for ahead of use: written by the draw thread a while ago, they come from
               memory, and the Vita's cores do not prefetch: each cache line waited for in turn) */
            __builtin_prefetch((const uint8_t *)q + 512);
            __builtin_prefetch((const uint8_t *)q + 544);
            tag_lo = q[0];
            tag_hi = q[1];
            q += 2;
            qwc--;
            if (tag_lo == IW_HV_MAGIC_LO && tag_hi == IW_HV_MAGIC_HI && qwc >= 2) {
                /* the homogeneous fast path's block: the packet's own tag, a header, the vertices */
                uint32_t hn, hq;
                uint32_t hf;
                memcpy(&hn, q + 2, 4);
                memcpy(&hq, (const uint8_t *)(q + 2) + 4, 4);
                memcpy(&hf, (const uint8_t *)(q + 2) + 8, 4);
                if (2 + hq <= qwc) {
                    /* (a block the VU worker fills: until it has) */
                    uint32_t *ready = (uint32_t *)((uint8_t *)(q + 2) + 12);
                    if (!__atomic_load_n(ready, __ATOMIC_ACQUIRE)) {
                        uint8_t w = g_gs_where;
                        g_gs_where = GSW_VUWAIT;
                        while (!__atomic_load_n(ready, __ATOMIC_ACQUIRE)) {
#if defined(__arm__)
                            __asm__ volatile("yield");
#elif defined(__x86_64__) || defined(__i386__)
                            __asm__ volatile("pause");
#endif
                        }
                        g_gs_where = w;
                    }
                    const uint8_t *next = (const uint8_t *)(q + 2 * (2 + hq));   /* (the block after this one) */
                    __builtin_prefetch(next);
                    __builtin_prefetch(next + 32);
                    __builtin_prefetch(next + 64);
                    __builtin_prefetch(next + 96);
                    hv_block(q[0], q[1], (const uint8_t *)(q + 4), hn, hf);
                    q += 2 * (2 + hq);
                    qwc -= 2 + hq;
                }
                loops = 0;
                continue;
            }
            loops = tag_lo & 0x7FFF;
            reg = 0;
            if (loops != 0 && ((tag_lo >> 46) & 1) && ((tag_lo >> 58) & 3) == 0) {
                reg_write(0, (tag_lo >> 47) & 0x7FF);
            }
            if (loops != 0 && ((tag_lo >> 58) & 3) == 0) {
                /* only NOPs (the programs pad their packets with such tags: half of all tags): nothing to do */
                uint32_t nr = (uint32_t)(tag_lo >> 60) & 15;
                uint64_t m = nr ? ((1ull << (4 * nr)) - 1) : ~0ull;
                if ((tag_hi & m) == m && (uint64_t)loops * (nr ? nr : 16) <= qwc) {
                    q += 2 * loops * (nr ? nr : 16);
                    qwc -= loops * (nr ? nr : 16);
                    loops = 0;
                    continue;
                }
            }
            if (loops != 0 && ((tag_lo >> 58) & 3) == 0 && sGpu && sDrawFrom == 0 && !DUMPING && !GS_NO_PICTURE) {
                /* the vertices of the VU programs' packets: straight to the GPU back end, all of them at once */
                uint32_t nr = (uint32_t)(tag_lo >> 60) & 15;
                extern volatile uint64_t g_gs_packed_us;
                extern volatile uint32_t g_gs_packed_verts;
                static unsigned pk;
                int timed = (pk++ & 63) == 0;
                uint64_t pt0 = timed ? rt_now_us() : 0;
                extern volatile uint64_t g_gs_packed_calls;
                g_gs_packed_calls++;
                g_gs_where = GSW_PACKED;
                int used = GsGpu_Packed(q, loops, nr ? nr : 16, tag_hi, qwc);
                g_gs_where = GSW_GIF;
                if (timed)
                    g_gs_packed_us += (rt_now_us() - pt0) * 64;
                if (used > 0)
                    g_gs_packed_verts += loops;
                if (used > 0) {
                    sStat[5] += loops;
                    q += 2 * (uint32_t)used;
                    qwc -= (uint32_t)used;
                    loops = 0;
                    continue;
                }
            }
            continue;
        }
        flg = (tag_lo >> 58) & 3;
        nreg = (tag_lo >> 60) & 15;
        if (nreg == 0) {
            nreg = 16;
        }
        if (flg == 0) { /* PACKED: one quadword per register */
            uint32_t r = (tag_hi >> (4 * reg)) & 15;
            uint64_t lo = q[0], hi = q[1];

            switch (r) {
            case 0x0: reg_write(0, lo & 0x7FF); break;
            case 0x1: reg_write(1, (lo & 0xFF) | ((lo >> 32) & 0xFF) << 8 | (hi & 0xFF) << 16 | ((hi >> 32) & 0xFF) << 24 |
                                   (uint64_t)*(uint32_t *)&gs.q << 32); break;
            case 0x2: gs.st = lo; { uint32_t qq = (uint32_t)hi; memcpy(&gs.q, &qq, 4); } break;
            case 0x3: reg_write(3, (lo & 0x3FFF) | ((lo >> 32) & 0x3FFF) << 16); break;
            case 0x4: vertex(lo & 0xFFFF, (lo >> 32) & 0xFFFF, (uint32_t)((hi >> 4) & 0xFFFFFF), !((hi >> 47) & 1), (uint32_t)(hi >> 36) & 0xFF); break;
            case 0x5: vertex(lo & 0xFFFF, (lo >> 32) & 0xFFFF, (uint32_t)hi, !((hi >> 47) & 1), (uint32_t)(gs.fog >> 56)); break;
            case 0xA: gs.fog = ((hi >> 36) & 0xFF) << 56; break;
            case 0xC: vertex(lo & 0xFFFF, (lo >> 32) & 0xFFFF, (uint32_t)((hi >> 4) & 0xFFFFFF), 0, (uint32_t)(hi >> 36) & 0xFF); break;
            case 0xD: vertex(lo & 0xFFFF, (lo >> 32) & 0xFFFF, (uint32_t)hi, 0, (uint32_t)(gs.fog >> 56)); break;
            case 0xE: reg_write((uint32_t)(hi & 0xFF), lo); break;
            case 0xF: break;
            default: reg_write(r, lo); break;
            }
            q += 2;
            qwc--;
            if (++reg == nreg) {
                reg = 0;
                loops--;
            }
        } else if (flg == 1) { /* REGLIST: 64 bits per register */
            int half;
            for (half = 0; half < 2 && loops != 0; half++) {
                uint32_t r = (tag_hi >> (4 * reg)) & 15;
                if (r != 0xE && r != 0xF) {
                    reg_write(r, q[half]);
                }
                if (++reg == nreg) {
                    reg = 0;
                    loops--;
                }
            }
            q += 2;
            qwc--;
        } else { /* IMAGE */
            uint32_t n = loops < qwc ? loops : qwc;
            sStat[6] += n;
            transfer_data((const uint8_t *)q, n * 16);
            q += 2 * n;
            qwc -= n;
            loops -= n;
        }
    }
#undef tag_lo
#undef tag_hi
#undef loops
#undef reg
}

/* ------------------------------------------------------------------------------------------------ VIF1 */

/* One run of VIF data (32-bit words): GIF data (DIRECT) goes to the GS, everything else to VU1 (gs_vu1.c).
   A command's data may continue in the next run (the command word often sits in the DMA tag, its data behind):
   DIRECT data is passed on as it comes, the data of the other commands is collected first. */
void GsRef_Vif1(const uint32_t *w, uint32_t count);
/* The VIF data is the game's (written by its thread a frame's work earlier: out of the caches by now), read in
   order, and the Vita's cores do not prefetch: each 32-byte line was waited for in turn by the unpacks' copies.
   The lines a batch's data takes are asked for when its VU program is started (the program works out of the
   caches meanwhile) and when an unpack begins. IW_VIF_PREFETCH=0: not. */
static int s_vif_pf = -1;
extern volatile uint32_t g_ab_mask;
static const uint8_t *s_vif_pf_lo, *s_vif_pf_hi;   /* the lines already asked for (a batch's every unpack and its
                                                      program's start asked for the same lines again: a sample in
                                                      thirty of the draw thread's was in these loops) */
/* (how far a batch's start reads ahead: IW_VIF_PF_BYTES, 1024; IW_AB=vifpf2: twice that every other period) */
static uint32_t s_vif_pf_ahead = 1024u;   /* (IW_VIF_PF_BYTES: set as vif_body first runs) */
static inline uint32_t vif_pf_ahead(void) {
    extern volatile uint32_t g_ab_mask2;
    extern volatile uint32_t g_ab_mask3;
    /* (build 230, IW_AB=pfhalf: half as far by turns: the prefetches' own lines 2.3% of the draw thread's samples on
       the Vita (r228j mapped by line), 32 a batch at 1 KB: the A9's line fills may run out) */
    if (g_ab_mask3 & (1u << 21))
        return s_vif_pf_ahead / 2u;
    return (g_ab_mask2 & 32u) ? s_vif_pf_ahead * 2u : s_vif_pf_ahead;
}
extern int g_nvs_state;   /* (gs_vu1.c, build 210: 1 while walking a piece whose strips are drawn from the still region) */
extern int g_nv_lastref;  /* (gs_vu1.c, build 211: the last strip went as a reference) */
extern int g_nv_lastplaced;   /* (gs_vu1.c, build 222: the last strip's vertices in the arena or the still region already) */
extern volatile uint32_t g_ab_mask3;
static inline void vif_prefetch(const uint32_t *w, uint32_t i, uint32_t count, uint32_t bytes) {
    if (g_nvs_state == 1)
        return;   /* (its vertices are not read: the strips' codes alone, a line each) */
    const uint8_t *p = (const uint8_t *)&w[i], *e = (const uint8_t *)&w[count];
    if (p + bytes < e)
        e = p + bytes;
    p = (const uint8_t *)((uintptr_t)p & ~(uintptr_t)31);
    if (p >= s_vif_pf_lo && p < s_vif_pf_hi)
        p = s_vif_pf_hi;   /* (the part not asked for yet) */
    else
        s_vif_pf_lo = p;
    for (; p + 96 < e; p += 128) {   /* (four lines a turn: the loop itself was 3% of the draw thread's instructions) */
        __builtin_prefetch(p);
        __builtin_prefetch(p + 32);
        __builtin_prefetch(p + 64);
        __builtin_prefetch(p + 96);
    }
    for (; p < e; p += 32)
        __builtin_prefetch(p);
    if (e > s_vif_pf_hi || s_vif_pf_lo == (const uint8_t *)((uintptr_t)&w[i] & ~(uintptr_t)31))
        s_vif_pf_hi = (const uint8_t *)(((uintptr_t)e + 31) & ~(uintptr_t)31);
}
extern int g_vu_skip_unpack, gVuSkipFrame, gsSkipFrame;   /* (gs.c's picture skip) */
int GsVu1_UnpackPart(uint32_t cmd, uint32_t imm, uint32_t first, const uint32_t *data, uint32_t n);
int GsVu1_UnpackCont(const uint32_t *data, uint32_t num, uint32_t imm, int at);
int GsVu1_StripNext(const uint32_t *data, uint32_t num, uint32_t imm);
int GsVu1_NativeNext(const uint32_t *data, uint32_t num);
extern volatile int g_hv_co_open;   /* (gs_vu1.c: 2, a native block open) */
/* (build 197) A run of strips: after a batch the fast path took where its unpack had it (GsVu1_UnpackCont, MSCNT),
   the batches that follow it the same way, each a few NOPs, an UNPACK V4-32 with the same immediate, its data and
   an MSCNT (a character's mesh: ~10 vertices a batch, ~70% of a fight's batches), go straight to the fast path
   (GsVu1_StripNext) without the VIF's loop and the batch's checks that hold for the whole run; anything else, or a
   batch the fast path does not take (nothing changed then), back to the loop. IW_STRIP_RUN=0: not. */
static int s_strip_on = -1;
uint32_t GsVu1_NativeLean(const uint32_t *data, uint32_t num, uint32_t endw, uint32_t room);
void GsVu1_NativeLeanFlush(void);
void GsVu1_LeanRunEnd(void);   /* (build 211: a mesh's later passes replayed: the run's record ends) */
static uint32_t vif_strip_run_(const uint32_t *w, uint32_t i, uint32_t count, uint32_t imm);
static inline uint32_t vif_strip_run(const uint32_t *w, uint32_t i, uint32_t count, uint32_t imm) {
    uint32_t r = vif_strip_run_(w, i, count, imm);
    GsVu1_LeanRunEnd();
    GsVu1_NativeLeanFlush();   /* (the lean strips' owed vd_ before anything else touches the VU) */
    return r;
}
static uint32_t vif_strip_run_(const uint32_t *w, uint32_t i, uint32_t count, uint32_t imm) {
    const uint32_t want = 0x6C000000u | imm;
    for (;;) {
        uint32_t j = i;
        while (j < count && w[j] == 0 && j - i < 4)
            j++;
        if (j >= count)
            return i;
        uint32_t code = w[j];
        if ((code & 0x7F00FFFFu) != want)
            return i;
        uint32_t num = (code >> 16) & 0xFF, need = (num ? num : 256) * 4u, m = j + 1 + need;
        if (m >= count || ((w[m] >> 24) & 0x7Fu) != 0x17u)
            return i;
        /* (build 211: not after a strip sent as a reference: a mesh's second to fourth passes in a picture (its cel shading,
           outline and shadow; 3 in 4 of a fight's character strips) need only the strips' codes, their vertices were
           read ahead for nothing, ~1.2 MB a picture; IW_AB=refpf: read ahead anyway by turns) */
        if (s_vif_pf && !(g_ab_mask & 2) && (!g_nv_lastref || (g_ab_mask3 & 128u))) {
            /* (build 222: nor after a strip drawn from the arena or the still region (a fight's characters since 218): its
               next one will most likely be too, and of its vertices only the first and last s t q are read; its
               head (the count) asked for, not a kilobyte. IW_AB=placedpf: the kilobyte by turns) */
            if (g_nv_lastplaced && !(g_ab_mask3 & 32768u)) {
                __builtin_prefetch(&w[m + 1]);
                __builtin_prefetch((const uint8_t *)&w[m + 1] + 32);
            } else
                vif_prefetch(w, m + 1, count, vif_pf_ahead());
        }
        uint32_t adv;
        if (g_hv_co_open == 2 && (adv = GsVu1_NativeLean(&w[j + 1], num, m - j, count - (j + 1))) != 0) {
            sStat[1] += 2;
            i = j + 1 + adv;
            continue;
        }
        GsVu1_LeanRunEnd();
        GsVu1_NativeLeanFlush();
        if (!(g_hv_co_open == 2 && GsVu1_NativeNext(&w[j + 1], num)) && !GsVu1_StripNext(&w[j + 1], num, imm))
            return i;
        sStat[1] += 2;
        i = m + 1;
    }
}
static uint32_t s_vif_direct;   /* (vif_body) quadwords of GIF data still to come */
static uint32_t s_vif_need;     /* (vif_body) words of data the command waiting for them needs */
static uint8_t s_vif_wlgt;      /* (vif_body) the last STCYCL's WL above its CL: an unpack's words through GsVu1_UnpackWords */
#ifdef IW_PC_DEBUG
/* (build 260, PC: the last VIF1 codes and pieces, logged when an impossible program upload shows the stream read out of
   step: the planet seen from space, an MPG to instruction 46852 made of vertex floats) */
typedef struct { const uint32_t *w; uint32_t i, count, code, a, b; char kind; } VifRing;
static VifRing s_vr[96];
static unsigned s_vrn;
static void vr_put(const uint32_t *w, uint32_t i, uint32_t count, uint32_t code, uint32_t a, uint32_t b, char kind) {
    VifRing *r = &s_vr[s_vrn++ % 96];
    r->w = w; r->i = i; r->count = count; r->code = code; r->a = a; r->b = b; r->kind = kind;
}
int gs_ram_offset(const void *p, uint32_t n, uint32_t *off);
void hw_chain_find(uint32_t d0, uint32_t d1);
static void vr_dump(const uint32_t *w, uint32_t i, uint32_t count) {
    extern volatile uint32_t g_task_steps;
    rt_log("vif ring at step %u (b: a piece, its words and the need / direct left; c: a code; s / S: a run of strips from / to):", g_task_steps);
    for (unsigned k = s_vrn > 96 ? s_vrn - 96 : 0; k < s_vrn; k++) {
        const VifRing *r = &s_vr[k % 96];
        uint32_t off = 0;
        int inr = gs_ram_offset(r->w, 4, &off);
        rt_log("  %c piece %p (%s %08x) words %u at %u: %08x  [%u %u]", r->kind, (const void *)r->w, inr ? "ram" : "copy", inr ? off : 0, r->count, r->i,
               r->code, r->a, r->b);
    }
    {
        if (count >= 2) hw_chain_find(w[0], w[1]);
        if (i >= 1 && i + 1 < count) hw_chain_find(w[i - 1], w[i]);
    }
    uint32_t a = i > 128 ? i - 128 : 0, b = i + 16 < count ? i + 16 : count;
    for (uint32_t k = a & ~3u; k < b; k += 4) {
        char line[160];
        int o = snprintf(line, sizeof line, "  %5u:", k);
        for (uint32_t j = k; j < k + 4 && j < b; j++) o += snprintf(line + o, sizeof line - o, " %08x", w[j]);
        rt_log("%s%s", line, (i - 1 >= k && i - 1 < k + 4) ? "   <-" : "");
    }
}
#endif
static void vif_body(const uint32_t *w, uint32_t count) {
    static uint32_t pend, have, buf[2048];     /* a command waiting for `s_vif_need` words of data (s_vif_need) */
    static int part;                           /* its data unpacked piece by piece (GsVu1_UnpackPart), not collected */
    static uint32_t carry[4], carry_n;         /* (the words of a vector a piece ended in the middle of) */
    uint32_t i = 0;
#ifdef IW_PC_DEBUG
    vr_put(w, 0, count, count ? w[0] : 0, s_vif_need - have, s_vif_direct, 'b');
#endif
    if (s_vif_pf < 0)
    {   /* (on: r146g, the Vita with the L2 prefetcher thread off since build 117, drew 24.8 a second with it against 22.8
           without, the unpacks ~25% faster; it had been off while that thread read the data ahead, r75d.
           Build 235: off. r234b (234c, IW_AB=vifpf IW_AB_PIC=1, the Rocky Area's fight, 38 periods): a drawn picture
           20.39 ms with these read-aheads, 19.28 without (1.11 ms, the mean's spread 0.21): since the native strips
           (207-228) most of a fight's vertices are not read by this thread (the still region's, the arena's), and the
           A9's few line fills taken by these PLDs held up the loads it does make (r230e: the prefetch loops' own lines
           2.9% of its samples). IW_VIF_PREFETCH=1: on) */
        const char *e = getenv("IW_VIF_PREFETCH");
        s_vif_pf = e ? atoi(e) != 0 : 0;
        e = getenv("IW_VIF_PF_BYTES");
        uint32_t b = e ? (uint32_t)atoi(e) : 1024u;
        s_vif_pf_ahead = b >= 64 && b <= 16384 ? b : 1024u;
    }

    while (i < count) {
        uint32_t code, cmd, num, imm;

        if ((s_vif_direct | s_vif_need) == 0 && w[i] == 0) {
            /* (a NOP: most DMA tags carry one of their two VIF codes as one, ~2.4 a batch in a fight; through the whole
               decode below they were ~6% of the draw thread's instructions, host callgrind. Runs of them (~13 words a
               batch in a fight, host: padding) four words at a time once aligned: this line alone was 2% of the draw
               thread's instructions, a word a turn) */
            i++;
            while (i < count && (i & 3) && w[i] == 0)
                i++;
            while (i + 4 <= count && (w[i] | w[i + 1] | w[i + 2] | w[i + 3]) == 0)
                i += 4;
            continue;
        }
        if (s_vif_direct != 0) {
            uint32_t qwc = (count - i) / 4 < s_vif_direct ? (count - i) / 4 : s_vif_direct;
            if (qwc == 0) {
                break; /* misaligned run: drop it */
            }
            sStat[2] += qwc;
            gs_stage_gif((const uint8_t *)&w[i], qwc);
            i += qwc * 4;
            s_vif_direct -= qwc;
            continue;
        }
        if (s_vif_need != 0 && have == 0 && count - i >= s_vif_need && s_vif_need <= 2048) {
            /* The command's data is all here, which is the usual case: used where it lies. (Copying it to `buf`
               first was a fifth of all the copying of a frame; the vertex data is copied again by the unpack.) */
            const uint32_t *b = &w[i];
            uint32_t c = (pend >> 24) & 0x7F, pn = (pend >> 16) & 0xFF;
            extern volatile uint32_t g_ab_mask2;
            if (s_vif_pf && !(g_ab_mask & 2) && s_vif_need > 8 && !g_vu_skip_unpack) {
                if (c == 0x4A && !(g_ab_mask2 & 32768u)) {
                    /* (a program piece: the upload pool has nearly all of them (r152a: 4780 of 5844 a second), and
                       GsVu1_Program then reads only the few words its key takes, not the 1-1.5 KB this read ahead
                       asked the memory for; IW_AB=vmpgpf: the whole piece asked for by turns) */
                    __builtin_prefetch(&b[s_vif_need / 3]);
                    __builtin_prefetch(&b[s_vif_need / 2]);
                    __builtin_prefetch(&b[s_vif_need - 1]);
                } else
                    vif_prefetch(w, i, count, s_vif_need * 4 < 1024 ? s_vif_need * 4 : 1024);
            }
            {   /* (the next command's line, past this one's data, asked for now: the loads of the commands were the
                   draw thread's longest waits (the host's perf: 57% of vif's own time on the instructions after the
                   load), the data's read-ahead reaching at most 1 KB in and the stream's 256 bytes past the command
                   before it; IW_AB=vifnext: not every other period) */
                if (i + s_vif_need < count && !(g_ab_mask2 & 4096u))
                    __builtin_prefetch(&w[i + s_vif_need]);
            }
            if (c == 0x20) { GsVu1_SetMask(b[0]); }
            else if (c == 0x30) { GsVu1_SetRow(b); }
            else if (c == 0x31) { GsVu1_SetCol(b); }
            else if (c == 0x4A) { g_draw_where = DRW_PROG; GsVu1_Program(pend & 0xFFFF, b, s_vif_need); g_draw_where = DRW_PARSE; }
            else if (!g_vu_skip_unpack) {
                /* (a batch: its header and vertices, then MSCNT: its program's loop reads them here where it can, and
                   they are not copied into VU memory, gs_vu1.c's GsVu1_UnpackCont; the next batch's data asked for
                   first, as at the MSCNT below) */
                uint32_t nc = i + s_vif_need < count ? (w[i + s_vif_need] >> 24) & 0x7F : 0;
                if (c == 0x6C && (nc == 0x17 || nc == 0x14 || nc == 0x15)) {   /* (MSCNT, MSCAL, MSCALF) */
                    uint32_t nx = i + s_vif_need + 1;
                    if (s_vif_pf && !(g_ab_mask & 2) && !gVuSkipFrame) {
                        if (g_nv_lastplaced && !(g_ab_mask3 & 32768u)) {   /* (build 222: as in the run of strips below) */
                            __builtin_prefetch(&w[nx]);
                            __builtin_prefetch((const uint8_t *)&w[nx] + 32);
                        } else
                            vif_prefetch(w, nx, count, vif_pf_ahead());
                    }
                    if (GsVu1_UnpackCont(b, pn, pend & 0xFFFF, nc == 0x17 ? -1 : (int)(w[i + s_vif_need] & 0xFFFF))) {
                        sStat[1]++;
                        i = nx;
                        s_vif_need = 0;
                        if (nc == 0x17) {
                            if (__builtin_expect(s_strip_on < 0, 0)) {
                                const char *e = getenv("IW_STRIP_RUN");
                                s_strip_on = !(e && atoi(e) == 0);
                            }
                            if (s_strip_on && !(g_ab_mask2 & (1u << 28)) && !s_vif_wlgt) {   /* (IW_AB=strip: by turns) */
#ifdef IW_PC_DEBUG
                                uint32_t i0_ = i;
#endif
                                i = vif_strip_run(w, i, count, pend & 0xFFFF);
#ifdef IW_PC_DEBUG
                                vr_put(w, i0_, count, 0, i0_, i, 's');
#endif
                            }
                        }
                        continue;
                    }
                }
                g_draw_where = DRW_UNPACK; GsVu1_Unpack(c, pn, pend & 0xFFFF, b); g_draw_where = DRW_PARSE;
            }
            i += s_vif_need;
            s_vif_need = 0;
            continue;
        }
        if (s_vif_need != 0) {
            uint32_t n = count - i < s_vif_need - have ? count - i : s_vif_need - have;
            if (have == 0) {   /* (the first piece: an UNPACK V4-32 is unpacked as it comes, a vector cut by the end of a
                                  piece carried over to the next) */
                uint32_t c = (pend >> 24) & 0x7F;
                part = (c & 0x6F) == 0x6C && (g_vu_skip_unpack || GsVu1_UnpackPart(c, pend & 0xFFFF, 0, &w[i], 0));
                carry_n = 0;
            }
            if (part) {
                uint32_t c = (pend >> 24) & 0x7F, imm = pend & 0xFFFF, left = n, vec = (have - carry_n) / 4;
                const uint32_t *src = &w[i];
                if (carry_n) {   /* (the vector the last piece began) */
                    uint32_t k = 4 - carry_n < left ? 4 - carry_n : left;
                    memcpy(&carry[carry_n], src, k * 4);
                    carry_n += k;
                    src += k;
                    left -= k;
                    if (carry_n == 4) {
                        if (!g_vu_skip_unpack)
                            GsVu1_UnpackPart(c, imm, vec, carry, 1);
                        vec++;
                        carry_n = 0;
                    }
                }
                if (left >= 4) {
                    if (!g_vu_skip_unpack)
                        GsVu1_UnpackPart(c, imm, vec, src, left / 4);
                    src += left / 4 * 4;
                    left &= 3;
                }
                if (left) {
                    memcpy(carry, src, left * 4);
                    carry_n = left;
                }
                have += n;
                i += n;
                if (have == s_vif_need)
                    s_vif_need = have = carry_n = 0;
                continue;
            }
            if (have + n <= 2048) {
                memcpy(&buf[have], &w[i], n * 4);
            }
            have += n;
            i += n;
            if (have == s_vif_need) {
                uint32_t c = (pend >> 24) & 0x7F, pn = (pend >> 16) & 0xFF;
                if (s_vif_need <= 2048) {
                    if (c == 0x20) { GsVu1_SetMask(buf[0]); }
                    else if (c == 0x30) { GsVu1_SetRow(buf); }
                    else if (c == 0x31) { GsVu1_SetCol(buf); }
                    else if (c == 0x4A) { g_draw_where = DRW_PROG; GsVu1_Program(pend & 0xFFFF, buf, s_vif_need); g_draw_where = DRW_PARSE; }
                    else if (!g_vu_skip_unpack) { g_draw_where = DRW_UNPACK; GsVu1_Unpack(c, pn, pend & 0xFFFF, buf); g_draw_where = DRW_PARSE; }
                }
                s_vif_need = have = 0;
            }
            continue;
        }
        /* (the stream read ahead as the commands are: the unpacks read their data ahead too, but a run of commands
           without data, or a reference's first lines, came from memory a line at a time; IW_AB=upld: off) */
        if (!(g_ab_mask & 512u))
            __builtin_prefetch((const uint8_t *)&w[i] + 256);
        code = w[i++];
        cmd = (code >> 24) & 0x7F;
        num = (code >> 16) & 0xFF;
        imm = code & 0xFFFF;
        sStat[1]++;
        pend = code;
#ifdef IW_PC_DEBUG
        vr_put(w, i - 1, count, code, 0, 0, 'c');
        if (cmd == 0x4A && imm * 8u + (num ? num : 256u) * 8u > 0x4000u) {
            static int nd;
            if (nd++ < 3) vr_dump(w, i, count);
        }
#endif
        if (DUMPING && cmd != 0 && cmd != 0x50) {
            fprintf(stderr, "  vif %02x num %3u imm %04x\n", cmd, num, imm);
        }
#ifdef IW_PC_DEBUG
        {   /* IW_VIF_LOG=n (PC, build 209): the first n VIF commands from the 3rd picture on, with the VU's pc and TOPS */
            static int left = -2;
            if (left == -2) left = getenv("IW_VIF_LOG") ? atoi(getenv("IW_VIF_LOG")) : 0;
            if (left > 0 && gGsFrame >= 3 && cmd != 0) {
                left--;
                rt_log("vif %u: %02x num %3u imm %04x (at %p)", gGsFrame, cmd, num, imm, (const void *)&w[i - 1]);
            }
        }
#endif
        switch (cmd) {
        case 0x01: GsVu1_SetCycle(imm & 0xFF, (imm >> 8) & 0xFF); s_vif_wlgt = ((imm >> 8) & 0xFF) > (imm & 0xFF); break;
        case 0x02: GsVu1_SetOffset(imm); break;
        case 0x03: GsVu1_SetBase(imm); break;
        case 0x04: GsVu1_SetItop(imm); break;
        case 0x05: GsVu1_SetMode(imm); break;
        case 0x14: case 0x15:
            if (s_vif_pf && !(g_ab_mask & 2) && !gVuSkipFrame) vif_prefetch(w, i, count, vif_pf_ahead());   /* (the next batch's data, while this one's program runs) */
            g_draw_where = DRW_VU; GsVu1_Call((int)imm); g_draw_where = DRW_PARSE; break;
        case 0x17:
            if (s_vif_pf && !(g_ab_mask & 2) && !gVuSkipFrame) vif_prefetch(w, i, count, vif_pf_ahead());
            g_draw_where = DRW_VU; GsVu1_Call(-1); g_draw_where = DRW_PARSE; break;
        case 0x20: s_vif_need = 1; break;
        case 0x30: case 0x31: s_vif_need = 4; break;
        case 0x4A: s_vif_need = (num ? num : 256) * 2; break;
        case 0x50: case 0x51:
            s_vif_direct = imm ? imm : 65536;
            {   /* (as above: the command after the GIF data) */
                extern volatile uint32_t g_ab_mask2;
                if (i + s_vif_direct * 4 < count && !(g_ab_mask2 & 4096u))
                    __builtin_prefetch(&w[i + s_vif_direct * 4]);
            }
            break;
        default:
            if (cmd >= 0x60) {
                /* (V4-32, the usual one, without the call: four words a vector unless WL > CL) */
                s_vif_need = cmd == 0x6C && !s_vif_wlgt ? (num ? num : 256) * 4u : GsVu1_UnpackWords(cmd, num);
            }
            break;
        }
    }
}

/* ---- (build 222) The draw queue's three shapes of a mesh's pieces, each a run of its own, taken whole: what vif_body
   does with them, without its command loop (the ARM model, d222c1 / c2 / c3: of a fight picture's 1800 runs ~800 are
   these, the meshes' constants (NOPs, FLUSHA, STCYCL 4 4, UNPACK V4-32 28 to 0, its words, MSCAL 0), their headers'
   (NOPs, STCYCL 4 4, UNPACK V4-32 11 to 0x30, its words, DIRECT n, its quadwords) and their materials (NOPs, DIRECT n,
   its quadwords); vif_body's loop over them, its command's data waiting and its checks, a fifth of their cost). Only
   when the VIF waits for nothing, only these words exactly, NOPs after them; anything else to vif_body.
   IW_VIF_IDIOM=0: not; IW_AB=idiom: by turns. ---- */
static int s_idiom_on = -1;
volatile uint32_t g_vif_idiom[3];   /* (the runs taken so: constants, headers, DIRECT alone; the report) */
static int vif_idiom(const uint32_t *w, uint32_t count) {
    if (__builtin_expect(s_idiom_on < 0, 0)) {
        s_idiom_on = !(getenv("IW_VIF_IDIOM") && atoi(getenv("IW_VIF_IDIOM")) == 0);
#ifdef IW_PC_DEBUG
        if (getenv("IW_VIF_LOG") || sDumpFrame >= 0)
            s_idiom_on = 0;
#endif
    }
    if (!s_idiom_on || (s_vif_direct | s_vif_need) != 0 || (g_ab_mask3 & 65536u))
        return 0;
    uint32_t i = 0;
    while (i < count && i < 4 && w[i] == 0)
        i++;
    if (i >= count)
        return 0;
    const uint32_t c0 = w[i];
    if (c0 == 0x13000000u) {   /* FLUSHA STCYCL 4 4 UNPACK V4-32 28 to 0 [112 words] MSCAL 0 */
        const uint32_t e = i + 4u + 112u;
        if (e > count || w[i + 1] != 0x01000404u || w[i + 2] != 0x6C1C0000u || w[i + 3 + 112] != 0x14000000u)
            return 0;
        for (uint32_t k = e; k < count; k++)
            if (w[k])
                return 0;
        GsVu1_SetCycle(4, 4);
        s_vif_wlgt = 0;
        if (!g_vu_skip_unpack) {
            g_draw_where = DRW_UNPACK;
            GsVu1_UnpackV4(28, 0, &w[i + 3]);
        }
        g_draw_where = DRW_VU;
        GsVu1_Call(0);
        g_vif_idiom[0]++;
        return 1;
    }
    if (c0 == 0x01000404u && i + 2 < count && w[i + 1] == 0x6C0B4030u) {   /* STCYCL 4 4 UNPACK V4-32 11 to 0x30 [44 words] DIRECT n [n qw] */
        uint32_t d = i + 2u + 44u;
        while (d < count && d < i + 2u + 48u && w[d] == 0)   /* (NOPs: the DIRECT's quadwords aligned) */
            d++;
        if (d >= count || (w[d] & 0xFFFF0000u) != 0x50000000u)
            return 0;
        const uint32_t q = w[d] & 0xFFFFu;
        if (!q || d + 1u + 4u * q > count)
            return 0;
        for (uint32_t k = d + 1u + 4u * q; k < count; k++)
            if (w[k])
                return 0;
        GsVu1_SetCycle(4, 4);
        s_vif_wlgt = 0;
        if (!g_vu_skip_unpack) {
            g_draw_where = DRW_UNPACK;
            GsVu1_UnpackV4(11, 0x4030, &w[i + 2]);
        }
        g_draw_where = DRW_PARSE;
        sStat[2] += q;
        gs_stage_gif((const uint8_t *)&w[d + 1], q);
        g_vif_idiom[1]++;
        return 1;
    }
    if ((c0 & 0xFFFF0000u) == 0x50000000u) {   /* DIRECT n [n qw] */
        const uint32_t q = c0 & 0xFFFFu;
        if (!q || i + 1u + 4u * q > count)
            return 0;
        for (uint32_t k = i + 1u + 4u * q; k < count; k++)
            if (w[k])
                return 0;
        sStat[2] += q;
        gs_stage_gif((const uint8_t *)&w[i + 1], q);
        g_vif_idiom[2]++;
        return 1;
    }
    return 0;
}
/* (the draw thread's sampled place: its VIF commands told from the rest of a queue entry's handling) */
static void vif(const uint32_t *w, uint32_t count) {
    uint8_t was = g_draw_where;
    g_draw_where = DRW_PARSE;
    if (!vif_idiom(w, count))
        vif_body(w, count);
    g_draw_where = was;
}

/* ------------------------------------------------------------------------------------------------ DMA and frames */

extern void ScrXfade_RequestCapture(void);
extern void ScrXfade_Start(int request, uint32_t seconds);
static void screenshot(void) {
    static int every = -1;
    static uint64_t shown; /* FRAME register of the buffer that received the most pixels */
    Target *best = NULL;
    char name[64];
    FILE *fp;
    int i, x, y;

    if (every < 0) {
        every = getenv("BT3_SHOT") != NULL ? atoi(getenv("BT3_SHOT")) : 0;
    }
    {
        extern int gGsMainFbp; /* the frame's own buffer (sceGsSwapDBuff), else the one that received most pixels */
        for (i = 0; i < sTargetCount; i++) {
            if (gGsMainFbp >= 0 ? sTargets[i].fbp == (uint32_t)gGsMainFbp : (best == NULL || sTargets[i].drawn > best->drawn)) {
                best = &sTargets[i];
            }
        }
    }
    {
        /* BT3_XFADE_AT=<frame> (testing): the fight's screen cross-fade is asked for at that frame, as the game does
           between the shots of an intro, so a run without a window can show it in any fight. */
        static int at = -2;
        if (at == -2) {
            at = getenv("BT3_XFADE_AT") != NULL ? atoi(getenv("BT3_XFADE_AT")) : -1;
        }
        if (at >= 0 && (int)sFrame == at) {
            /* (the game's float, as its 32 bits) */
            ScrXfade_RequestCapture();
            ScrXfade_Start(1, 0x3F800000u);
        }
    }
    if (every > 0 && best != NULL && !sGpu && sFrame % (unsigned)every == 0 &&
        (getenv("BT3_SHOT_FROM") == NULL || (int)sFrame >= atoi(getenv("BT3_SHOT_FROM"))) &&
        (getenv("BT3_SHOT_TO") == NULL || (int)sFrame <= atoi(getenv("BT3_SHOT_TO")))) {
        uint64_t fr = (gs.frame[0] & 0x1FF) == best->fbp ? gs.frame[0] : (gs.frame[1] & 0x1FF) == best->fbp ? gs.frame[1] : shown;
        uint32_t fbw = (fr >> 16) & 0x3F, fpsm = (fr >> 24) & 0x3F;

        shown = fr;
        snprintf(name, sizeof(name), "shots/frame_%05u.ppm", sFrame);
        fp = fopen(name, "wb");
        if (fp != NULL) {
            fprintf(fp, "P6\n640 448\n255\n");
            for (y = 0; y < 448; y++) {
                for (x = 0; x < 640; x++) {
                    uint32_t c = x < (int)(fbw ? fbw : 10) * 64 ? vram_rw(best->fbp << 5, fbw ? fbw : 10, fpsm, (uint32_t)x, (uint32_t)y, 0, 0) : 0;
                    if (Gs_PsmBits(fpsm) == 16) {
                        c = (c & 31) << 3 | ((c >> 5) & 31) << 11 | ((c >> 10) & 31) << 19;
                    }
                    fwrite(&c, 1, 3, fp);
                }
            }
            fclose(fp);
        }
    }
    for (i = 0; i < sTargetCount; i++) {
        sTargets[i].drawn = 0;
    }
    if (!gPortResim) { /* (a frame that is only being re-run is not a frame of the picture; a skipped one is counted) */
        sFrame++;
    }
    if (DUMPING)
        fprintf(stderr, "== list %u\n", sFrame);
#ifndef PLATFORM_VITA
    /* host tests: a file "dump.req" in the working folder lists the next frame's primitives (as BT3_GS_DUMP) */
    if ((sFrame & 7) == 0 && remove("dump.req") == 0) {
        sDumpFrame = (int)sFrame + 1;
        sDumpEnd = sDumpFrame + 16;
        fprintf(stderr, "dump of frames %u..%u follows\n", sFrame + 1, sFrame + 16);
    }
#endif
}

/* ---- The render thread (GPU back end only).
   On the PS2 the frame's list is executed by DMA while the CPU already runs the next frame's game logic; the game
   is built for that (two list buffers, and it waits for the previous list before sending the next one). The PC
   build does the same: the game thread hands a finished list to this thread and goes on; anything else that
   touches the GS (uploads on the GIF channel, the per-frame clear) first waits until the thread is idle, which
   is the game's own sceGsSyncPath point. The window and all drawing belong to this thread. ---- */
static pthread_t sThread;
static pthread_mutex_t sLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sWake = PTHREAD_COND_INITIALIZER, sDone = PTHREAD_COND_INITIALIZER;
static int sThreaded;
static int sJob;            /* 0 none, 1 start the GPU back end, 2 run a list */
static uint32_t sJobTadr;
static int sJobTte, sInitResult;
static void run_chain(uint32_t tadr, int tte);

/* BT3_GS_RACE=1 (with the render thread): finds data of a frame's list that the game changes while the list is
   being drawn. The list's blocks are hashed when the game hands the list over and again when the drawing is
   done; a block that differs is reported with its address. */
static struct { uint32_t tag, data, qwc, id; uint64_t hash; } sRace[2][8192];
static uint32_t sRaceCount[2];

static void race_walk(uint32_t tadr, int which) {
    uint32_t stack[2], sp = 0, n = 0;
    int guard;

    for (guard = 0; guard < 8192; guard++) {
        const uint32_t *tag = (const uint32_t *)Port_Ptr(tadr), *data;
        uint32_t qwc = tag[0] & 0xFFFF, id = (tag[0] >> 28) & 7, addr = tag[1], i;
        uint64_t h = 1469598103934665603ull;
        int end = 0;

        switch (id) {
        case 0: data = (const uint32_t *)Port_Ptr(addr); end = 1; break;
        case 1: data = tag + 4; tadr += 16 + qwc * 16; break;
        case 2: data = tag + 4; tadr = addr; break;
        case 3: case 4: data = (const uint32_t *)Port_Ptr(addr); tadr += 16; break;
        case 5: data = tag + 4; if (sp < 2) { stack[sp++] = tadr + 16 + qwc * 16; } tadr = addr; break;
        case 6: data = tag + 4; if (sp > 0) { tadr = stack[--sp]; } else { end = 1; } break;
        default: data = tag + 4; end = 1; break;
        }
        for (i = 0; i < 4; i++) {
            h = (h ^ tag[i]) * 1099511628211ull;
        }
        for (i = 0; i < qwc * 4; i++) {
            h = (h ^ data[i]) * 1099511628211ull;
        }
        sRace[which][n].tag = Port_Addr(tag);
        sRace[which][n].data = Port_Addr(data);
        sRace[which][n].qwc = qwc;
        sRace[which][n].id = id;
        sRace[which][n].hash = h;
        n++;
        if (end) {
            break;
        }
    }
    sRaceCount[which] = n;
}

static void race_compare(void) {
    uint32_t i, shown = 0;
    if (sRaceCount[0] != sRaceCount[1]) {
        fprintf(stderr, "race: frame %u: the list had %u blocks when handed over and %u after drawing\n", sFrame, sRaceCount[0], sRaceCount[1]);
    }
    for (i = 0; i < sRaceCount[0] && i < sRaceCount[1] && shown < 6; i++) {
        if (sRace[0][i].hash != sRace[1][i].hash || sRace[0][i].tag != sRace[1][i].tag) {
            fprintf(stderr, "race: frame %u: block %u of %u changed while drawn: tag at %08x id %u, %u quadwords of data at %08x\n", sFrame, i,
                    sRaceCount[0], sRace[0][i].tag, sRace[0][i].id, sRace[0][i].qwc, sRace[0][i].data);
            shown++;
        }
    }
}

static void *render_thread(void *arg) {
    (void)arg;
    pthread_mutex_lock(&sLock);
    for (;;) {
        while (sJob == 0) {
            pthread_cond_wait(&sWake, &sLock);
        }
        if (sJob == 1) {
            sInitResult = GsGpu_Init();
        } else {
            uint32_t tadr = sJobTadr;
            int tte = sJobTte;
            pthread_mutex_unlock(&sLock);
            run_chain(tadr, tte);
            if (getenv("BT3_GS_RACE") != NULL) {
                race_walk(tadr, 1);
                race_compare();
            }
            pthread_mutex_lock(&sLock);
        }
        sJob = 0;
        pthread_cond_broadcast(&sDone);
    }
    return NULL;
}

/* Blocks until the render thread has nothing to do. */
static void render_wait(void) {
    pthread_mutex_lock(&sLock);
    while (sJob != 0) {
        pthread_cond_wait(&sDone, &sLock);
    }
    pthread_mutex_unlock(&sLock);
}

static void render_post(int job, uint32_t tadr, int tte) {
    pthread_mutex_lock(&sLock);
    sJob = job;
    sJobTadr = tadr;
    sJobTte = tte;
    pthread_cond_signal(&sWake);
    pthread_mutex_unlock(&sLock);
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* getenv for the renderer's files (gs_internal.h): remembered per name. The names are string literals, so the
   same call site always passes the same pointer and the search is a few pointer comparisons. */
#undef getenv
const char *Port_GetEnv(const char *name) {
    static struct { const char *name, *value; } known[256];
    static volatile int count;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    const char *value;
    int i, n = count;

    for (i = 0; i < n; i++) {
        if (known[i].name == name) {
            return known[i].value;
        }
    }
    value = getenv(name);
    pthread_mutex_lock(&lock);
    if (count < 256) {
        known[count].name = name;
        known[count].value = value;
        count++; /* published last: a reader never sees a half-written entry */
    }
    pthread_mutex_unlock(&lock);
    return value;
}
/* Each place a variable is asked for remembers its answer (the names are literals; the environment does not
   change while the game runs). Asked in the middle of drawing, the search in Port_GetEnv was 3% of a frame. */
#define getenv(name) (__extension__({ static const char *v_; static int k_; if (!k_) { v_ = Port_GetEnv(name); k_ = 1; } v_; }))

/* Which renderer: BT3_GS = "gpu" (the window), "1" (the software reference), "none" (nothing is drawn: tests).
   Without the variable a release program opens its window, so that it can be started by a double click; a
   developer's build draws nothing, as the checks expect. */
static const char *gs_mode(void) {
    extern volatile uint32_t gPortDataStripped; /* plat_mem.c: 1 in a release program */
    const char *m = getenv("BT3_GS");

    if (m == NULL) {
        return gPortDataStripped == 1 ? "gpu" : NULL;
    }
    return strcmp(m, "none") == 0 || strcmp(m, "off") == 0 || strcmp(m, "0") == 0 ? NULL : m;
}

static int gs_on(void) {
    static int on = -1;

    if (on < 0) {
        on = gs_mode() != NULL;
        tables_init();
        gs.prmodecont = 1; /* the GS starts with the attributes in PRIM */
        sDrawFrom = getenv("BT3_GS_FROM") != NULL ? atoi(getenv("BT3_GS_FROM")) : 0;
        sDumpFrame = getenv("BT3_GS_DUMP") != NULL ? atoi(getenv("BT3_GS_DUMP")) : -1;
        sDumpEnd = sDumpFrame + 1;
        if (getenv("BT3_GS_PROBE") != NULL) {
            sscanf(getenv("BT3_GS_PROBE"), "%d,%d", &sProbeX, &sProbeY);
        }
        if (on && strcmp(gs_mode(), "gpu") == 0) {
            /* BT3_GS_THREAD=1: the back end and the list run on the render thread (experimental: the game was seen
               to change data a list still refers to, which shows as a jumping camera). Default: this thread. */
            sThreaded = getenv("BT3_GS_THREAD") != NULL;
            if (sThreaded) {
                pthread_create(&sThread, NULL, render_thread, NULL);
                render_post(1, 0, 0);
                render_wait();
                sGpu = sInitResult;
            } else {
                sGpu = GsGpu_Init();
            }
        }
    }
    return on;
}

/* A transfer on the GIF channel itself (the game uses it for texture uploads outside the frame's list):
   `qwc` quadwords of GIF data at `addr`, or with chain = 1 a source chain of them starting at `addr`. */
void Port_GsGifChannel(uint32_t addr, uint32_t qwc, int chain) {
    int guard;

    if (!gs_on()) {
        return;
    }
    if (sThreaded) {
        render_wait(); /* the GS is one device: this transfer goes after the list that is being drawn */
    }
    if (!chain) {
        Gs_Gif((const uint8_t *)Port_Ptr(addr), qwc);
        return;
    }
    for (guard = 0; guard < 100000; guard++) {
        const uint32_t *tag = (const uint32_t *)Port_Ptr(addr);
        uint32_t n = tag[0] & 0xFFFF, id = (tag[0] >> 28) & 7, ref = tag[1];

        if (id == 0 || id == 3 || id == 4) {
            Gs_Gif((const uint8_t *)Port_Ptr(ref), n);
            addr += 16;
        } else {
            Gs_Gif((const uint8_t *)(tag + 4), n);
            addr = id == 2 ? ref : addr + 16 + n * 16;
        }
        if (id == 0 || id == 7) {
            break;
        }
    }
}

/* Carries out a source-chain transfer on VIF1 that starts at `tadr` (PS2 address = host address). */
void Port_GsVif1Chain(uint32_t tadr, int tte) {
    static uint64_t next, start, sum, worst, sumGame, sumList, sumTex, sumPipe, sumEnd, perMin = ~0ull, perMax;
    static unsigned n, over;
    uint64_t t, tChain;

    if (!gs_on()) {
        return;
    }
    if (!sGpu) {
        run_chain(tadr, tte);
        return;
    }
    tChain = now_ns();
    if (sThreaded) {
        render_wait(); /* the previous list must be finished before this one starts (the PS2's sceGsSyncPath) */
    } else {
        run_chain(tadr, tte);
    }
    /* The frame's work ends here. Time it (BT3_GS_VERBOSE), then keep 30 frames per second. */
    t = now_ns();
    if (start != 0) {
        extern unsigned long long gPortSleptNs;
        uint64_t waited = (uint64_t)gPortSleptNs;
        uint64_t work = t - start > waited ? t - start - waited : 0; /* without the waiting for the vertical blank */
        gPortSleptNs = 0;
        {   /* a frame over budget: where the time went and what was created in it */
            extern unsigned gGpuNewTex, gGpuNewTexPixels, gGpuNewPipes;
            extern uint64_t gGpuTexNs, gGpuPipeNs, gGpuEndNs;
            if (work > 33366700ull && getenv("BT3_GS_VERBOSE") != NULL) {
                fprintf(stderr, "slow: frame %u: %.1f ms = game %.1f ms + display list %.1f ms; %u new textures (%u pixels), %u new pipelines\n",
                        sFrame, (double)work / 1e6, (double)(tChain - start) / 1e6, (double)(t - tChain) / 1e6, gGpuNewTex, gGpuNewTexPixels,
                        gGpuNewPipes);
                fprintf(stderr, "slow:   of the display list time: texture decoding %.1f ms, pipeline creation %.1f ms, submitting the frame %.1f ms\n",
                        (double)gGpuTexNs / 1e6, (double)gGpuPipeNs / 1e6, (double)gGpuEndNs / 1e6);
            }
            /* per second: where the work goes (the game's own code, walking the list, and of that the GPU side) */
            sumGame += tChain - start > waited ? tChain - start - waited : 0;
            sumList += t - tChain;
            sumTex += gGpuTexNs;
            sumPipe += gGpuPipeNs;
            sumEnd += gGpuEndNs;
            gGpuNewTex = gGpuNewTexPixels = gGpuNewPipes = 0;
            gGpuTexNs = gGpuPipeNs = gGpuEndNs = 0;
        }
        if (getenv("BT3_BURN_MS") != NULL) { /* testing: a slower machine, by burning time in every frame */
            uint64_t until = now_ns() + (uint64_t)atoi(getenv("BT3_BURN_MS")) * 1000000ull;
            while (now_ns() < until) {
            }
        }
        sum += work;
        if (work > worst) { worst = work; }
        if (work > 33366700ull) { over++; }
        if (++n == 60) {
            if (getenv("BT3_GS_VERBOSE") != NULL) {
                fprintf(stderr, "time: frame %u: work per frame: average %.1f ms, worst %.1f ms, %u of 60 over the 33.4 ms budget\n",
                        sFrame, (double)sum / 60e6, (double)worst / 1e6, over);
                fprintf(stderr, "time:   of the average: game code %.1f ms, display list %.1f ms (of which: texture decoding %.1f, "
                                "pipeline creation %.1f, ending and submitting the frame %.1f)\n",
                        (double)sumGame / 60e6, (double)sumList / 60e6, (double)sumTex / 60e6, (double)sumPipe / 60e6, (double)sumEnd / 60e6);
            }
            if (getenv("BT3_GS_VERBOSE") != NULL) {
                fprintf(stderr, "time:   frames lasted %.1f to %.1f ms (33.4 in a fight, 16.7 in the menus)\n", (double)perMin / 1e6, (double)perMax / 1e6);
            }
            n = 0; sum = 0; worst = 0; over = 0;
            sumGame = sumList = sumTex = sumPipe = sumEnd = 0;
            perMin = ~0ull;
            perMax = 0;
        }
    }
    /* pacing is done at the vertical blank (Port_VBlank in plat_stub.c): 60 per second, the game waits for one
       per menu frame and two per battle frame */
    (void)next;
    t = now_ns();
    if (start != 0) { /* the frame from start to start, waiting included */
        if (t - start < perMin) { perMin = t - start; }
        if (t - start > perMax) { perMax = t - start; }
    }
    start = t;
    if (sThreaded) {
        if (getenv("BT3_GS_RACE") != NULL) {
            race_walk(tadr, 0);
        }
        render_post(2, tadr, tte);
    }
}

/* Executes one frame's list: the DMA chain at `tadr` on VIF1, then the end-of-frame work of the back end. */
static void run_chain(uint32_t tadr, int tte) {
    uint32_t stack[2], sp = 0;
    int guard;

    for (guard = 0; guard < 100000; guard++) {
        const uint32_t *tag = (const uint32_t *)Port_Ptr(tadr);
        uint32_t qwc = tag[0] & 0xFFFF, id = (tag[0] >> 28) & 7, addr = tag[1]; /* a game address: all 32 bits */
        const uint32_t *data;
        int end = 0;

        switch (id) {
        case 0: data = (const uint32_t *)Port_Ptr(addr); end = 1; break;                 /* REFE */
        case 1: data = tag + 4; tadr += 16 + qwc * 16; break;                             /* CNT */
        case 2: data = tag + 4; tadr = addr; break;                                       /* NEXT */
        case 3: case 4: data = (const uint32_t *)Port_Ptr(addr); tadr += 16; break;      /* REF, REFS */
        case 5: data = tag + 4; if (sp < 2) { stack[sp++] = tadr + 16 + qwc * 16; } tadr = addr; break; /* CALL */
        case 6: data = tag + 4; if (sp > 0) { tadr = stack[--sp]; } else { end = 1; } break;          /* RET */
        default: data = tag + 4; end = 1; break;                                          /* END */
        }
        if (DUMPING) {
            fprintf(stderr, "  dma tag at %08x: id %u qwc %u addr %08x | %08x %08x (depth %u)\n", (unsigned)Port_Addr(tag), id, qwc, addr, tag[2], tag[3], sp);
        }
        sStat[0]++;
        if (tte) {
            vif(tag + 2, 2);
        }
        vif(data, qwc * 4);
        if (end) {
            break;
        }
    }
    if (getenv("BT3_GS_VERBOSE") != NULL && (sFrame < 4 || sFrame % 60 == 0)) {
        fprintf(stderr, "gs: frame %u: %u DMA tags, %u VIF codes, %u DIRECT qwords, %u GIF tags, %u register writes, %u vertices, "
                        "%u image qwords, %d targets\n", sFrame, sStat[0], sStat[1], sStat[2], sStat[3], sStat[4], sStat[5],
                sStat[6], sTargetCount);
    }
    if (DUMPING) {
        static const int pt[5][2] = {{360, 330}, {362, 331}, {100, 100}, {400, 250}, {364, 300}};
        int k;
        for (k = 0; k < 5; k++) {
            fprintf(stderr, "  end of frame at (%d,%d): frame %08x, depth memory %08x\n", pt[k][0], pt[k][1],
                    vram_rw(0, 8, 0, (uint32_t)pt[k][0], (uint32_t)pt[k][1], 0, 0), vram_rw(0x1C00, 8, 0x30, (uint32_t)pt[k][0], (uint32_t)pt[k][1], 0, 0));
        }
    }
    if (DUMPING) {
        fprintf(stderr, "  pixels: %u outside scissor, %u failed alpha test, %u failed depth test, %u written\n", sPix[0], sPix[1], sPix[2], sPix[3]);
    }
    memset(sPix, 0, sizeof(sPix));
    memset(sStat, 0, sizeof(sStat));
    GsVu1_FrameEnd();
    if (sGpu) {
        GsGpu_FrameEnd();
    }
    screenshot();
    if (sMissingTex != 0 && getenv("BT3_GS_VERBOSE") != NULL) {
        fprintf(stderr, "gs: frame %u: %u texel reads from textures that were never uploaded\n", sFrame, sMissingTex);
    }
    sMissingTex = 0;
}

/* The game reads a piece of a frame buffer back (sceGsExecStoreImage; the cross-fade of the fight's scenes takes the
   frame being shown, 512 x 224 at a time). `bp` in units of 64 pixels: 0xE00 a frame buffer (32 a page), 8 a row of
   512. Delivered as 3 bytes a pixel, top row first.
     - software renderer: from its GS memory;
     - GPU back end: the frame buffer's picture is read from the card once and kept for the calls that follow in the
       same frame (two halves), reduced to the GS's 512 x 448;
     - nothing drawn (tests) or the back end on a thread of its own: black, and the game is not told otherwise. */
extern int GsGpu_ReadFrame(uint32_t fbp, uint8_t *rgba);
extern int GsGpu_Snapshot(uint32_t fbp);
void Gs_StoreImage(unsigned bp, unsigned w, unsigned h, unsigned char *rgb) {
    /* gs_draw.c */
    static uint8_t kept[512 * 448 * 4];
    static unsigned keptFrame = ~0u, keptFbp = ~0u;
    unsigned fbp = bp / 0xE00 * 0x70, y0 = bp % 0xE00 / 8, x, y;

    if (w > 512) { w = 512; }
    memset(rgb, 0, (size_t)w * h * 3);
    if (getenv("BT3_GS_VERBOSE") != NULL || getenv("BT3_STORE_LOG") != NULL) {
        fprintf(stderr, "gs: frame %u: the game reads %ux%u back from buffer %#x, row %u\n", sFrame, w, h, fbp, y0);
    }
    if (sGpu) {
        if (sThreaded) {
            return;
        }
        {
            /* First choice: the frame stays on the card as it was drawn and the cross-fade draws from that (the
               game is handed black, which it uploads and never shows). BT3_XFADE_READ=1: the game's own way. */
            static unsigned snapFrame = ~0u, snapFbp = ~0u;
            if (getenv("BT3_XFADE_READ") == NULL) {
                if (snapFrame == sFrame && snapFbp == fbp) {
                    return;
                }
                if (GsGpu_Snapshot(fbp)) {
                    snapFrame = sFrame;
                    snapFbp = fbp;
                    return;
                }
            }
        }
        if (keptFrame != sFrame || keptFbp != fbp) {
            if (!GsGpu_ReadFrame(fbp, kept)) {
                return;
            }
            keptFrame = sFrame;
            keptFbp = fbp;
        }
        for (y = 0; y < h && y0 + y < 448; y++) {
            for (x = 0; x < w; x++) {
                memcpy(rgb + (y * w + x) * 3, kept + ((y0 + y) * 512 + x) * 4, 3);
            }
        }
    } else if (gs_mode() != NULL) {
        for (y = 0; y < h && y0 + y < 448; y++) {
            for (x = 0; x < w; x++) {
                uint32_t c = vram_rw(fbp << 5, 8, 0, x, y0 + y, 0, 0);
                memcpy(rgb + (y * w + x) * 3, &c, 3);
            }
        }
    }
}

/* ------------------------------------------------------------------------------------------------ Infinite World runtime */
/* VIF1 data as the runtime's DMA engine delivers it */
#ifdef IW_PC_DEBUG
extern int g_dqrec;   /* (gs.c: IW_DQREC, the draw thread's work recorded) */
void dqrec_note(int op, const void *p, uint32_t n);
#endif
void GsRef_Vif1(const uint32_t *w, uint32_t count) {
    if (!gs_on())
        return;
#ifdef IW_PC_DEBUG
    if (g_dqrec)
        dqrec_note(1, w, count);
#endif
    vif(w, count);
}
/* (gs.c: the VIF waiting for no data, so that a DMA tag's two NOP codes may be passed over unseen: ~4 tags without
   data an object of the effects' kind, each a call through vif before) */
int GsRef_Vif1Idle(void) {
    return (s_vif_direct | s_vif_need) == 0;
}

/* GIF data (PATH3 transfers, PATH2 through VIF1 DIRECT goes through vif()) */
void GsRef_Gif(const uint8_t *p, uint32_t qwc) {
    if (!gs_on())
        return;
#ifdef IW_PC_DEBUG
    if (g_dqrec)
        dqrec_note(2, p, qwc);
#endif
    gs_stage_gif(p, qwc);
}
/* the picture on screen: the frame buffer DISPFB points at, as RGBA, w x h (from the display registers) */
extern uint32_t gs_priv_read32(uint32_t a);
uint32_t gs_disp_read32(uint32_t a);
static uint32_t sShow[640 * 512];
void plat_present_picture(const uint32_t *rgba, int w, int h);
static void show_display(void) {
    uint32_t pmode = gs_disp_read32(0x12000000);
    uint32_t off = (pmode & 2) ? 0x90 : 0x70;   /* circuit 2 if enabled, else 1 */
    uint64_t dispfb = gs_disp_read32(0x12000000 + off) | (uint64_t)gs_disp_read32(0x12000004 + off) << 32;
    uint64_t display = gs_disp_read32(0x12000010 + off) | (uint64_t)gs_disp_read32(0x12000014 + off) << 32;
    uint32_t fbp = (uint32_t)(dispfb & 0x1FF), fbw = (uint32_t)((dispfb >> 9) & 0x3F), psm = (uint32_t)((dispfb >> 15) & 0x1F);
    uint32_t dbx = (uint32_t)((dispfb >> 32) & 0x7FF), dby = (uint32_t)((dispfb >> 43) & 0x7FF);
    uint32_t magh = (uint32_t)((display >> 23) & 15) + 1, magv = (uint32_t)((display >> 27) & 3) + 1;
    uint32_t dw = (uint32_t)((display >> 32) & 0xFFF) + 1, dh = (uint32_t)((display >> 44) & 0x7FF) + 1;
    int w = (int)(dw / magh), h = (int)(dh / magv);
    if (fbw == 0) fbw = 10;
    if (w <= 0 || w > 640) w = 640;
    if (h <= 0 || h > 512) h = 448;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint32_t c = vram_rw(fbp << 5, fbw, psm, (uint32_t)x + dbx, (uint32_t)y + dby, 0, 0);
            if (Gs_PsmBits(psm) == 16)
                c = (c & 31) << 3 | ((c >> 5) & 31) << 11 | ((c >> 10) & 31) << 19;
            sShow[y * w + x] = c | 0xFF000000u;
        }
    plat_present_picture(sShow, w, h);
}

/* the end of a displayed frame (the runtime calls it at the vertical blank when something was drawn): the VU1's
   part here, the GS's (GsRef_FrameEndGs) after the GS has had all of the frame (gs.c: on the GS thread) */
void GsRef_FrameEnd(void) {
    if (!gs_on())
        return;
#ifdef IW_PC_DEBUG
    if (g_dqrec)
        dqrec_note(3, NULL, 0);
#endif
    GsVu1_FrameEnd();
}
void GsRef_FrameEndGs(void) {
    static unsigned n;
    if (!gs_on())
        return;
    if (sGpu)
        GsGpu_FrameEnd();
    else if (n++ % 3 == 0)   /* the picture is converted every third frame (it is slow in software) */
        show_display();
    memset(sPix, 0, sizeof(sPix));
    memset(sStat, 0, sizeof(sStat));
    screenshot();
}
int GsRef_On(void) { return gs_on(); }
