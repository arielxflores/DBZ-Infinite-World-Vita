/*
 * The game's quadword copy loops, natively (config/hle.txt). Recompiled, the 64-byte loop at 0x127f20 is split in
 * two functions by the map (the loop body and the loop test), so every 64 bytes cost two calls with the registers
 * put back into the CPU state and read again. These do what the loops do, register for register: the counts,
 * the pointers as the last instruction left them (32-bit adds, sign-extended), t0-t3 holding the last quadwords
 * loaded (all 128 bits), v0 the destination's end.
 */
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "pc_debug.h"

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

/* The game's memset (0x11def8) and memcpy (0x11dd40), natively (build 163; the linker's --wrap, Makefile): recompiled,
   memset was the game thread's most sampled function in a host fight (3%: per-step clears), each 32 bytes two
   quadword stores and an interrupt check, and memcpy below it. Here the range is mapped once (main memory or its
   uncached mirrors) and set or copied by the C library; anything else (the scratchpad, hardware registers, a range
   that leaves main memory, overlapping copies, a count above 32 bits) goes to the recompiled function as before. The
   registers are left as the loops leave them: v0 the destination, v1 its end, a2 -1 (and memcpy's a0 -1, a1 the
   source's end), t0-t2 as the long path leaves them. IW_HLE_MEM=0: the recompiled ones; IW_HLE_MEM_CHECK=1 (PC): each
   call also run recompiled on a copy of the memory it writes, and compared. */

void __real_F_0011def8(CPU *restrict c, uint8_t *restrict m);
void __real_F_0011dd40(CPU *restrict c, uint8_t *restrict m);

static int s_hle_mem = -1;
volatile uint32_t g_hle_mem_calls[2], g_hle_mem_real[2];
volatile uint64_t g_hle_mem_bytes[2];

/* where [a, a + n) is in main memory (directly or through an uncached mirror), else NULL */
static inline uint8_t *map_range(uint8_t *m, uint32_t a, uint32_t n) {
    uint32_t u = a;
    if (u >= IW_RAM_SIZE) {
        u = IW_UCAB(u);
        if (u >= IW_RAM_SIZE)
            return NULL;
    }
    if (n > IW_RAM_SIZE - u)
        return NULL;
    return m + u;
}

static inline int hle_mem_on(void) {
    if (__builtin_expect(s_hle_mem < 0, 0))
        s_hle_mem = !(getenv("IW_HLE_MEM") && atoi(getenv("IW_HLE_MEM")) == 0);
    return s_hle_mem;
}


#ifdef IW_PC_DEBUG
/* (PC, IW_HLE_MEM_CHECK=1: the recompiled function run first from the same registers, its memory written saved and put
   back, then the native one; the bytes written and the registers it leaves compared) */
