/*
 * IW_SELFTEST=1 (host build): run some of the game's own library functions, recompiled, on test inputs and
 * compare with the host's C library. A check of the recompiler on real code: integer, 64-bit, memory, float.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "target.h"

#define SCRATCH 0x01800000u

static CPU s_c;
static int s_fail, s_pass;

static void setup(void) {
    memset(&s_c, 0, sizeof s_c);
    s_c.r[28].w[0] = IW_GP;
    s_c.r[29].w[0] = 0x01F00000 - 0x100;
    s_c.vf[0].f[3] = 1.0f;
}

static void put_str(uint32_t a, const char *s) { memcpy(gptr(a), s, strlen(s) + 1); }

static void check(const char *what, long long got, long long want) {
    if (got != want) {
        rt_log("selftest FAIL %s: got %lld (0x%llx), want %lld (0x%llx)", what, got, (unsigned long long)got, want,
               (unsigned long long)want);
        s_fail++;
    } else
        s_pass++;
}

static uint32_t call(uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2) {
    uint32_t args[3] = {a0, a1, a2};
    return guest_call(&s_c, fn, 3, args);
}

static int sign(int v) { return v < 0 ? -1 : v > 0; }

void selftest_run(void) {
    srand(1234);
    /* strlen */
    static const char *strs[] = {"", "a", "hello", "0123456789abcdefghij", "Dragon Ball Z Infinite World"};
    for (int i = 0; i < 5; i++)
        for (int off = 0; off < 4; off++) {
            setup();
            put_str(SCRATCH + off, strs[i]);
            check("strlen", call(0x00120b90, SCRATCH + off, 0, 0), (long long)strlen(strs[i]));
        }
    /* strcmp / strncmp / strcasecmp */
    static const char *pa[] = {"abc", "abd", "ab", "", "ABC", "hello world"};
    for (int i = 0; i < 6; i++)
        for (int j = 0; j < 6; j++) {
            setup();
            put_str(SCRATCH, pa[i]);
            put_str(SCRATCH + 0x100, pa[j]);
            check("strcmp", sign((int)call(0x00120930, SCRATCH, SCRATCH + 0x100, 0)), sign(strcmp(pa[i], pa[j])));
            check("strncmp", sign((int)call(0x00120e78, SCRATCH, SCRATCH + 0x100, 2)), sign(strncmp(pa[i], pa[j], 2)));
            check("strcasecmp", sign((int)call(0x00120728, SCRATCH, SCRATCH + 0x100, 0)), sign(strcasecmp(pa[i], pa[j])));
        }
    /* memcpy / memmove / memset / memcmp over sizes and alignments */
    uint8_t ref[600];
    for (int t = 0; t < 300; t++) {
        setup();
        int n = rand() % 300, so = rand() % 16, d0 = rand() % 16;
        uint8_t *src = gptr(SCRATCH + 0x1000 + so), *dst = gptr(SCRATCH + 0x2000 + d0);
        for (int k = 0; k < 600; k++) {
            gptr(SCRATCH + 0x1000)[k] = (uint8_t)rand();
            gptr(SCRATCH + 0x2000)[k] = (uint8_t)rand();
        }
        memcpy(ref, gptr(SCRATCH + 0x2000), 600);
        memcpy(ref + d0, src, (size_t)n);
        call(0x0011dd40, SCRATCH + 0x2000 + d0, SCRATCH + 0x1000 + so, (uint32_t)n);
        check("memcpy", memcmp(ref, gptr(SCRATCH + 0x2000), 600) == 0, 1);
        int v = rand() & 255;
        memcpy(ref, gptr(SCRATCH + 0x2000), 600);
        memset(ref + d0, v, (size_t)n);
        call(0x0011def8, SCRATCH + 0x2000 + d0, (uint32_t)v, (uint32_t)n);
        check("memset", memcmp(ref, gptr(SCRATCH + 0x2000), 600) == 0, 1);
        /* overlapping move */
        int shift = (rand() % 33) - 16;
        memcpy(ref, gptr(SCRATCH + 0x2000), 600);
        memmove(ref + 100 + shift, ref + 100, (size_t)n);
        call(0x0011ddf0, SCRATCH + 0x2000 + 100 + shift, SCRATCH + 0x2000 + 100, (uint32_t)n);
        check("memmove", memcmp(ref, gptr(SCRATCH + 0x2000), 600) == 0, 1);
        (void)dst;
        /* memcmp */
        memcpy(gptr(SCRATCH + 0x3000), src, (size_t)n);
        if (n && (rand() & 1))
            gptr(SCRATCH + 0x3000)[rand() % n] ^= (uint8_t)(1 + rand() % 255);
        check("memcmp", sign((int)call(0x0011dca8, SCRATCH + 0x1000 + so, SCRATCH + 0x3000, (uint32_t)n)),
              sign(memcmp(src, gptr(SCRATCH + 0x3000), (size_t)n)));
    }
    /* __divdi3: 64-bit signed division, values in full 64-bit registers */
    for (int t = 0; t < 400; t++) {
        setup();
        int64_t a = ((int64_t)rand() << 33) ^ ((int64_t)rand() << 10) ^ rand();
        int64_t b = ((int64_t)(rand() % 1000000) << (rand() % 30)) + 1;
        if (rand() & 1) a = -a;
        if (rand() & 1) b = -b;
        if (t < 50) { a = rand() - RAND_MAX / 2; b = rand() % 1000 + 1; }
        s_c.r[4].d[0] = (uint64_t)a;
        s_c.r[5].d[0] = (uint64_t)b;
        s_c.r[31].d[0] = 0;
        guest_fn(0x00117cc0)(&s_c, g_ram);
        check("__divdi3", (long long)s_c.r[2].d[0], (long long)(a / b));
    }
    /* sin / cos kernels of newlib's float maths (|x| < pi/4) */
    for (int t = 0; t < 200; t++) {
        setup();
        float x = ((float)rand() / RAND_MAX - 0.5f) * 1.5f;
        s_c.f[12] = x;
        s_c.f[13] = 0.0f;
        s_c.r[4].d[0] = 0;
        guest_fn(0x001168c0)(&s_c, g_ram);
        check("__kernel_sinf (x1e6)", llroundf(s_c.f[0] * 1e6f), llroundf(sinf(x) * 1e6f));
        setup();
        s_c.f[12] = x;
        s_c.f[13] = 0.0f;
        guest_fn(0x00115f50)(&s_c, g_ram);
        check("__kernel_cosf (x1e6)", llroundf(s_c.f[0] * 1e6f), llroundf(cosf(x) * 1e6f));
    }
    rt_log("selftest: %d passed, %d failed", s_pass, s_fail);
}
