/* Platform layer for a Linux / desktop test build: pthreads, stdio, no window yet. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "rt.h"

struct PlatMutex { pthread_mutex_t m; };
struct PlatCond { pthread_cond_t c; };
struct PlatThread { pthread_t t; void (*fn)(void *); void *arg; };

static void *trampoline(void *p) {
    PlatThread *t = p;
    t->fn(t->arg);
    return NULL;
}

PlatThread *plat_thread_create(const char *name, void (*fn)(void *), void *arg, int stack_kb, int core) {
    (void)core;
    PlatThread *t = calloc(1, sizeof *t);
    t->fn = fn;
    t->arg = arg;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, (size_t)(stack_kb < 1024 ? 1024 : stack_kb) * 1024);
    pthread_create(&t->t, &at, trampoline, t);
    pthread_setname_np(t->t, name);
    return t;
}

PlatMutex *plat_mutex_create(void) {
    PlatMutex *m = calloc(1, sizeof *m);
    pthread_mutex_init(&m->m, NULL);
    return m;
}
void plat_mutex_lock(PlatMutex *m) { pthread_mutex_lock(&m->m); }
void plat_mutex_unlock(PlatMutex *m) { pthread_mutex_unlock(&m->m); }
PlatCond *plat_cond_create(void) {
    PlatCond *c = calloc(1, sizeof *c);
    pthread_cond_init(&c->c, NULL);
    return c;
}
void plat_cond_wait(PlatCond *c, PlatMutex *m) { pthread_cond_wait(&c->c, &m->m); }
int plat_cond_timedwait_us(PlatCond *c, PlatMutex *m, uint32_t us) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += (long)(us % 1000000) * 1000;
    ts.tv_sec += us / 1000000 + ts.tv_nsec / 1000000000;
    ts.tv_nsec %= 1000000000;
    return pthread_cond_timedwait(&c->c, &m->m, &ts) == ETIMEDOUT;
}
void plat_cond_signal(PlatCond *c) { pthread_cond_signal(&c->c); }
void plat_cond_broadcast(PlatCond *c) { pthread_cond_broadcast(&c->c); }

uint64_t plat_time_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}
void plat_sleep_us(uint32_t us) { usleep(us); }
void plat_thread_pin(const char *role) { (void)role; }

static char s_data[512] = ".";
const char *plat_data_dir(void) { return s_data; }

static FILE *s_logf;
void plat_log_write(const char *s, size_t n) {
    fwrite(s, 1, n, stdout);
    fflush(stdout);
    if (s_logf) {
        fwrite(s, 1, n, s_logf);
        fflush(s_logf);
    }
}

void plat_init(void) {
    const char *d = getenv("IW_DATA");
    if (d)
        snprintf(s_data, sizeof s_data, "%s", d);
    char p[600];
    snprintf(p, sizeof p, "%s/log.txt", s_data);
    s_logf = fopen(p, "a");
}

void plat_present_text(void) {}

/* IW_SHOW=n: every n-th picture the game puts up is written to shots/show_<n>.ppm */
void plat_present_picture(const uint32_t *rgba, int w, int h) {
    static int every = -1, count;
    if (every < 0)
        every = getenv("IW_SHOW") ? atoi(getenv("IW_SHOW")) : 0;
    static int latest = -1;
    if (latest < 0)
        latest = getenv("IW_SHOT_LATEST") != NULL;
    int dump = every > 0 && count % every == 0;
    count++;
    if (latest && count % 10 == 0)
        dump = 2;
    if (!dump)
        return;
    char name[64];
    snprintf(name, sizeof name, "shots/show_%05u.ppm", g_frame_count);
    FILE *f = fopen(name, "wb");
    if (!f)
        return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int i = 0; i < w * h; i++)
        fwrite(&rgba[i], 1, 3, f);
    fclose(f);
}
uint32_t plat_pad_buttons(void) {
    /* IW_PAD_SCRIPT="1500=start,1700=cross+down,...": buttons held for 8 frames from the given frame (vblank count);
       IW_PAD_AUTO=1: press START now and then (to get through title screens unattended) */
    static int autopress = -1, nscript;
    static struct { uint32_t frame, bits; } script[256];
    if (autopress < 0) {
        autopress = getenv("IW_PAD_AUTO") != NULL;
        const char *sc = getenv("IW_PAD_SCRIPT");
        while (sc && *sc && nscript < 256) {
            uint32_t f = (uint32_t)strtoul(sc, (char **)&sc, 10), bits = 0;
            if (*sc == '=')
                sc++;
            for (;;) {
                static const struct { const char *n; uint32_t b; } names[] = {
                    {"start", 0x0800}, {"select", 0x0100}, {"up", 0x1000}, {"right", 0x2000}, {"down", 0x4000},
                    {"left", 0x8000}, {"l2", 0x1}, {"r2", 0x2}, {"l1", 0x4}, {"r1", 0x8}, {"triangle", 0x10},
                    {"circle", 0x20}, {"cross", 0x40}, {"square", 0x80}};
                size_t len = strcspn(sc, "+,");
                for (size_t k = 0; k < sizeof names / sizeof names[0]; k++)
                    if (strlen(names[k].n) == len && !strncmp(sc, names[k].n, len))
                        bits |= names[k].b;
                sc += len;
                if (*sc != '+')
                    break;
                sc++;
            }
            script[nscript].frame = f;
            script[nscript++].bits = bits;
            if (*sc == ',')
                sc++;
        }
    }
    for (int i = 0; i < nscript; i++)
        if (g_frame_count >= script[i].frame && g_frame_count < script[i].frame + 8)
            return script[i].bits;
    /* IW_PAD_CMD=<file>: lines appended to it ("cross", "down+cross", "start 20") press buttons from now on,
       for the given number of frames (8 by default): for driving a running test by hand */
    static const char *cmdfile;
    static long cmdpos;
    static uint32_t held_bits, held_until, next_poll;
    if (!cmdfile)
        cmdfile = getenv("IW_PAD_CMD") ? getenv("IW_PAD_CMD") : "";
    if (*cmdfile && g_frame_count >= next_poll && g_frame_count >= held_until) {
        next_poll = g_frame_count + 4;
        FILE *cf = fopen(cmdfile, "r");
        if (cf) {
            fseek(cf, cmdpos, SEEK_SET);
            char line[128];
            if (fgets(line, sizeof line, cf) && strchr(line, '\n')) {
                cmdpos = ftell(cf);
                uint32_t bits = 0, frames = 8;
                char *sp = strchr(line, ' ');
                if (sp)
                    frames = (uint32_t)atoi(sp + 1);
                static const struct { const char *n; uint32_t b; } names[] = {
                    {"start", 0x0800}, {"select", 0x0100}, {"up", 0x1000}, {"right", 0x2000}, {"down", 0x4000},
                    {"left", 0x8000}, {"l2", 0x1}, {"r2", 0x2}, {"l1", 0x4}, {"r1", 0x8}, {"triangle", 0x10},
                    {"circle", 0x20}, {"cross", 0x40}, {"square", 0x80}};
                for (size_t k = 0; k < sizeof names / sizeof names[0]; k++)
                    if (strstr(line, names[k].n))
                        bits |= names[k].b;
                held_bits = bits;
                held_until = g_frame_count + frames;
            }
            fclose(cf);
        }
    }
    if (g_frame_count < held_until)
        return held_bits;
    if (autopress && ((g_frame_count / 25) % 8) == 0)
        return 0x0800;   /* START (SCE_PADstart) */
    return 0;
}
void plat_pad_sticks(uint8_t out[4]) { out[0] = out[1] = out[2] = out[3] = 0x80; }

