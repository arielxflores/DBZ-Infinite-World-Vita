/* The SE player (runtime/ams.c) offline: banks and SQs dumped by a run (IW_AMS_DUMP=1: ams_hd_N / ams_bd_N /
   ams_sq_N.bin), a sequence or a note played into a WAV.
     cc -O1 -I runtime -o amstest tools/ams/amstest.c -lm
     ./amstest <dir> seq <bank> <set> <seq> out.wav      ./amstest <dir> note <port> <index> out.wav */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
typedef struct PlatMutex PlatMutex;
PlatMutex *plat_mutex_create(void) { return (PlatMutex *)1; }
void plat_mutex_lock(PlatMutex *m) { (void)m; }
void plat_mutex_unlock(PlatMutex *m) { (void)m; }
void rt_log(const char *f, ...) { va_list a; va_start(a, f); vprintf(f, a); va_end(a); putchar('\n'); }
void rt_log_once(const char *k, const char *f, ...) { (void)k; va_list a; va_start(a, f); vprintf(f, a); va_end(a); putchar('\n'); }
static uint8_t s_iop[0x200000];
uint8_t *iop_ram(void) { return s_iop; }
#define RT_H
#include "../../runtime/ams.c"

static uint8_t *load(const char *dir, const char *kind, int n, uint32_t *len) {
    char p[512];
    snprintf(p, sizeof p, "%s/ams_%s_%d.bin", dir, kind, n);
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    *len = (uint32_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(*len);
    fread(b, 1, *len, f);
    fclose(f);
    return b;
}

int main(int argc, char **argv) {
    if (argc < 5) { fprintf(stderr, "amstest dir seq bank set seq out.wav | amstest dir note port index out.wav\n"); return 1; }
    ams_init();
    for (int p = 0; p < NPORT; p++) {
        uint32_t hl, bl;
        uint8_t *hd = load(argv[1], "hd", p, &hl), *bd = load(argv[1], "bd", p, &bl);
        if (!hd || !bd) continue;
        s_port[p].hd = hd; s_port[p].hdsize = hl; s_port[p].base = s_spuaddr[p];
        memcpy(s_spu + s_spuaddr[p], bd, bl);
        printf("port %d: HD %u, BD %u\n", p, hl, bl);
    }
    for (int b = 0; b < NBANK; b++) {
        uint32_t l;
        uint8_t *sq = load(argv[1], "sq", b, &l);
        if (sq) { s_sq[b].sq = sq; s_sq[b].size = l; }
    }
    const char *out;
    if (!strcmp(argv[2], "seq")) {
        printf("play: %d\n", ams_play_se(atoi(argv[3]), atoi(argv[4]), atoi(argv[5])));
        out = argv[6];
    } else {
        printf("note: %d\n", ams_note(atoi(argv[3]), 1, 0, 0, atoi(argv[4]), 0x7f, 0x40, -1));
        out = argv[5];
    }
    FILE *w = fopen(out, "wb");
    int secs = 3, n = 48000 * secs;
    uint8_t h[44] = "RIFF\0\0\0\0WAVEfmt ";
    uint32_t v = 16; memcpy(h + 16, &v, 4);
    uint16_t s = 1; memcpy(h + 20, &s, 2); s = 2; memcpy(h + 22, &s, 2);
    v = 48000; memcpy(h + 24, &v, 4); v = 48000 * 4; memcpy(h + 28, &v, 4);
    s = 4; memcpy(h + 32, &s, 2); s = 16; memcpy(h + 34, &s, 2);
    memcpy(h + 36, "data", 4); v = (uint32_t)n * 4; memcpy(h + 40, &v, 4);
    v = 36 + (uint32_t)n * 4; memcpy(h + 4, &v, 4);
    fwrite(h, 1, 44, w);
    double sum = 0; int peak = 0, last = 0;
    for (int g = 0; g < n / 256; g++) {
        int32_t acc[512] = {0};
        ams_mix(acc, 256);
        int16_t o[512];
        for (int i = 0; i < 512; i++) {
            int32_t x = acc[i] > 32767 ? 32767 : acc[i] < -32768 ? -32768 : acc[i];
            o[i] = (int16_t)x;
            sum += (double)x * x;
            if (abs(x) > peak) peak = abs(x);
            if (x) last = g * 256 + i / 2;
        }
        fwrite(o, 2, 512, w);
    }
    fclose(w);
    printf("peak %d, rms %.0f, sound until %.3f s\n", peak, sqrt(sum / (n * 2.0)), last / 48000.0);
    return 0;
}
