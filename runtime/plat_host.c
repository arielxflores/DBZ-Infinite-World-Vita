/* Platform layer for a Linux / desktop test build: pthreads, stdio, no window yet. */
#define _GNU_SOURCE
#include <errno.h>
#include <dirent.h>
#include <sys/stat.h>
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

volatile uint64_t g_plat_vblank_us;   /* (no display to follow on the PC: 0) */
uint64_t plat_time_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint32_t)ts.tv_nsec / 1000u;   /* (32-bit: the ARM model's threads called the C
                                                                               library's 64-bit division here; the Vita's clock is in us) */
}
void plat_sleep_us(uint32_t us) { usleep(us); }
void plat_copy(void *dst, const void *src, size_t n) { memcpy(dst, src, n); }
void plat_thread_pin(const char *role) { (void)role; }

static char s_data[512] = ".";
const char *plat_data_dir(void) { return s_data; }

static FILE *s_logf;
void plat_log_flush(void) {}
void plat_log_write(const char *s, size_t n) {
    fwrite(s, 1, n, stdout);
    fflush(stdout);
    if (s_logf) {
        fwrite(s, 1, n, s_logf);
        fflush(s_logf);
    }
}

/* IW_FAKE_VSYNC=<us>: a display with vertical blanks every <us> (testing the PS2 blanks kept in step with it) */
static void fake_vsync(void *arg) {
    uint64_t per = (uint64_t)(uintptr_t)arg, t = plat_time_us();
    for (;;) {
        t += per;
        uint64_t now = plat_time_us();
        if (t > now)
            usleep((useconds_t)(t - now));
        g_plat_vblank_us = plat_time_us();
    }
}
int plat_vsync_report(char *buf, int n, uint64_t wall_us) { (void)buf; (void)n; (void)wall_us; return 0; }
void plat_startup_report(void) {}
void plat_init(void) {
    if (getenv("IW_FAKE_VSYNC"))
        plat_thread_create("vsync", fake_vsync, (void *)(uintptr_t)atoi(getenv("IW_FAKE_VSYNC")), 64, 0);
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
    static int from = -1;   /* IW_SHOW_FROM=n: from the n-th shown picture on */
    if (from < 0)
        from = getenv("IW_SHOW_FROM") ? atoi(getenv("IW_SHOW_FROM")) : 0;
    static int to = -1;   /* IW_SHOW_TO=n: up to the n-th */
    if (to < 0)
        to = getenv("IW_SHOW_TO") ? atoi(getenv("IW_SHOW_TO")) : 0x7FFFFFFF;
    int dump = every > 0 && count % every == 0 && count >= from && count <= to;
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
uint32_t pad_script_buttons(void);
uint32_t plat_pad_buttons(void) { return pad_script_buttons(); }
volatile uint8_t g_render_where;
volatile uint64_t g_gpu_lat_sum;   /* (plat_vita.c's: the GPU's latency, not measured here) */
volatile uint32_t g_gpu_lat_n, g_gpu_lat_max;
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
int plat_list_dir(const char *dir, int (*cb)(const char *name, uint64_t size, int is_dir, void *u), void *u) {
    DIR *d = opendir(dir);
    if (!d)
        return -1;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.')
            continue;
        char p[1024];
        struct stat st;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        if (stat(p, &st) != 0)
            continue;
        if (cb(e->d_name, (uint64_t)st.st_size, S_ISDIR(st.st_mode), u))
            break;
    }
    closedir(d);
    return 0;
}
void plat_file_close(void *f) {
    close(*(int *)f);
    free(f);
}

int iw_main(int argc, char **argv);
/* IW_PROF=<start>,<seconds>: a sampling profiler (SIGPROF at 2 kHz over all threads) from <start> seconds in, for
   <seconds>; the sampled addresses (relative to the executable) go to prof.txt in the data folder */