void *plat_alloc_ram(size_t size) {
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

void *plat_file_open(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return NULL;
    int *p = malloc(sizeof *p);
    *p = fd;
    return p;
}
long plat_file_pread(void *f, void *buf, size_t n, uint64_t off) { return (long)pread(*(int *)f, buf, n, (off_t)off); }
void plat_file_close(void *f) {
    close(*(int *)f);
    free(f);
}

int iw_main(int argc, char **argv);
int main(int argc, char **argv) { return iw_main(argc, argv); }

/* ------------------------------------------------------------------ GL (headless: EGL pbuffer, for the GPU back end's tests) */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
static EGLDisplay s_egl_dpy;
static EGLSurface s_egl_surf;
int plat_gl_init(void) {
    PFNEGLGETPLATFORMDISPLAYEXTPROC gpd = (void *)eglGetProcAddress("eglGetPlatformDisplayEXT");
    s_egl_dpy = gpd ? gpd(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL) : eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj, min;
    if (!eglInitialize(s_egl_dpy, &maj, &min))
        return -1;
    eglBindAPI(EGL_OPENGL_ES_API);
    EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8,
                   EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_DEPTH_SIZE, 24, EGL_NONE};
    EGLConfig cfg;
    EGLint n = 0;
    eglChooseConfig(s_egl_dpy, ca, &cfg, 1, &n);
    if (!n)
        return -1;
    EGLint pa[] = {EGL_WIDTH, 960, EGL_HEIGHT, 544, EGL_NONE};
    s_egl_surf = eglCreatePbufferSurface(s_egl_dpy, cfg, pa);
    EGLint cta[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLContext ctx = eglCreateContext(s_egl_dpy, cfg, EGL_NO_CONTEXT, cta);
    return eglMakeCurrent(s_egl_dpy, s_egl_surf, s_egl_surf, ctx) ? 0 : -1;
}
void plat_gl_screen(int *w, int *h) { *w = 960; *h = 544; }
/* IW_SHOW=n: every n-th frame shown is written to shots/gpu_<frame>.ppm */
void plat_gl_present(int w, int h) {
    static int every = -1, count;
    if (every < 0)
        every = getenv("IW_SHOW") ? atoi(getenv("IW_SHOW")) : 0;
    static int latest = -1;
    if (latest < 0)
        latest = getenv("IW_SHOT_LATEST") != NULL;
    int dump = every > 0 && count % every == 0;
    count++;
    if (latest && count % 10 == 0)
        dump = 2;
    if (!dump)
        return;
    uint8_t *px = malloc((size_t)w * h * 4);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    char name[64];
    if (dump == 2)
        snprintf(name, sizeof name, "shots/latest.tmp");
    else
        snprintf(name, sizeof name, "shots/gpu_%05u.ppm", g_frame_count);
    FILE *f = fopen(name, "wb");
    if (f) {
        fprintf(f, "P6\n%d %d\n255\n", w, h);
        for (int y = h - 1; y >= 0; y--)
            for (int x = 0; x < w; x++)
                fwrite(px + ((size_t)y * w + x) * 4, 1, 3, f);
        fclose(f);
        if (dump == 2)
            rename("shots/latest.tmp", "shots/latest.ppm");
    }
    free(px);
}

/* ------------------------------------------------------------------------------------------------ sound */
/* Paced to real time; IW_WAV=<file> also records it (a WAV header with sizes filled in at each grain). */
static FILE *s_wav;
static int s_grain, s_rate;
static uint64_t s_next_us, s_wav_bytes;

static void wav_header(void) {
    uint8_t h[44];
    uint32_t v;
    memcpy(h, "RIFF", 4); v = (uint32_t)(36 + s_wav_bytes); memcpy(h + 4, &v, 4);
    memcpy(h + 8, "WAVEfmt ", 8); v = 16; memcpy(h + 16, &v, 4);
    uint16_t w = 1; memcpy(h + 20, &w, 2); w = 2; memcpy(h + 22, &w, 2);
    v = (uint32_t)s_rate; memcpy(h + 24, &v, 4); v = (uint32_t)s_rate * 4; memcpy(h + 28, &v, 4);
    w = 4; memcpy(h + 32, &w, 2); w = 16; memcpy(h + 34, &w, 2);
    memcpy(h + 36, "data", 4); v = (uint32_t)s_wav_bytes; memcpy(h + 40, &v, 4);
    fseek(s_wav, 0, SEEK_SET);
    fwrite(h, 1, 44, s_wav);
    fseek(s_wav, 0, SEEK_END);
}

int plat_audio_open(int rate, int grain) {
    s_rate = rate;
    s_grain = grain;
    const char *w = getenv("IW_WAV");
    if (w && (s_wav = fopen(w, "wb")) != NULL)
        wav_header();
    s_next_us = plat_time_us();
    return 0;
}

void plat_audio_output(const int16_t *frames) {
    if (s_wav) {
        fwrite(frames, 4, (size_t)s_grain, s_wav);
        s_wav_bytes += (uint64_t)s_grain * 4;
        wav_header();
    }
    s_next_us += (uint64_t)s_grain * 1000000u / (uint64_t)s_rate;
    uint64_t now = plat_time_us();
    if (s_next_us > now)
        plat_sleep_us((uint32_t)(s_next_us - now));
    else if (now - s_next_us > 200000)
        s_next_us = now;   /* far behind (a debugger stop): start again from now */
}

/* (the Vita's per-thread CPU report; nothing on the PC) */
int plat_cpu_report(char *buf, int n, uint64_t wall_us) { (void)buf; (void)n; (void)wall_us; return 0; }
