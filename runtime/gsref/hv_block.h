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
#endif
