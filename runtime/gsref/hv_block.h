/* The homogeneous fast path's blocks (tools/vu/vuhfp.py writes them, gs_vu1.c's hfp_call puts them in the GS
   stream): n vertices of 9 words each, x y z w (before the division by w), s t q, colour, fog (and the ADC bit at
   bit 8). Two layouts (the header's flags): one vertex after another (36 bytes each), or (flags & 4) four
   vertices at a time field by field (9 vectors, 144 bytes a group), vertex v at slot v + ((flags >> 3) & 3). */
#ifndef HV_BLOCK_H
#define HV_BLOCK_H
#include <stdint.h>
#include <string.h>

#define HV_CULL 1u     /* triangles wound clockwise are not drawn (the outlines' facing test) */
#define HV_STU 2u      /* s t q not divided by w (the GPU interpolates them as they are) */
#define HV_SOA 4u      /* the four at a time layout; bits 3-4 the slot offset */
#define HV_ARENA 32u   /* the vertices are in the GPU arena already (the draw thread put them there): the block's data
                          is their ADC bits (16 bytes, one a vertex), the first record's index there and the arena's
                          records handed out after them (counting on) */

/* the block's data size in bytes, for n vertices */
static inline uint32_t hv_bytes(uint32_t n, uint32_t flags) {
    if (flags & HV_SOA)
        return (n + ((flags >> 3) & 3u) + 3u) / 4u * 144u;
    return (n * 36u + 15u) & ~15u;
}

/* vertex v's 9 words */
static inline void hv_vertex(const uint8_t *data, uint32_t flags, uint32_t v, uint32_t w[9]) {
    if (flags & HV_SOA) {
        uint32_t slot = v + ((flags >> 3) & 3u);
        const uint8_t *b = data + 144u * (slot >> 2) + 4u * (slot & 3u);
        for (int j = 0; j < 9; j++)
            memcpy(&w[j], b + 16 * j, 4);
    } else {
        memcpy(w, data + 36u * v, 36);
    }
}

/* the block's flags from what the fast path returned (bit 31 facing, 30 s t q undivided, 29 the SoA layout with
   its slot offset at bits 27-28) */
static inline uint32_t hv_flags(uint32_t r) {
    uint32_t f = (r >> 31) | ((r >> 29) & 2u);
    if (r & 0x20000000u)
        f |= HV_SOA | (((r >> 27) & 3u) << 3);
    return f;
}

/* ---- Native blocks (build 207, gs_vu1.c's native draws): the batches of one of the fight's programs whose
   arithmetic the GPU's vertex programs do. The data: an NvHead (the program's constants), the raw vertices of the
   strips sent in full (48 bytes each: quadwords 1-3 of the VU's batch, the position, the normal or colour, s t q;
   NvHead.ni of them), then the strips (a word each, NvHead.ns of them, padded to 16 bytes: the vertex count, and at
   bits 16-31 NV_INLINE, its vertices next in the block, or the id of a strip sent in full earlier in the picture whose
   vertices they are: the strips sent in full numbered from 0 at each picture, by both threads). Each strip is one
   batch: triangles, or a triangle strip from its first vertex (the GS's PRIM written again before it), culled as its
   own. The header's n: all the strips' vertices. ---- */
#define NV_INLINE 0xFFFFu
#define NV_IDS 8192u   /* (ids at or above it are never referred to) */
#define HV_NATIVE 64u
/* (build 208) NV_DIRECT: the strips' vertices are in the GPU's raw ring already (the draw thread copied them there,
   gs_gles.c gpu_raw_take): no vertices in the block (NvHead.ni 0), each strip two words, its count | (q 1 at all its
   vertices) << 15 and its first vertex's index in the arena's buffer; NvHead.pad the ring's vertices handed out
   after the block (counting on) */
#define NV_DIRECT 128u
/* the kinds (the programs, every entry): 6fcc31fd, 19b3e9d3 (the characters' cel shading), 5108cf4a (the stage), 9d7b9307
   (x and y not divided by w: the shadow's map), d8bfbb85 (the outline: the position pushed out along the normal);
   (build 227) 15b82280: a stage's as 5108cf4a's with its fog by the vertex's depth, max(min((M70.w - w) * M70.z, M70.x),
   M70.y) in 12.4 (the stage of r223k / r226f, 14% of the draw thread's core in r226f's profile through the fast path; the
   Rocky Area); 2d19851e: a stage's as 5108cf4a's with s and t moved by M65.x / y (the Time Chamber and two more);
   (build 228) 97a70143: a texture projected on the stage (the island, the Tournament): s t q the second matrix VF5-8
   times the position, the colour M73, the fog byte 1 (the program's FTOI4 of w / w) */