#include <signal.h>
#include <sys/time.h>
#include <ucontext.h>
#include <sys/syscall.h>
extern char __executable_start;
#define PROF_N (1 << 20)
static uintptr_t s_prof[PROF_N];
static int s_prof_tid[PROF_N];
static volatile int s_prof_n, s_prof_on;
static void prof_sig(int sig, siginfo_t *si, void *uc) {
    (void)sig; (void)si;
    if (!s_prof_on) return;
    int i = __atomic_fetch_add(&s_prof_n, 1, __ATOMIC_RELAXED);
    if (i < PROF_N) {
#if defined(__arm__)
        s_prof[i] = (uintptr_t)((ucontext_t *)uc)->uc_mcontext.arm_pc - (uintptr_t)&__executable_start;   /* (make armrep) */
#else
        s_prof[i] = (uintptr_t)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP] - (uintptr_t)&__executable_start;
#endif
        s_prof_tid[i] = (int)syscall(SYS_gettid);
    }
}
static void *prof_thread(void *arg) {
    (void)arg;
    double start = 0, secs = 10;
    sscanf(getenv("IW_PROF"), "%lf,%lf", &start, &secs);
    usleep((useconds_t)(start * 1e6));
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = prof_sig;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGPROF, &sa, NULL);
    struct itimerval it = {{0, 500}, {0, 500}};
    s_prof_on = 1;
    setitimer(ITIMER_PROF, &it, NULL);
    usleep((useconds_t)(secs * 1e6));
    s_prof_on = 0;
    char p[600];
    snprintf(p, sizeof p, "%s/prof.txt", s_data);
    FILE *f = fopen(p, "w");
    int n = s_prof_n < PROF_N ? s_prof_n : PROF_N;
    for (int i = 0; f && i < n; i++) {
        char comm[32] = "?", path[64];
        snprintf(path, sizeof path, "/proc/self/task/%d/comm", s_prof_tid[i]);
        FILE *cf = fopen(path, "r");
        if (cf) { if (fgets(comm, sizeof comm, cf)) comm[strcspn(comm, "\n")] = 0; fclose(cf); }
        fprintf(f, "%lx %s\n", (unsigned long)s_prof[i], comm);
    }
    if (f) fclose(f);
    snprintf(p, sizeof p, "%s/prof_maps.txt", s_data);
    f = fopen(p, "w");
    if (f) {
        fprintf(f, "base %lx\n", (unsigned long)(uintptr_t)&__executable_start);
        FILE *m = fopen("/proc/self/maps", "r");
        char line[512];
        while (m && fgets(line, sizeof line, m)) fputs(line, f);
        if (m) fclose(m);
        fclose(f);
    }
    rt_log("profile: %d samples to %s", n, p);
    return NULL;
}
int main(int argc, char **argv) {
    extern uint64_t g_launch_us;   /* (tasks.c's start marks; the Vita's clock is the process's own, from 0) */
    g_launch_us = plat_time_us();
    if (getenv("IW_PROF")) {
        pthread_t t;
        pthread_create(&t, NULL, prof_thread, NULL);
    }
    return iw_main(argc, argv);
}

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
/* a GL extension's function (zmap_init: glClipControlEXT) */
void *plat_gl_proc(const char *name) { return (void *)eglGetProcAddress(name); }
/* IW_SHOW=n: every n-th frame shown is written to shots/gpu_<frame>.ppm */
void plat_gl_present(int w, int h) {
    static int every = -1, count;
    if (every < 0)
        every = getenv("IW_SHOW") ? atoi(getenv("IW_SHOW")) : 0;
    static int latest = -1;
    if (latest < 0)
        latest = getenv("IW_SHOT_LATEST") != NULL;
    static int from = -1;   /* IW_SHOW_FROM=n: from the n-th shown picture on */
    if (from < 0)
        from = getenv("IW_SHOW_FROM") ? atoi(getenv("IW_SHOW_FROM")) : 0;
    static int to = -1;   /* IW_SHOW_TO=n: up to the n-th */
    if (to < 0)
        to = getenv("IW_SHOW_TO") ? atoi(getenv("IW_SHOW_TO")) : 0x7FFFFFFF;
    int dump = every > 0 && count % every == 0 && count >= from && count <= to;
    {   /* IW_SHOW_VB=lo-hi: by the vertical blank count instead (every IW_SHOW-th shown picture in it) */
        static int vlo = -1, vhi;
        if (vlo < 0) {
            const char *e = getenv("IW_SHOW_VB");
            vlo = 0; vhi = 0;
            if (e) sscanf(e, "%d-%d", &vlo, &vhi);
        }
        if (vhi > 0) {   /* (IW_CLOCK_STEPS=1: by the game's logic steps instead, the same from run to run) */
            extern volatile uint32_t g_task_steps;
            static int steps = -1;
            if (steps < 0) steps = getenv("IW_CLOCK_STEPS") != NULL;
            int clk = steps ? (int)g_task_steps : (int)g_frame_count;
            dump = every > 0 && count % every == 0 && clk >= vlo && clk <= vhi;
        }
    }
    count++;
    if (latest && count % 10 == 0)
        dump = 2;
    static int stats = -1;   /* IW_SHOW_STATS=1: each shown picture's mean brightness in the log (flicker hunting) */
    if (stats < 0)
        stats = getenv("IW_SHOW_STATS") != NULL;
    if (stats) {
        static uint8_t *sp;
        if (!sp) sp = malloc((size_t)w * h * 4);
        glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, sp);
        uint64_t sum = 0;
        for (int i = 0; i < w * h; i += 7)
            sum += sp[i * 4] + sp[i * 4 + 1] + sp[i * 4 + 2];
        extern void rt_log(const char *fmt, ...);
        rt_log("shown %u: brightness %.1f", g_frame_count, (double)sum / ((w * h + 6) / 7) / 3.0);
    }
    {   /* IW_SCREEN_GRID=step,n[,step,n]: as on the Vita (plat_vita.c), the screen's 32 x 18 grid of brightness, to
           check tools/vita/gridblink.py against the PC's pictures */
        static int gon = -1, gwin;
        static unsigned gstep[2], gn[2];
        extern volatile uint32_t g_task_steps, g_present_frame;
        extern void rt_log(const char *fmt, ...);
        if (gon < 0) {
            const char *e = getenv("IW_SCREEN_GRID");
            gon = e && sscanf(e, "%u,%u,%u,%u", &gstep[0], &gn[0], &gstep[1], &gn[1]) >= 2;
            gwin = 0;
        }
        if (gon && gwin < 2 && gn[gwin] > 0 && g_task_steps >= gstep[gwin] && w == 960 && h == 544) {
            static uint8_t *gp;
            if (!gp) gp = malloc((size_t)w * h * 4);
            glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, gp);
            static char gl[640];
            static const char hx[] = "0123456789abcdef";
            int o = 0;
            for (int cy = 0; cy < 18; cy++) {
                if (cy == 0 || cy == 9)
                    o = snprintf(gl, sizeof gl, "grid %u %u %c ", (unsigned)g_present_frame, (unsigned)g_task_steps, cy ? 'b' : 'a');
                for (int cx = 0; cx < 32; cx++) {
                    uint32_t sum = 0;
                    for (int sy = 0; sy < 4; sy++) {
                        const uint8_t *row = gp + ((size_t)(h - 1 - (cy * 30 + 4 + sy * 7)) * w + cx * 30 + 4) * 4;
                        for (int sx = 0; sx < 4; sx++) {
                            const uint8_t *p = row + sx * 7 * 4;
                            sum += (p[0] * 2 + p[1] * 5 + p[2]) >> 3;
                        }
                    }
                    sum >>= 4;
                    gl[o++] = hx[sum >> 4];
                    gl[o++] = hx[sum & 15];
                }
                if (cy == 8 || cy == 17) {
                    gl[o] = 0;
                    rt_log("%s", gl);
                }
            }
            if (--gn[gwin] == 0) gwin++;
        }
    }
    if (!dump)
        return;
    uint8_t *px = malloc((size_t)w * h * 4);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    char name[64];
    if (dump == 2)
        snprintf(name, sizeof name, "shots/latest.tmp");
    else
        snprintf(name, sizeof name, "shots/gpu_%05u.ppm", getenv("IW_SHOW_SEQ") ? (uint32_t)count - 1 :   /* (IW_SHOW_SEQ: by the shown pictures' count: dqplay) */
                 getenv("IW_CLOCK_STEPS") ? ({ extern volatile uint32_t g_task_steps; g_task_steps; }) : g_frame_count);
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
void plat_ab_apply(uint32_t mask2) { (void)mask2; }

void plat_pmon_thread(int who) { (void)who; }
void plat_pmon_tick(int who) { (void)who; }
void plat_pmon_report(double secs) { (void)secs; }
void plat_pgo_tick(void) {}