static void hle_mem_check(int which, CPU *c, uint8_t *m, void (*real)(CPU *, uint8_t *), void (*mine)(CPU *, uint8_t *)) {
    static CPU before, after;
    static unsigned n_, bad;
    uint32_t dst = c->r[4].w[0], n = c->r[6].w[0];
    uint8_t *p = c->r[6].w[1] == 0 && n ? map_range(m, dst, n) : NULL;
    if (!p || n > (8u << 20)) { mine(c, m); return; }
    uint8_t *keep = malloc(n), *got = malloc(n);
    memcpy(keep, p, n);
    memcpy(&before, c, sizeof before);
    real(c, m);
    memcpy(&after, c, sizeof after);
    memcpy(got, p, n);
    memcpy(p, keep, n);
    memcpy(c, &before, sizeof before);
    mine(c, m);
    const char *what = memcmp(got, p, n) ? "memory" : NULL;
    if (what && bad < 20) {
        uint32_t at = 0;
        while (at < n && got[at] == p[at]) at++;
        rt_log("hle mem check: %s memory differs at +%u of %u (dst %08x src %08x): recompiled %02x native %02x (byte %08x)", which ? "memcpy" : "memset", at, n,
               dst, before.r[5].w[0], got[at], p[at], which ? 0u : before.r[5].w[0]);
    }
    static const int regs[] = {2, 3, 4, 5, 6, 7, 8, 9, 10};
    for (unsigned k = 0; !what && k < sizeof regs / sizeof regs[0]; k++) {
        int r = regs[k];
        if (which == 0 && (r == 4 || r == 5)) continue;   /* (memset leaves a0 / a1) */
        if (c->r[r].w[0] != after.r[r].w[0] || (r != 8 && c->r[r].w[1] != after.r[r].w[1])) what = "register";
        if (what && bad < 20)
            rt_log("hle mem check: %s r%d %08x %08x against %08x %08x (n %u dst %08x)", which ? "memcpy" : "memset", r, c->r[r].w[0],
                   c->r[r].w[1], after.r[r].w[0], after.r[r].w[1], n, dst);
    }
    n_++;
    if (what) bad++;
    if (n_ % 20000 == 0) rt_log("hle mem check: %u calls, %u different", n_, bad);
    free(keep);
    free(got);
}
#endif
static void hle_memset(CPU *restrict c, uint8_t *restrict m);
static void hle_memcpy(CPU *restrict c, uint8_t *restrict m);
void __wrap_F_0011def8(CPU *restrict c, uint8_t *restrict m) {
#ifdef IW_PC_DEBUG
    static int chk = -1;
    if (chk < 0) chk = getenv("IW_HLE_MEM_CHECK") != NULL;
    if (chk && hle_mem_on()) { hle_mem_check(0, c, m, __real_F_0011def8, hle_memset); return; }
#endif
    hle_memset(c, m);
}
void __wrap_F_0011dd40(CPU *restrict c, uint8_t *restrict m) {
#ifdef IW_PC_DEBUG
    static int chk = -1;
    if (chk < 0) chk = getenv("IW_HLE_MEM_CHECK") != NULL;
    if (chk && hle_mem_on()) {
        uint32_t s = c->r[5].w[0], dd = c->r[4].w[0], n = c->r[6].w[0];
        if (!(s < dd + n && dd < s + n)) { hle_mem_check(1, c, m, __real_F_0011dd40, hle_memcpy); return; }
    }
#endif
    hle_memcpy(c, m);
}
static void hle_memset(CPU *restrict c, uint8_t *restrict m) {
    uint32_t dst = c->r[4].w[0], val = c->r[5].w[0], n = c->r[6].w[0];
    uint8_t *p = NULL;
    if (!hle_mem_on() || c->r[6].w[1] != 0 || (n && !(p = map_range(m, dst, n)))) {
        g_hle_mem_real[0]++;
        __real_F_0011def8(c, m);
        return;
    }
    g_hle_mem_calls[0]++;
    g_hle_mem_bytes[0] += n;
    if (n)
        memset(p, (int)(val & 0xFF), n);
    /* (the registers: the long path (8 or more, dst on 16) leaves t1 the byte, t2 n < 32, t0 the pattern, a3 the
       end of the whole double words; every path v1 the end and a2 -1) */
    if (n >= 8 && !(dst & 15)) {
        uint32_t b = val & 0xFF, pat = b * 0x01010101u;
        set32(c, 9, b);
        c->r[10].w[0] = n < 32; c->r[10].w[1] = 0;
        set32(c, 7, dst + (n & ~7u));
        if (n >= 32) {
            c->r[8].w[0] = pat; c->r[8].w[1] = pat; c->r[8].w[2] = pat; c->r[8].w[3] = pat;
        } else {
            c->r[8].w[0] = b * 0x0101u; c->r[8].w[1] = 0;
        }
    } else if (n >= 8)
        set32(c, 7, dst);   /* (the misaligned branch's delay slot) */
    c->r[2].w[0] = dst; c->r[2].w[1] = c->r[4].w[1];
    set32(c, 3, dst + n);
    set32(c, 6, 0xFFFFFFFFu);
}

static void hle_memcpy(CPU *restrict c, uint8_t *restrict m) {
    uint32_t dst = c->r[4].w[0], src = c->r[5].w[0], n = c->r[6].w[0];
    uint8_t *pd = NULL, *ps = NULL;
    if (!hle_mem_on() || c->r[6].w[1] != 0 ||
        (n && (!(pd = map_range(m, dst, n)) || !(ps = map_range(m, src, n)) || (pd < ps + n && ps < pd + n)))) {
        g_hle_mem_real[1]++;
        __real_F_0011dd40(c, m);
        return;
    }
    g_hle_mem_calls[1]++;
    g_hle_mem_bytes[1] += n;
    if (n)
        memcpy(pd, ps, n);
    if (n >= 32 && !((src | dst) & 15))
        set32(c, 7, dst + (n & ~7u));
    c->r[8].w[0] = dst; c->r[8].w[1] = c->r[4].w[1];   /* (its first instruction: t0 = a0) */
    c->r[2].w[0] = dst; c->r[2].w[1] = c->r[4].w[1];
    set32(c, 3, dst + n);
    set32(c, 4, 0xFFFFFFFFu);
    set32(c, 5, src + n);
    set32(c, 6, 0xFFFFFFFFu);
}
