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
    if (every <= 0 || count++ % every)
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
    /* IW_PAD_AUTO=1: press START now and then (to get through title screens unattended) */
    static int autopress = -1;
    if (autopress < 0)
        autopress = getenv("IW_PAD_AUTO") != NULL;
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
