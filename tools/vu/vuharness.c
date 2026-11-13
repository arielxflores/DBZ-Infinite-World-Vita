/*
 * The compiled VU1 programs on the Vita's CPU, checked without a Vita: calls sampled on a host run
 * (IW_VU_REC_DUMP=file) are run through the compiled code built as for the Vita (Cortex-A9, NEON,
 * -funsafe-math-optimizations) and through the interpreter, under qemu-arm, and the results compared.
 *
 *   arm-linux-gnueabihf-gcc ... (tools/vu/harness.sh builds and runs it)
 *   qemu-arm -L /usr/arm-linux-gnueabihf ./vuharness dump.bin [repeat]
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>

void rt_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
}
int rt_log_once(const char *key, const char *fmt, ...) {
    static char seen[256][64];
    static int n;
    for (int i = 0; i < n; i++)
        if (!strcmp(seen[i], key))
            return 0;
    if (n < 256)
        snprintf(seen[n++], 64, "%s", key);
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    return 1;
}

#include "../../runtime/gsref/gs_vu1.c"

GsState gGs;
unsigned gGsFrame;
int gPortResim, gsSkipFrame;
uint32_t g_frame_count;
#undef getenv
const char *Port_GetEnv(const char *name) { return getenv(name); }
volatile int g_perf_where;
volatile uint64_t g_perf_vu1_us, g_perf_kick_us;
volatile uint32_t g_perf_vu1_calls;
int g_gs_threaded;
uint64_t rt_now_us(void) { return 0; }
void Gs_Gif(const uint8_t *p, uint32_t qwc) { (void)p; (void)qwc; }
void GsGpu_DrawVu0(int a, int b, const float *c, uint32_t d, const float *e) { (void)a; (void)b; (void)c; (void)d; (void)e; }
void GsGpu_DrawVu4(int b, const float *c, uint32_t d, const float *e) { (void)b; (void)c; (void)d; (void)e; }
void GsGpu_DrawVu6(int b, const float *c, uint32_t d, const float *e) { (void)b; (void)c; (void)d; (void)e; }
int GsGpu_Enabled(void) { return 0; }
int g_gs_split, gVuSkipFrame;
static uint8_t sStageBuf[0x4000];
uint8_t *gs_stage_reserve(uint32_t bytes) { (void)bytes; return sStageBuf; }
void gs_stage_commit(void) {}
int Gs_GpuOn(void) { return 0; }

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "vuharness dump.bin [repeat: run the compiled code only, this many times over]\n");
        return 1;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) {
        perror(argv[1]);
        return 1;
    }
    uint32_t sz = 0;
    if (fread(&sz, 4, 1, f) != 1 || sz != sizeof(VuState)) {
        fprintf(stderr, "state size %u in the file, %u here\n", sz, (unsigned)sizeof(VuState));
        return 1;
    }
    int native = argc > 2 && !strcmp(argv[2], "native");
    int nativerun = argc > 2 && !strcmp(argv[2], "nativerun");   /* the native loops only, once per call (counting) */
    int hfprun = argc > 2 && !strcmp(argv[2], "hfprun");         /* the homogeneous fast paths only, once per call */
    if (hfprun) {
        static uint8_t out[96 * 36 + 64];
        int used = 0, lim = argc > 3 ? atoi(argv[3]) : 2000;
        static VuState recs1;
        FILE *f2 = fopen(argv[1], "rb");
        uint32_t sz2;
        if (fread(&sz2, 4, 1, f2) != 1) return 1;
        int first = 1;
        for (int i = 0; i < lim; i++) {
            uint32_t pc;
            if (fread(&pc, 4, 1, f2) != 1 || fread(&recs1, sizeof recs1, 1, f2) != 1) break;
            memcpy(&gVu1, &recs1, sizeof gVu1);
            if (first) { rec_call(pc); memcpy(&gVu1, &recs1, sizeof gVu1); first = 0; }
            sRecDirty = 1;
            rec_match();
            sRecDirty = 0;
            int k = sNatAt[pc & 0x7FF];
            if (argc > 4 && !strcmp(argv[4], "check") && k >= 0 && gVu1Native[k].hfn) {
                /* four at a time against one at a time: the same vertices, memory and registers */
                static uint8_t out2[96 * 36 + 64];
                static VuState s1, s2;
                memset(out, 0, sizeof out); memset(out2, 0, sizeof out2);
                g_vu_soa = 1;
                uint32_t r1 = gVu1Native[k].hfn(out);
                memcpy(&s1, &gVu1, sizeof gVu1);
                memcpy(&gVu1, &recs1, sizeof gVu1);
                g_vu_soa = 0;
                uint32_t r2 = gVu1Native[k].hfn(out2);
                memcpy(&s2, &gVu1, sizeof gVu1);
                g_vu_soa = 1;
                if (r1 != r2 || memcmp(out, out2, sizeof out) || memcmp(&s1, &s2, offsetof(VuState, micro))) {
                    static int shown;
                    if (shown++ < 10) {
                        int at = 0;
                        while (at < (int)sizeof out && out[at] == out2[at]) at++;
                        printf("call %d: %016llx entry %u differs (r %u/%u, first byte %d)\n", i, (unsigned long long)gVu1Native[k].hash, gVu1Native[k].entry, r1, r2, at);
                    }
                }
                if (r1) used++;
                continue;
            }
            if (k >= 0 && gVu1Native[k].hfn && gVu1Native[k].hfn(out))
                used++;
        }
        rt_log("homogeneous fast paths run: %d", used);
        return 0;
    }
    int repeat = argc > 2 && !native && !nativerun ? atoi(argv[2]) : 0;
    static VuState recs[2000];
    static uint32_t pcs[2000];
    int n = 0;
    while (n < 2000 && fread(&pcs[n], 4, 1, f) == 1 && fread(&recs[n], sizeof(VuState), 1, f) == 1)
        n++;
    fclose(f);
    printf("%d calls\n", n);
    if (nativerun) {
        int used = 0, lim = argc > 3 ? atoi(argv[3]) : n;
        memcpy(&gVu1, &recs[0], sizeof gVu1);
        rec_call(pcs[0]);
        sKickMute = 1;
        for (int i = 0; i < n && i < lim; i++) {
            memcpy(&gVu1, &recs[i], sizeof gVu1);
            sRecDirty = 1;
            rec_match();
            sRecDirty = 0;
            int k = sNatAt[pcs[i] & 0x7FF];
            if (k >= 0 && gVu1Native[k].fn())
                used++;
        }
        rt_log("native loops run: %d", used);
        return 0;
    }
    if (native) {
        /* the native batch loops against the compiled programs, both built as for the Vita */
        setenv("IW_VU_NATIVE_CHECK", "1", 1);
        int used = 0;
        for (int i = 0; i < n; i++) {
            memcpy(&gVu1, &recs[i], sizeof gVu1);
            sRecDirty = 1;
            if (sRecOn < 0) { rec_call(pcs[i]); memcpy(&gVu1, &recs[i], sizeof gVu1); sRecDirty = 1; }
            used += nat_call(pcs[i]);
        }
        rt_log("VU1 native check: %d calls, %d native, %u compared, %u differed, %u fell back", n, used, sNatChecks, sNatBad, sNatFall);
        return sNatBad != 0;
    }
    if (!repeat) {
        setenv("IW_VU_CHECK", "1", 1);
        for (int i = 0; i < n; i++) {
            memcpy(&gVu1, &recs[i], sizeof gVu1);
            sRecDirty = 1;
            if (!rec_call(pcs[i]))
                printf("call %d (pc %u): no compiled program\n", i, pcs[i]);
        }
        rt_log("VU1 check: %u calls compared", n);
        return 0;
    }
    /* the program of each call first; then the calls, the state up to the micro memory copied in before each
       (repeat < 0: the copies only, for the baseline) */
    static VuRecFn fns[2000];
    for (int i = 0; i < n; i++) {
        memcpy(&gVu1, &recs[i], sizeof gVu1);
        rec_match();
        for (int k = sRecNValid - 1; k >= 0; k--) {
            const VuRecProg *p = &gVu1Rec[sRecValid[k]];
            if (pcs[i] * 8 >= p->start && pcs[i] * 8 < p->end) {
                fns[i] = p->fn;
                break;
            }
        }
    }
    sKickMute = 1;
    int reps = repeat < 0 ? -repeat : repeat;
    for (int r = 0; r < reps; r++)
        for (int i = 0; i < n; i++) {
            memcpy(&gVu1, &recs[i], offsetof(VuState, micro));
            if (repeat > 0 && fns[i])
                fns[i](pcs[i]);
        }
    return 0;
}
