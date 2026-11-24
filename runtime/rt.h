/* Runtime internals shared by the runtime's files (not seen by the recompiled code). */
#ifndef RT_H
#define RT_H

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include "iwcpu.h"

extern uint8_t *g_ram;          /* 32 MB main memory */
extern uint8_t g_spr[0x4000];   /* scratchpad */
extern uint8_t g_vu0mem[0x1000], g_vu0code[0x1000], g_vu1mem[0x4000], g_vu1code[0x4000];
extern volatile uint32_t iw_pending;

/* ------------------------------------------------------------------ log */
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void rt_logv(const char *fmt, va_list ap);
void rt_fatal(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
extern int g_log_level;   /* 0 errors, 1 normal, 2 verbose, 3 everything */
#define LOGV(...) do { if (g_log_level >= 2) rt_log(__VA_ARGS__); } while (0)
#define LOGVV(...) do { if (g_log_level >= 3) rt_log(__VA_ARGS__); } while (0)
int rt_log_once(const char *key, const char *fmt, ...) __attribute__((format(printf, 2, 3)));   /* 1: logged now */

/* ------------------------------------------------------------------ guest helpers */
static inline uint32_t gpr(CPU *c, int n) { return c->r[n].w[0]; }
static inline void set_ret(CPU *c, uint32_t v) { c->r[2].w[0] = v; c->r[2].w[1] = (uint32_t)((int32_t)v >> 31); }
static inline void set_ret64(CPU *c, uint64_t v) { c->r[2].d[0] = v; }
void spr_materialize(void);                    /* (hw.c) the scratchpad's lazy image made real before anything looks at it */
extern volatile int g_spr_lazy_src;            /* (hw.c) its RAM image's offset, or -1 */
static inline void spr_touch(void) { if (__builtin_expect(g_spr_lazy_src >= 0, 0)) spr_materialize(); }
uint8_t *gptr(uint32_t addr);                 /* host pointer for a guest address in RAM or scratchpad, or NULL */
const char *gstr(uint32_t addr);              /* guest C string (NULL if not readable) */
uint32_t g_r32(uint32_t a);
void g_w32(uint32_t a, uint32_t v);
int iw_wide(void);   /* 16:9 (wide.c) */
int rt_strncpy_from_guest(char *dst, uint32_t src, int n);

/* calling guest code from the runtime: runs fn with the given arguments on CPU c, returns v0 */
uint32_t guest_call(CPU *c, uint32_t fn, int nargs, const uint32_t *args);
GuestFn guest_fn(uint32_t addr);              /* NULL if no recompiled function starts there */
const char *guest_fn_name(uint32_t addr);

/* ------------------------------------------------------------------ kernel */
void kernel_init(void);
void kernel_start_main(uint32_t entry);
void kernel_vblank(int start);                /* called by the timer: raise VBLANK start / end */
void kernel_raise_intc(int line);
void kernel_raise_dmac(int ch);
void kernel_queue_cb(uint32_t func, uint32_t a0, uint32_t a1, uint32_t a2);   /* run a guest function in interrupt context */
CPU *kernel_current(void);
uint64_t rt_now_us(void);
/* performance sampling: what the EE (guest) thread is doing, sampled by the timer thread; GPU-side counts */
enum { PERF_GAME, PERF_GS, PERF_VU1, PERF_GPUWAIT, PERF_N };
extern volatile int g_perf_where;
extern volatile uint32_t g_perf_pictures, g_perf_lists;
extern volatile uint64_t g_perf_render_us, g_perf_vu1_us, g_perf_draw_us, g_perf_kick_us;
extern volatile uint32_t g_perf_vu1_calls;
extern int g_gs_threaded;
void kernel_idle_wait_us(uint32_t us);
extern uint32_t g_frame_count;

/* where the game's thread is in the port's own code (kernel.c's sampler: the "ee thread, sampled" line) */
enum { EEW_GUEST, EEW_DMA, EEW_COPY, EEW_QWAIT, EEW_PUBLISH, EEW_SCAN, EEW_IRQ, EEW_SYSCALL, EEW_SKIN, EEW_MIRROR,
       EEW_RAISE, EEW_DMAEND, EEW_MIXOPEN, EEW_N };
extern volatile uint8_t g_ee_where;
#define EEW_PUSH(w) uint8_t eew_save_ = g_ee_where; g_ee_where = (uint8_t)(w)
#define EEW_POP() (g_ee_where = eew_save_)

/* ------------------------------------------------------------------ hardware */
/* (hw.c / gs.c: the fast reads back) the last GS -> EE transfer setting the game's transfers carried */
typedef struct { uint64_t bitbltbuf, trxpos, trxreg; uint32_t left, active, seq; } RbTrx;
extern RbTrx g_rb_trx;
extern RbTrx g_rb_last;
extern int g_rb_fast;
extern volatile uint32_t g_finish_early, g_finish_early_n;
uint32_t hw_read32(uint32_t a);
void hw_write32(uint32_t a, uint32_t v);
uint64_t hw_read64(uint32_t a);
void hw_write64(uint32_t a, uint64_t v);
void hw_write128(uint32_t a, const Q *v);
void hw_init(void);
void dma_kick(int ch);
uint32_t gs_priv_read32(uint32_t a);
void gs_priv_write64(uint32_t a, uint64_t v);
extern uint32_t g_intc_stat, g_intc_mask;

/* GS (gs.c) */
void gs_init(void);
void gs_gif_packet(const uint8_t *data, uint32_t qwc, int path);
void gs_vblank(void);
void gs_set_crt(int interlace, int mode, int field);
uint32_t gs_readback(uint8_t *dst, uint32_t bytes);

/* IPU (ipu.c) */
void ipu_init(void);
uint64_t ipu_read64(uint32_t a);
void ipu_write32(uint32_t a, uint32_t v);
void ipu_fifo_write(const Q *q);
void ipu_fifo_read(Q *q);
void ipu_dma_start(int ch, uint32_t chcr, uint32_t madr, uint32_t qwc, uint32_t tadr);
int ipu_dma_reg(int ch, uint32_t reg, uint32_t *v);
void ipu_dma_stop(int ch);
void hw_read128(uint32_t a, Q *out);

/* VIF (vif.c) */
uint32_t vif1_transfer(const uint32_t *data, uint32_t qwc);
uint32_t vif0_transfer(const uint32_t *data, uint32_t qwc);

/* ------------------------------------------------------------------ IOP side (HLE) */
void iop_init(void);
int cd_open_image(const char *path);
int cd_read_sectors(uint32_t lsn, uint32_t count, void *dst);
int cd_find_file(const char *path, uint32_t *lsn, uint32_t *size);
uint8_t *iop_ram(void);                                        /* the stand-in IOP memory (2 MB) */
/* CRI ADX, the IOP half (cri.c) */
int cri_rpc(uint32_t fno, const uint8_t *send, uint32_t ssize, uint8_t *recv, uint32_t rsize);
void cri_sif_dma(uint32_t dst, uint32_t size);
void cri_mix(int32_t *acc, int frames);
int ams_rpc(uint32_t fno, const uint8_t *send, uint32_t ssize, uint8_t *recv, uint32_t rsize);
void ams_mix(int32_t *acc, int frames);
/* sound output (audio.c): a thread mixing the sources at 48 kHz */
void audio_init(void);

/* ------------------------------------------------------------------ platform (plat_*.c) */
typedef struct PlatThread PlatThread;
typedef struct PlatMutex PlatMutex;
typedef struct PlatCond PlatCond;
PlatThread *plat_thread_create(const char *name, void (*fn)(void *), void *arg, int stack_kb, int core);
void plat_ab_apply(uint32_t mask2);   /* (IW_AB=gs0 / gsalone: the threads' cores as g_ab_mask2 says, Vita) */
void plat_thread_pin(const char *role);   /* the calling thread onto the core for its role (Vita) */
/* IW_PMON (a test, Vita): the ARM performance monitor's counters for a thread (0 the draw thread, 1 the GS thread),
   started on that thread, read on it (a picture's end), reported by the perf thread ("pmon draw:") */
void plat_pmon_thread(int who);
void plat_pmon_tick(int who);
void plat_pmon_report(double secs);
/* (build 205) IW_PGO_GEN (an instrumented Vita build, make VITA_PGO_GEN=1): the profile's counts written to
   ux0:data/iw/iw.profraw every IW_PGO_SECS (60) seconds, called by the perf thread */
void plat_pgo_tick(void);
PlatMutex *plat_mutex_create(void);
void plat_mutex_lock(PlatMutex *m);
void plat_mutex_unlock(PlatMutex *m);
PlatCond *plat_cond_create(void);
void plat_cond_wait(PlatCond *c, PlatMutex *m);
int plat_cond_timedwait_us(PlatCond *c, PlatMutex *m, uint32_t us);
void plat_cond_signal(PlatCond *c);
void plat_cond_broadcast(PlatCond *c);
uint64_t plat_time_us(void);
void plat_sleep_us(uint32_t us);
const char *plat_data_dir(void);              /* where the disc image, saves and the log live */
void plat_log_write(const char *s, size_t n);
void plat_init(void);
void plat_present_text(void);                 /* debug screen refresh, if any */
uint32_t plat_pad_buttons(void);              /* PS2 pad bits, active high (see hle_pad.c) */
void plat_pad_sticks(uint8_t out[4]);
void *plat_alloc_ram(size_t size);
/* a copy of a few KB or more between the queues and main memory: the Vita's DMA engine when it measured faster and
   copied right at start-up (plat_vita.c), else memcpy */
void plat_copy(void *dst, const void *src, size_t n);
void *plat_file_open(const char *path);                       /* read-only, large files */
/* each entry of a folder (name, size, is a folder): cb returns non-zero to stop; -1 if the folder cannot be read */
int plat_list_dir(const char *dir, int (*cb)(const char *name, uint64_t size, int is_dir, void *u), void *u);
long plat_file_pread(void *f, void *buf, size_t n, uint64_t off);
void plat_file_close(void *f);
int plat_audio_open(int rate, int grain);                      /* 0 = ok; stereo 16-bit */
void plat_audio_output(const int16_t *frames);                 /* one grain; blocks until it is taken */

#endif
