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
#include <math.h>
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
int gs_dma_report_toggle(void) { return 0; }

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
            if (argc > 4 && !strcmp(argv[4], "vs") && k >= 0 && gVu1Native[k].hfn) {
                /* the fast path's vertices against the compiled program's packet: positions divided by w here and
                   compared with its XYZ (to 1/16 pixel and a little), s t q, colour, fog */
                static unsigned calls, cmp, skipped, bad, vbad[8];
                static uint8_t capr[0x40000];
                uint32_t r1 = gVu1Native[k].hfn(out);
                memcpy(&gVu1, &recs1, sizeof gVu1);
                sCap = capr; sCapLen = 0; sCapMax = sizeof capr;
                int ok = 0;
                for (int v = 0; v < sRecNValid; v++) {
                    const VuRecProg *p = &gVu1Rec[sRecValid[v]];
                    if (p->hash == gVu1Native[k].hash && p->start == gVu1Native[k].start) {
                        uint32_t r = p->fn(pc);
                        if (!(r & VU_REC_INTERP)) ok = 1;
                        break;
                    }
                }
                sCap = NULL;
                calls++;
                if (!r1 || !ok || sCapLen < 4) { skipped++; goto vs_next; }
                {
                    uint32_t len; memcpy(&len, capr, 4);
                    const uint8_t *pk = capr + 4;
                    uint64_t lo, hi; memcpy(&lo, pk, 8); memcpy(&hi, pk + 8, 8);
                    uint32_t nl = lo & 0x7FFF, nr = (lo >> 60) & 15; if (!nr) nr = 16;
                    uint32_t top = recs1.top & 0x3FF, nn; memcpy(&nn, &recs1.mem[top * 16 + 4], 4); nn &= 0xFFFF;
                    if (nl != nn || (1 + nl * nr) * 16 > len) { skipped++; goto vs_next; }   /* (the clipper changed the packet) */
                    cmp++;
                    int any = 0;
                    for (uint32_t v = 0; v < nn; v++) {
                        const uint8_t *hv = out + 36 * v;
                        float P[4], st[3]; uint32_t col, f;
                        memcpy(P, hv, 16); memcpy(st, hv + 16, 12); memcpy(&col, hv + 28, 4); memcpy(&f, hv + 32, 4);
                        for (uint32_t r = 0; r < nr; r++) {
                            uint32_t id = (hi >> (4 * r)) & 15;
                            const uint8_t *q = pk + 16 * (1 + v * nr + r);
                            uint32_t w4[4]; memcpy(w4, q, 16);
                            if (id == 2) {
                                float a[3]; memcpy(a, q, 12);
                                if (a[2] == 0.0f) a[2] = 1.0f;
                                for (int c = 0; c < 3; c++)
                                    if (!(fabsf(a[c] - st[c]) <= 1e-5f * fabsf(a[c]) + 1e-30f)) { vbad[0]++; any = 1; break; }
                            } else if (id == 1) {
                                uint32_t cc = (w4[0] & 255) | (w4[1] & 255) << 8 | (w4[2] & 255) << 16 | (w4[3] & 255) << 24;
                                if (cc != col) { vbad[1]++; any = 1; }
                            } else if (id == 4) {
                                int adc = (w4[3] >> 15) & 1;
                                if (adc && !((f >> 8) & 1)) { vbad[7]++; continue; }   /* (culled by the clipping test: the GPU's job) */
                                if (adc != (int)((f >> 8) & 1)) { vbad[6]++; any = 1; }
                                float x = (float)(w4[0] & 0xFFFF) / 16.0f, y = (float)(w4[1] & 0xFFFF) / 16.0f;
                                float z = (float)((w4[2] >> 4) & 0xFFFFFF);
                                float hx = P[0] / P[3], hy = P[1] / P[3], hz = P[2] / P[3];
                                if (fabsf(hx - x) > 0.13f) { vbad[2]++; any = 1; }
                                if (fabsf(hy - y) > 0.13f) { vbad[3]++; any = 1; }
                                if (fabsf(hz - z) > 1.5f + 1e-5f * fabsf(z)) { vbad[4]++; any = 1; }
                                if (((w4[3] >> 4) & 255) != (f & 255)) { vbad[5]++; any = 1; }
                                static int shown;
                                int xybad = fabsf(hx - x) > 0.13f || fabsf(hy - y) > 0.13f, fbad = ((w4[3] >> 4) & 255) != (f & 255);
                                if ((xybad || fbad) && shown++ < 12)
                                    printf("  xy/fog: call %d %016llx e%u v%u: gs %.3f %.3f f %u / hv %.3f %.3f f %u (w %g) w3 %08x\n", i, (unsigned long long)gVu1Native[k].hash,
                                           gVu1Native[k].entry, v, x, y, (w4[3] >> 4) & 255, hx, hy, f & 255, P[3], w4[3]);
                                if (0 && any)
                                    printf("call %d %016llx e%u v%u: gs %.3f %.3f %.0f / hv %.3f %.3f %.1f (w %g)\n", i, (unsigned long long)gVu1Native[k].hash,
                                           gVu1Native[k].entry, v, x, y, z, hx, hy, hz, P[3]);
                            }
                        }
                    }
                    if (any) bad++;
                }
            vs_next:
                if (i == lim - 1)
                    printf("fast path vs compiled: %u calls, %u compared, %u skipped (clipped / not taken), %u differed: st %u col %u x %u y %u z %u fog %u adc %u (clip culls left to the GPU %u)\n",
                           calls, cmp, skipped, bad, vbad[0], vbad[1], vbad[2], vbad[3], vbad[4], vbad[5], vbad[6], vbad[7]);
                continue;
            }
            if (argc > 4 && !strcmp(argv[4], "why") && k >= 0) {
                /* per entry: calls the fast path takes, the native loop takes, neither */
                static unsigned cnt[256][4];
                uint32_t r1 = gVu1Native[k].hfn ? gVu1Native[k].hfn(out) : 0;
                memcpy(&gVu1, &recs1, sizeof gVu1);
                sKickMute = 1;
                uint32_t r2 = gVu1Native[k].fn();
                sKickMute = 0;
                cnt[k & 255][(r1 != 0) * 2 + (r2 != 0)]++;
                if (!r1 && !r2) {
                    uint32_t top = recs1.top & 0x3FF, nn;
                    memcpy(&nn, &recs1.mem[top * 16 + 4], 4);
                    static int shown;
                    if (shown++ < 12) printf("neither: %016llx entry %u top %u n %u vi13 %u\n", (unsigned long long)gVu1Native[k].hash, gVu1Native[k].entry, top, nn & 0xFFFF, recs1.vi[13]);
                }
                if (i == lim - 1 || feof(f2)) {}
                static int last_done;
                (void)last_done;
                if (i == lim - 1)
                    for (int j = 0; j < gVu1NativeCount && j < 256; j++)
                        if (cnt[j][0] + cnt[j][1] + cnt[j][2] + cnt[j][3])
                            printf("%016llx entry %3u: hfp+native %u, hfp only %u, native only %u, neither %u\n", (unsigned long long)gVu1Native[j].hash,
                                   gVu1Native[j].entry, cnt[j][3], cnt[j][2], cnt[j][1], cnt[j][0]);
                continue;
            }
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
