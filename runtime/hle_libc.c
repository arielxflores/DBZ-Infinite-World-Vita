/*
 * The game's quadword copy loops, natively (config/hle.txt). Recompiled, the 64-byte loop at 0x127f20 is split in
 * two functions by the map (the loop body and the loop test), so every 64 bytes cost two calls with the registers
 * put back into the CPU state and read again. These do what the loops do, register for register: the counts,
 * the pointers as the last instruction left them (32-bit adds, sign-extended), t0-t3 holding the last quadwords
 * loaded (all 128 bits), v0 the destination's end.
 */
#include "rt.h"

static inline void set32(CPU *c, int r, uint32_t v) {
    c->r[r].w[0] = v;
    c->r[r].w[1] = SX(v);   /* (bits 64-127 kept, as by any 32-bit instruction) */
}

/* 0x127f20: copy a2 blocks of 64 bytes from a1 to a0 (each block loaded whole, then stored) */
void hle_qcopy64(CPU *restrict c, uint8_t *restrict m) {
    uint32_t a0 = c->r[4].w[0], a1 = c->r[5].w[0];
    int64_t a2 = (int64_t)U64(c->r[6].w[0], c->r[6].w[1]);
    for (;;) {
        int go = a2 > 0;            /* bgtz a2 */
        a1 += 64;                   /* (its delay slot) */
        if (!go)
            break;
        a2 = (int32_t)((uint32_t)a2 - 1u);
        LQ(m, a1 - 64, &c->r[8]);
        LQ(m, a1 - 48, &c->r[9]);
        LQ(m, a1 - 32, &c->r[10]);
        LQ(m, a1 - 16, &c->r[11]);
        SQ(m, a0, &c->r[8]);
        SQ(m, a0 + 16, &c->r[9]);
        SQ(m, a0 + 32, &c->r[10]);
        SQ(m, a0 + 48, &c->r[11]);
        a0 += 64;
    }
    set32(c, 4, a0);
    set32(c, 5, a1);
    c->r[6].w[0] = (uint32_t)a2;
    c->r[6].w[1] = (uint32_t)((uint64_t)a2 >> 32);
    set32(c, 2, a0);
}

/* 0x127eb0: copy a2 quadwords from a1 to a0: blocks of four, then the rest one by one (that loop loads one
   quadword ahead, so it reads one past the end) */
void hle_qcopy(CPU *restrict c, uint8_t *restrict m) {
    uint32_t a0 = c->r[4].w[0], a1 = c->r[5].w[0], n = c->r[6].w[0];
    uint32_t a3 = n >> 2;          /* srl a3, a2, 2 */
    uint32_t a2 = n & 3;           /* andi a2, a2, 3 */
    while ((int32_t)a3 > 0) {      /* bgtzl a3 (addi a3, a3, -1 when taken) */
        a3--;
        LQ(m, a1, &c->r[8]);
        LQ(m, a1 + 16, &c->r[9]);
        LQ(m, a1 + 32, &c->r[10]);
        LQ(m, a1 + 48, &c->r[11]);
        SQ(m, a0, &c->r[8]);
        SQ(m, a0 + 16, &c->r[9]);
        SQ(m, a0 + 32, &c->r[10]);
        SQ(m, a0 + 48, &c->r[11]);
        a0 += 64;
        a1 += 64;
    }
    LQ(m, a1, &c->r[8]);           /* (blez a2's delay slot) */
    if ((int32_t)a2 > 0) {
        int go;
        do {
            a2--;
            SQ(m, a0, &c->r[8]);
            a0 += 16;
            LQ(m, a1 + 16, &c->r[8]);
            go = (int32_t)a2 > 0;
            a1 += 16;
        } while (go);
    }
    set32(c, 4, a0);
    set32(c, 5, a1);
    c->r[6].w[0] = a2;
    c->r[6].w[1] = 0;
    set32(c, 7, a3);
    set32(c, 2, a0);
}
