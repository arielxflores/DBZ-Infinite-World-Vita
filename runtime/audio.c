/* Sound output: one thread mixes every source (CRI's renderers, cri.c) into 48 kHz stereo grains and hands them
   to the platform, whose output call blocks until the grain is taken: that paces the mixer, and through the
   chunks the mixer gives back, the game's decoders. */
#include <string.h>
#include "rt.h"

#define RATE 48000
#define GRAIN 256

static void audio_thread(void *arg) {
    (void)arg;
    static int32_t acc[GRAIN * 2];
    static int16_t out[GRAIN * 2];
    if (plat_audio_open(RATE, GRAIN) != 0) {
        rt_log("audio: no sound output");
        return;
    }
    for (;;) {
        memset(acc, 0, sizeof acc);
        cri_mix(acc, GRAIN);
        ams_mix(acc, GRAIN);
        for (int i = 0; i < GRAIN * 2; i++) {
            int32_t v = acc[i];
            out[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        }
        plat_audio_output(out);
    }
}

void audio_init(void) {
    plat_thread_create("audio", audio_thread, NULL, 64, 0);
}