enum { NV_NONE, NV_FLAT, NV_CEL, NV_STAGE, NV_SCALED, NV_OUTLINE, NV_STAGEF, NV_STAGEU, NV_PROJ, NV_KINDS };
typedef struct NvHead {
    float m[4][4];      /* VF1-4: the position's matrix (columns) */
    float l[4][4];      /* VF5-8: the cel ramp's matrix (NV_CEL), s t q's (NV_PROJ); NV_STAGEF: l[0] M70 (the fog's constants);
                           0 otherwise */
    float c[4];         /* M73: the colour (NV_STAGE: the factor quadword 2 is multiplied by) */
    float k[2];         /* NV_CEL: M155.w (the ramp's scale), M72.w (its t); NV_OUTLINE: M72.w (how far out); NV_STAGEU: M65.x / y
                           (added to s / t); 0 otherwise */
    uint32_t fog;       /* M70.x & 0xFFFF: the fog byte at bits 4-11, ADC at bit 15 (no triangle drawn) */
    uint32_t kind;
    uint32_t ns, n;     /* (written as the block is finished: its strips and vertices) */
    uint32_t ni;        /* the vertices sent in full */
    uint32_t pad;
} NvHead;               /* 176 bytes; the first NV_UCMP of them are what the GPU's programs take */
#define NV_HEAD 176u
#define NV_UCMP 160u
/* a native vertex as the GPU's programs make it (q: its quadwords 1-3), as the fast path's 9 words; the reference
   for the PC's checks and for the programs' arithmetic (gs_gles.c's k_vs_nat) */
static inline void nv_vertex(const NvHead *u, const float *q, uint32_t w[9]) {
    float p[4], st[3];
    if (u->kind == NV_OUTLINE) {
        float e[3] = {q[0] + q[4] * u->k[0], q[1] + q[5] * u->k[0], q[2] + q[6] * u->k[0]};
        for (int i = 0; i < 4; i++)
            p[i] = u->m[3][i] * q[3] + u->m[0][i] * e[0] + u->m[1][i] * e[1] + u->m[2][i] * e[2];
    } else {
        for (int i = 0; i < 4; i++)
            p[i] = u->m[0][i] * q[0] + u->m[1][i] * q[1] + u->m[2][i] * q[2] + u->m[3][i] * q[3];
    }
    if (u->kind == NV_SCALED) {
        p[0] *= p[3];
        p[1] *= p[3];
    }
    if (u->kind == NV_CEL) {
        float t = u->l[0][0] * q[4] + u->l[1][0] * q[5] + u->l[2][0] * q[6] + u->l[3][0] * q[7];
        t = (t + 1.0f) * u->k[0];
        st[0] = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
        st[1] = u->k[1];
        st[2] = 1.0f;
    } else if (u->kind == NV_PROJ) {
        for (int i = 0; i < 3; i++)
            st[i] = u->l[0][i] * q[0] + u->l[1][i] * q[1] + u->l[2][i] * q[2] + u->l[3][i] * q[3];
    } else if (u->kind == NV_STAGEU) {
        st[0] = q[8] + u->k[0]; st[1] = q[9] + u->k[1]; st[2] = q[10];
    } else {
        st[0] = q[8]; st[1] = q[9]; st[2] = q[10];
    }
    if (st[2] == 0.0f) st[2] = 1.0f;
    uint8_t cb[4];
    for (int i = 0; i < 4; i++) {
        float c = u->kind == NV_STAGE || u->kind == NV_STAGEF || u->kind == NV_STAGEU ? q[4 + i] * u->c[i] : u->c[i];
        cb[i] = (uint8_t)((int32_t)c & 0xFF);
    }
    memcpy(&w[0], p, 16);
    memcpy(&w[4], st, 12);
    memcpy(&w[7], cb, 4);
    if (u->kind == NV_STAGEF) {   /* (FTOI4 of the clamped value: its bits 4-11 the GS's fog) */
        float f = (u->l[0][3] - p[3]) * u->l[0][2];
        f = f < u->l[0][0] ? f : u->l[0][0];
        f = f > u->l[0][1] ? f : u->l[0][1];
        int32_t fi = (int32_t)(f * 16.0f);
        w[8] = ((uint32_t)fi >> 4) & 0xFFu;
    } else
        w[8] = ((u->fog >> 4) & 0xFFu) | ((u->fog >> 15) & 1u) << 8;
}
#endif
