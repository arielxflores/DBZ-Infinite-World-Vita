/*
 * GS on the GPU (OpenGL ES 2: vitaGL on the Vita, Mesa on the PC for tests).
 *
 * The GS front end (gsref/gs_core.c) still reads the game's GIF data, keeps the GS registers and GS memory and
 * assembles primitives; with BT3_GS=gpu it hands every primitive here (GsGpu_Draw) instead of rasterising it.
 *
 *   game thread   records the frame: vertices (in render-target pixels), a state block per change (target,
 *                 texture, blending, tests, scissor), texture uploads (decoded from GS memory when a texture
 *                 is first used or has changed: the decode sees GS memory as it is at that draw)
 *   render thread replays a finished frame's list with GL and shows the frame buffer DISPFB points at
 *
 * Render targets: one per GS frame-buffer address (FRAME.FBP), FBW * 64 x 1024 pixels, colour + depth. A texture
 * whose address is a render target's (or lies whole page rows inside one) is sampled from that target.
 * Colour as the GS has it: 0x80 = 1.0 for vertex colour and alpha (the shader rescales). Alpha is stored / 128.
 */
#ifndef PLATFORM_VITA
#include <sys/mman.h>
#endif
#include <math.h>
#include "pc_debug.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../gsref/gs_internal.h"
#include "../gsref/hv_block.h"
#include "../movie.h"
#include "../trace.h"
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

/* The full-screen movies on the 16:9 screen (wide.c): their 4:3 pictures stretched to the width, all of them shown
   (default), or IW_MOVIE_CROP percent of their height cut off (top and bottom halves) and the rest stretched less:
   25 cuts a quarter and stretches nothing. IW_MOVIE_43=1: shown 4:3 in the middle of the screen. (A cut is in the
   movie's own texture: the subtitles the game draws over it stay.) */
int iw_wide(void);   /* (wide.c) */
static void res_init(void);
static float s_rsx, s_rsy;
static int movie_43(void) {
    static int v = -1;
    if (v < 0)
        v = getenv("IW_MOVIE_43") ? atoi(getenv("IW_MOVIE_43")) != 0 : 0;
    return v;
}
static float movie_keep(void) {   /* the part of the movie's height shown (1: all) */
    static float k = -1.0f;
    if (k < 0.0f) {
        const char *e = getenv("IW_MOVIE_CROP");
        float c = e ? (float)atof(e) : 0.0f;
        if (c < 0.0f) c = 0.0f;
        if (c > 25.0f) c = 25.0f;
        k = 1.0f - c / 100.0f;
    }
    return iw_wide() && !movie_43() && movie_gl_fullscreen() ? k : 1.0f;
}

#ifdef PLATFORM_VITA
#include <vitaGL.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/gxm.h>
#else
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#endif

void rt_log(const char *fmt, ...);
int rt_log_once(const char *key, const char *fmt, ...);
uint64_t rt_now_us(void);
void plat_sleep_us(uint32_t us);
extern volatile uint32_t g_perf_pictures, g_perf_lists;
extern volatile uint32_t g_ab_mask2;
#ifdef IW_PC_DEBUG
static int s_twice_off;   /* (PC: IW_TWICE's feature off for its first drawing, twice_check: through the A/B bits) */
#endif
extern volatile uint64_t g_perf_render_us;
extern uint32_t gs_priv_read32(uint32_t a);
extern uint32_t g_frame_count;
extern volatile uint32_t g_task_steps;
static uint32_t area_clock(void) {   /* (IW_GPU_AREA_VB's clock: IW_CLOCK_STEPS=1, the game's logic steps) */
    static int steps = -1;
    if (steps < 0) steps = getenv("IW_CLOCK_STEPS") != NULL;
    return steps ? g_task_steps : g_frame_count;
}
static int s_area_every = -2, s_area_vlo, s_area_vhi;   /* IW_GPU_AREA=n, IW_GPU_AREA_VB=lo-hi: only lists drawn then */
static int s_area_in;   /* (the list being drawn is in IW_GPU_AREA_VB's range: decided as it begins) */
static int area_every(void) {
    if (s_area_every == -2) {
        s_area_every = getenv("IW_GPU_AREA") ? atoi(getenv("IW_GPU_AREA")) : 0;
        if (getenv("IW_GPU_AREA_VB")) sscanf(getenv("IW_GPU_AREA_VB"), "%d-%d", &s_area_vlo, &s_area_vhi);
    }
    return s_area_every;
}
void Gs_DecodeTexture(uint64_t t0, uint64_t texa, uint32_t w, uint32_t h, uint32_t *out);
int plat_gl_init(void);                     /* the GL context, current on the calling thread */
void plat_gl_present(int w, int h);         /* the default framebuffer (w x h) is complete */
void plat_gl_screen(int *w, int *h);
#ifndef PLATFORM_VITA
void *plat_gl_proc(const char *name);       /* (PC) a GL extension's function */
#endif
static float zclear_value(float v);         /* (zmap_init's depth mapping: a depth clear's value) */

/* ------------------------------------------------------------------------------------------------ the list */

typedef struct V {
    float x, y, z;
    float s, t, q;
    uint8_t r, g, b, a;
    uint8_t f, pad[3];       /* fog coefficient; pad[0] 255: the texture coordinates are kept inside box */
    float box[4];            /* drawn bigger than the GS draws it (res_init): the s t a 2D primitive samples kept
                                within its own texels' centres (s0 t0 s1 t1), so that the texels around it in the
                                texture (another picture packed next to it) do not bleed in along its edges */
} V;

/* a vertex of the homogeneous fast path (tools/vu/vuhfp.py): the position before the division by w (the GPU
   divides, and clips), the GS's s t q, colour, fog; 36 bytes, as the VU1 side writes them */
typedef struct HV {
    float x, y, z, w;
    float s, t, q;
    uint8_t r, g, b, a;
    uint8_t f, pad[3];
} HV;

typedef struct DState {
    uint32_t fbp, fbw;
    int tex;                 /* -1 none, >= 0 texture slot, <= -2: render target with fbp = -2 - tex, TEX_MOVIE */
    float tsu, tsv, tov;     /* texture coordinate scale (render-target textures) and v offset */
    uint8_t tfx, tcc, linear, wrap_s, wrap_t;
    uint8_t ate, atst, aref, afail;
    uint8_t abe, ba, bb, bc, bd, fix;
    uint8_t zte, ztst, zmsk, iip;
    uint8_t date;            /* the destination alpha test: 0 off, 1 pass where the frame's alpha is under 0x80, 2 at or over it */
    uint8_t fge, fog_r, fog_g, fog_b;
    uint8_t mask_r, mask_g, mask_b, mask_a;
    uint16_t sx0, sx1, sy0, sy1;
} DState;

enum { OP_DRAW, OP_UPLOAD, OP_COPY_TO_TARGET, OP_FREE, OP_SNAPSHOT };
#define TEX_MOVIE (-100000)      /* the movie player's picture (movie.h) */

typedef struct Op {
    uint8_t kind;
    uint8_t prim;            /* GL_TRIANGLES / GL_LINES / GL_POINTS */
    uint32_t state;          /* index into states */
    uint32_t first, count;   /* vertices */
    uint8_t indexed;         /* triangles through indices (shared vertices of strips): ifirst / icount */
    uint8_t hv;              /* homogeneous vertices: 1 in the GPU arena (or hv without one), 2 in the list's hv; native
                                ones (raw, 48 bytes each, GsGpu_NV): 3 in the arena, 4 in the list's raw */
    uint8_t cull;            /* hv: triangles wound clockwise not drawn (the outlines' facing test) */
    uint8_t stu;             /* hv: s t q not divided by w (the GPU interpolates them as they are) */
    uint8_t nk;              /* hv 3 / 4 (native: GsGpu_NV): the program's kind (hv_block.h's NV_); 0 otherwise */
    uint8_t q1;              /* native: q is 1 at every vertex (the texture read without a division, PV_BOX3) */
    uint8_t ixr;             /* native: its indices in the index ring (s_ixr; ifirst there), not the list's ix */
    uint32_t nat;            /* native: its constants (List.nu) */
    uint32_t ifirst, icount;
    float xo, yo, zs;        /* hv: the GS's XYOFFSET / 16 and the depth scale (times 2), uniforms */
    /* uploads: a texture slot gets new pixels; copies: pixels drawn into a render target */
    int slot;
    uint32_t w, h, x, y;
    uint32_t *pixels;
} Op;

typedef struct List {
    V *v;
    uint32_t nv, cap_v;
    HV *hv;
    uint32_t nhv, cap_hv;
    uint32_t arena_end;      /* the arena's records handed out when the list was finished (Vita: arena_fence) */
    uint32_t raw_end;        /* the raw ring's vertices handed out by then (the draw thread's, as its blocks said) */
    uint32_t narena;         /* homogeneous vertices of this list in the arena (hv 1; those in hv above: hv 2) */
    uint8_t arena_off;       /* this list has used half the arena: the rest of its vertices in hv (never waits on itself) */
    uint8_t ixr_off;         /* this list has used half the index ring: the rest of its native indices in ix */
    uint32_t ixr_end;        /* the index ring's indices handed out when the list was finished */
    DState *st;
    uint32_t nst, cap_st;
    Op *op;
    uint32_t nop, cap_op;
    uint32_t *ix;            /* indices of the indexed draws */
    uint32_t nix, cap_ix;
    uint8_t *raw;            /* native draws' vertices not in the arena (48 bytes each) */
    uint32_t nraw_dir;       /* native blocks of the raw ring's vertices (the PC uploads the ring for them) */
    uint32_t nraw, cap_raw;
    NvHead *nu;              /* native draws' constants, one set an op */
    uint32_t nnu, cap_nu;
    uint32_t disp_fbp, disp_fbw, disp_w, disp_h, disp_dbx, disp_dby;
    int has_display;
    int present;             /* show the display buffer after this list (it was drawn into) */
    uint32_t flip_at;        /* (IW_FLIP_ELIDE) the game's flip, its draws from here to the list's end; ~0u: none */
    uint32_t flip_src;       /* (the buffer it copies: 070) */
    uint8_t flip_left;       /* (the render thread) its draws were left out: present shows flip_src */
    unsigned frame;          /* the game frame it holds */
    uint64_t nominal_us;     /* a decimated fight's drawn step: when its step was due on the game's clock (0: not one) */
} List;

#define NLISTS 3                 /* lists: one being filled, up to two handed to the render thread */
static List s_lists[NLISTS];
static int s_fill;               /* the list the game thread is filling */
/* the platform's threads and locks (rt.h): on the Vita kernel lightweight mutexes and conditions, which do not
   lose wake-ups as pthread-embedded's conditions can; the waits re-check on a timeout anyway */
typedef struct PlatThread PlatThread;
typedef struct PlatMutex PlatMutex;
typedef struct PlatCond PlatCond;
PlatThread *plat_thread_create(const char *name, void (*fn)(void *), void *arg, int stack_kb, int core);
PlatMutex *plat_mutex_create(void);
void plat_mutex_lock(PlatMutex *m);
void plat_mutex_unlock(PlatMutex *m);
PlatCond *plat_cond_create(void);
int plat_cond_timedwait_us(PlatCond *c, PlatMutex *m, uint32_t us);
void plat_cond_broadcast(PlatCond *c);
uint32_t gs_disp_read32(uint32_t a);
extern int g_gs_threaded;
static PlatMutex *s_mx;
static PlatCond *s_cv;
/* the lists handed to the render thread and not drawn yet, oldest first (the first is the one being drawn): the GS
   thread can finish a list while the render thread still draws the one before the last (it waited for each list
   to be drawn before going on with the next) */
static int s_q[NLISTS], s_qh, s_qn;
static int s_busy;
static int s_ready;

#define GROW(arr, n, cap, T) do { if ((n) >= (cap)) { (cap) = (cap) ? (cap) * 2 : 1024; (arr) = realloc((arr), sizeof(T) * (cap)); } } while (0)

/* ---- The homogeneous fast path's vertices go straight into GPU memory (the Vita): a ring of HV records the GPU
   reads where they are (vglBufferData: no copy), written by the GS thread as it takes each block in. Before it was
   written to the list (main memory), then copied by the render thread into vitaGL's pool: a fight's 2 MB a picture
   written, read and written again on the Vita's narrow memory bus. Space is reused once the GPU is done with the
   lists that used it: the render thread queues each list's end with the fence of its last scene (vitaGL's
   query_fence: scenes ended / done by the GPU), the GS thread waits for that before writing over it.
   IW_ARENA=0: the old way. ---- */
/* 512 K vertices, 18 MB (a fight: 56 K a picture); IW_ARENA_KREC (thousands, a power of two): another size (the
   cached arena's test: 18 MB of its own left no memory for the draw thread's stack) */
static uint32_t s_arena_recs = 1u << 19;
#define ARENA_RECS s_arena_recs
static HV *s_arena;                      /* (allocated by the render thread at its start; NULL: the old way) */
static uint32_t s_arena_head;            /* GS thread: records handed out (counting on) */
static uint32_t s_arena_list0;           /* GS thread: s_arena_head when the list being filled began */
/* IW_HV_DIRECT=1: the draw thread puts the fast path's vertices into the arena itself (gs_vu1.c's hfp_call), the GS
   thread only their triangles; the arena's records are then the draw thread's to hand out (s_arena_head is its), the
   GS thread keeps to its lists' memory for anything else, and a list's end is the last block's (s_arena_seen) */
static int s_direct = -1;
static int direct_on(void) {   /* (either thread: from the setting alone) */
    if (s_direct < 0) {
        const char *e = getenv("IW_HV_DIRECT");
        s_direct = e && atoi(e) != 0;
    }
    return s_direct;
}
static uint32_t s_arena_seen;            /* GS thread: the records handed out after the last direct block it took */
/* ---- The native draws' raw ring (build 208, IW_NV_DIRECT, on by default): the draw thread copies a native strip's
   vertices (48 bytes each, as the game's memory has them) from the game's memory straight into GPU memory, after the
   arena's records in the same block (one buffer object: a strip's vertices are drawn by their index from its start,
   stride 48), and its native blocks say where (hv_block.h NV_DIRECT): the GS thread copies nothing (before, the
   vertices went into its queue and then by its copy into the arena: two copies, the second 44% of the GS thread's
   model) and the strips drawn again in a picture are the same vertices. The draw thread hands out the ring's space
   (counting on), each block saying how far it got (NvHead.pad), each list the GS thread finished the furthest
   (List.raw_end), and the render thread's fences free it as the arena's; the draw thread waits for the GPU when it
   is short, and a picture past half the ring sends the rest as before (in its blocks). ---- */
static uint32_t s_raw_v;                 /* (vertices; a power of two; 0: no ring) */
static uint32_t s_raw0;                  /* the ring's first vertex's index in the arena's buffer (its records' bytes / 48) */
static uint32_t s_raw_head;              /* draw thread: vertices handed out (counting on) */
static uint32_t s_raw_frame0;            /* draw thread: s_raw_head at its last frame's end */
static volatile uint32_t s_raw_free;     /* render thread: the vertices the GPU is done with (counting on) */
static uint32_t s_raw_seen;              /* GS thread: the furthest a block it took said */
volatile uint32_t g_raw_waits, g_raw_wait_us;
static uint32_t s_arena_dframe0;         /* draw thread: s_arena_head at its last frame's end */
static volatile uint32_t s_arena_free;   /* records the GPU is done with (counting on): the render thread writes it */
/* lists drawn, with the fence of their last scene: the render thread's alone (build 55 had the GS thread take them
   off, only when it ran short of space: with no fast-path vertices it never did, the queue filled after 64 lists and
   the render thread waited for it for ever, the game stopped at its start-up warning) */
static struct { uint32_t end, rend, iend, fence; } s_fq[64];
static uint32_t s_fq_w, s_fq_r;
/* ---- The native draws' index ring (build 225; IW_IXR=0: not): the GS thread writes the native strips' indices
   (GsGpu_NV: a fight's ~200 KB a picture) straight into GPU memory the element buffer reads where it is
   (vglBufferData), instead of into the list, which the render thread then copied into vitaGL's pool (glBufferData)
   on core 0. Freed by the arena's fences; a list past half the ring keeps the rest of its native indices in ix (it
   never waits on itself). The general and fast-path draws' indices stay in the list (the CPU reads them: the
   shadows' and the stats' passes). IW_IXR_K: its size in thousands of indices (a power of two, 64-4096; 512: 2 MB);
   IW_AB=ixr: not every other period (the third mask's bit 17). ---- */
static uint32_t *s_ixr;                  /* (NULL: none) */
static uint32_t s_ixr_n;                 /* (indices; a power of two) */
static uint32_t s_ixr_head;              /* GS thread: indices handed out (counting on) */
static uint32_t s_ixr_list0;             /* GS thread: s_ixr_head when the list being filled began */
static uint32_t s_ixr_last;              /* GS thread: the last index it wrote there (a strip's join: not read back from GPU memory) */
static volatile uint32_t s_ixr_free;     /* render thread: the indices the GPU is done with (counting on) */
static GLuint s_ixrbo;
volatile uint32_t g_ixr_waits, g_ixr_lists_off;
#define OPIX(L, o) (((o)->ixr ? s_ixr : (L)->ix) + (o)->ifirst)   /* (an op's indices, wherever they are) */
static volatile int s_arena_flush;       /* the GS thread waits for space: the render thread ends its open scene */
volatile uint32_t g_arena_waits, g_arena_wait_us, g_arena_lists_off;
#ifdef PLATFORM_VITA
extern SceGxmNotification query_fence;   /* (vitaGL's buffers.c) */
GLboolean vglEndOpenScene(void);         /* (vitagl-iw.patch) */
static uint32_t gpu_done(void) { return *(volatile uint32_t *)query_fence.address; }
static uint32_t gpu_fence_next(void) { return query_fence.value + 1; }   /* (the scene open now, when it ends) */
static uint32_t gpu_fence_now(void) { return query_fence.value; }        /* (the last scene ended) */
#else
/* (PC, IW_ARENA_HOST: a GPU model for the bookkeeping's test: a scene ends at a list's showing or a flush, and is
   done 5 ms after; IW_ARENA_HOST_RECS: a smaller arena, to make the GS thread wait) */
static volatile uint32_t s_host_ended;
static volatile uint64_t s_host_end_us;
static void host_scene_end(void) { s_host_end_us = rt_now_us(); __atomic_add_fetch(&s_host_ended, 1, __ATOMIC_SEQ_CST); }
static uint32_t gpu_done(void) { return rt_now_us() - s_host_end_us > 5000 ? s_host_ended : s_host_ended - 1; }
static uint32_t gpu_fence_next(void) { return s_host_ended + 1; }
static uint32_t gpu_fence_now(void) { return s_host_ended; }
#endif
/* n contiguous records for the GS thread (their index in the arena), once the GPU is done with them */
static uint32_t arena_reserve(uint32_t n) {
    uint32_t phys = s_arena_head & (ARENA_RECS - 1);
    if (phys + n > ARENA_RECS) {   /* (a block does not wrap: the rest of the ring left out) */
        s_arena_head += ARENA_RECS - phys;
        phys = 0;
    }
    uint64_t t0 = 0;
    while (s_arena_head + n - __atomic_load_n(&s_arena_free, __ATOMIC_ACQUIRE) > ARENA_RECS) {
        if (!t0) {
            t0 = rt_now_us();
            g_arena_waits++;
        }
        s_arena_flush = 1;   /* (the render thread looks every 2 ms) */
        plat_sleep_us(200);
    }
    if (t0)
        g_arena_wait_us += (uint32_t)(rt_now_us() - t0);
    s_arena_head += n;
    return phys;
}
/* n contiguous indices of the index ring for the GS thread (their place in it), once the GPU is done with them; what
   it does not use it gives back (s_ixr_head -= ...: nothing else is handed out in between) */
static uint32_t ixr_reserve(uint32_t n) {
    uint32_t phys = s_ixr_head & (s_ixr_n - 1);
    if (phys + n > s_ixr_n) {   /* (a block does not wrap: the rest of the ring left out) */
        s_ixr_head += s_ixr_n - phys;
        phys = 0;
    }
    uint64_t t0 = 0;
    while (s_ixr_head + n - __atomic_load_n(&s_ixr_free, __ATOMIC_ACQUIRE) > s_ixr_n) {
        if (!t0) {
            t0 = rt_now_us();
            g_ixr_waits++;
        }
        s_arena_flush = 1;   /* (the render thread looks every 2 ms) */
        plat_sleep_us(200);
    }
    if (t0)
        g_arena_wait_us += (uint32_t)(rt_now_us() - t0);
    s_ixr_head += n;
    return phys;
}
/* (the render thread, with the arena) the index ring's size: IW_IXR=0 none; IW_IXR_K thousands of indices */
static uint32_t ixr_size(void) {
    const char *e = getenv("IW_IXR"), *k = getenv("IW_IXR_K");
    if (e && atoi(e) == 0)
        return s_ixr_n = 0;
    uint32_t n = k ? (uint32_t)atoi(k) : 512u;
    while (n & (n - 1)) n &= n - 1;
    if (n < 64) n = 64;
    if (n > 4096) n = 4096;
    return s_ixr_n = n << 10;
}
/* (the render thread) the lists the GPU has finished: their space to the GS thread */
static void arena_poll(void) {
    /* (any one done, not only the oldest: an entry's fence is the scene open after its list, or the next one if none
       was (a list that drew nothing): a later entry done means every list before it is) */
    uint32_t r = s_fq_r, free = s_arena_free, rfree = s_raw_free, ifree = s_ixr_free, done = gpu_done();
    for (uint32_t i = r; i != s_fq_w; i++)
        if ((int32_t)(done - s_fq[i & 63].fence) >= 0) {
            free = s_fq[i & 63].end;
            rfree = s_fq[i & 63].rend;
            ifree = s_fq[i & 63].iend;
            r = i + 1;
        }
    s_fq_r = r;
    __atomic_store_n(&s_arena_free, free, __ATOMIC_RELEASE);
    __atomic_store_n(&s_raw_free, rfree, __ATOMIC_RELEASE);
    __atomic_store_n(&s_ixr_free, ifree, __ATOMIC_RELEASE);
}
static void arena_push(uint32_t end, uint32_t rend, uint32_t iend, uint32_t fence) {
    uint32_t w = s_fq_w;
    if (w - s_fq_r >= 64)   /* (full: the newest one stands for both, a later fence than its own) */
        w--;
    else
        s_fq_w = w + 1;
    s_fq[w & 63].end = end;
    s_fq[w & 63].rend = rend;
    s_fq[w & 63].iend = iend;
    s_fq[w & 63].fence = fence;
}
/* (the render thread, after it ended the open scene for the GS thread: the last list's space again, with the
   fence of what just ended) */
static uint32_t s_fq_last_end, s_fq_last_rend, s_fq_last_iend;
static void arena_fence_refresh(void) {
    arena_push(s_fq_last_end, s_fq_last_rend, s_fq_last_iend, gpu_fence_now());
    arena_poll();
}
/* (the render thread, after each list it drew: what the GPU must finish before that space is written again) */
static void arena_fence(const List *L) {
    if (!s_arena)
        return;
    arena_push(L->arena_end, L->raw_end, L->ixr_end, gpu_fence_next());
    s_fq_last_end = L->arena_end;
    s_fq_last_rend = L->raw_end;
    s_fq_last_iend = L->ixr_end;
    arena_poll();
}

static void hv_from_soa(HV *hv, const uint8_t *data, uint32_t n, uint32_t soff);
/* (the draw thread) IW_HV_DIRECT: whether its fast path puts the vertices into the arena (once the render thread
   has made it) */
int gpu_arena_direct(void) {
    /* (the draw thread, every fast-path batch: the answer kept once the arena is there; the acquire load's barrier
       at every batch waited for the batch before's vertex stores to drain, 1.5% of the draw thread in a fight) */
    static int known = -1;
    if (__builtin_expect(known >= 0, 1))
        return known;
    if (!__atomic_load_n(&s_arena, __ATOMIC_ACQUIRE))
        return 0;
    rt_log("GPU: the fast path's vertices %s", direct_on() ? "put into the arena by the draw thread (IW_HV_DIRECT)" :
           "put into the arena by the GS thread");
    known = direct_on();
    return known;
}
/* n records for the draw thread (their index; the records handed out after them in *end), or NULL: its frame has
   used half the arena (the vertices go through the GS thread's stream then, as without the arena) */
void *gpu_arena_take(uint32_t n, uint32_t *base, uint32_t *end) {
    if (s_arena_head + n + 96 - s_arena_dframe0 > ARENA_RECS / 2) {
        g_arena_lists_off++;
        return NULL;
    }
    *base = arena_reserve(n);
    *end = s_arena_head;
    return &s_arena[*base];
}
void gpu_arena_frame(void) { s_arena_dframe0 = s_arena_head; }   /* (the draw thread, its frame's end) */
void gpu_hv_from_soa(void *dst, const uint8_t *data, uint32_t n, uint32_t soff) { hv_from_soa((HV *)dst, data, n, soff); }
void *gpu_arena_at(uint32_t base) { return &s_arena[base]; }
/* (the render thread, before it makes the arena) IW_NV_DIRECT=0: no ring; IW_NV_RAW_KV: its size in thousands of
   vertices (a power of two, 32-1024; 128 by default: 6 MB, ~7 of a fight's pictures) */
static void raw_ring_size(void) {
    const char *e = getenv("IW_NV_DIRECT"), *ek = getenv("IW_NV_RAW_KV");
    if (e && atoi(e) == 0) {
        s_raw_v = 0;
        return;
    }
    uint32_t k = ek ? (uint32_t)atoi(ek) : 128u;
    while (k & (k - 1)) k &= k - 1;
    if (k < 32) k = 32;
    if (k > 1024) k = 1024;
    s_raw_v = k << 10;
}
/* (the draw thread) whether its native strips can go into the raw ring (the answer kept once the arena is there) */
int gpu_raw_ready(void) {
    static int known = -1;
    if (__builtin_expect(known >= 0, 1))
        return known;
    if (!__atomic_load_n(&s_arena, __ATOMIC_ACQUIRE))
        return 0;
    known = s_raw_v != 0;
    rt_log("GPU: native strips' vertices %s", known ? "copied by the draw thread into GPU memory (the raw ring; IW_NV_DIRECT=0: through the GS thread)" :
           "copied by the GS thread (no raw ring: IW_NV_DIRECT=0)");
    return known;
}
/* whether this frame can have n more of its vertices in the ring (it keeps to half of it: it never waits on itself) */
int gpu_raw_room(uint32_t n) { return s_raw_head + n + 64u - s_raw_frame0 <= s_raw_v / 2u; }
/* n contiguous vertices of the ring for the draw thread, once the GPU is done with them; their index in the buffer */
uint8_t *gpu_raw_take(uint32_t n, uint32_t *idx) {
    uint32_t phys = s_raw_head & (s_raw_v - 1u);
    if (phys + n > s_raw_v) {   /* (a strip does not wrap) */
        s_raw_head += s_raw_v - phys;
        phys = 0;
    }
#ifndef PLATFORM_VITA
    static int nowait = -1;   /* (IW_NV_RAW_NOWAIT=1, the PC's model of the draw thread alone: nothing frees the ring) */
    if (nowait < 0)
        nowait = getenv("IW_NV_RAW_NOWAIT") && atoi(getenv("IW_NV_RAW_NOWAIT"));
    if (nowait)
        s_raw_free = s_raw_head + n > s_raw_v ? s_raw_head + n - s_raw_v : 0;
#endif
    if (__builtin_expect(s_raw_head + n - __atomic_load_n(&s_raw_free, __ATOMIC_ACQUIRE) > s_raw_v, 0)) {
        uint64_t t0 = rt_now_us();
        g_raw_waits++;
        while (s_raw_head + n - __atomic_load_n(&s_raw_free, __ATOMIC_ACQUIRE) > s_raw_v) {
            s_arena_flush = 1;   /* (the render thread looks every 2 ms) */
            plat_sleep_us(200);
            if (rt_now_us() - t0 > 2000000u) {   /* (two seconds: what it waits for, once) */
                static int said;
                if (!said++)
                    rt_log("GPU: the draw thread has waited 2 s for the raw ring: head %u, wanted %u, free %u, the GS thread's furthest %u, fences %u-%u",
                           s_raw_head, n, s_raw_free, s_raw_seen, s_fq_r, s_fq_w);
            }
        }
        g_raw_wait_us += (uint32_t)(rt_now_us() - t0);
    }
    s_raw_head += n;
    *idx = s_raw0 + phys;
    return (uint8_t *)s_arena + 48u * (s_raw0 + phys);
}
uint32_t gpu_raw_head(void) { return s_raw_head; }
void gpu_raw_frame(void) { s_raw_frame0 = s_raw_head; }   /* (the draw thread, its frame's end) */
const uint8_t *gpu_raw_at(uint32_t idx) { return (const uint8_t *)s_arena + 48u * idx; }   /* (the GS thread's fallback) */
/* ---- (build 210) The still strips' region (IW_NV_STILL, on by default; IW_NV_STILL_KV its size in thousands of
   vertices, 64 by default: 3 MB): after the raw ring in the same buffer object, native strips whose vertices do not
   change from picture to picture (the stage's: ~54% of the vertices the draw thread copied into the ring a picture,
   copied again every picture) copied there once and drawn from there in later pictures (gs_vu1.c nv_strip_dir, which
   decides what is still). The draw thread hands its space out from the start; once it is full, or what it holds is
   no longer wanted (new bytes read over it), no more goes there till the GPU is done with every list that may draw
   from it (the raw ring's head at that frame's end freed: every direct block takes a vertex of the ring, so that
   each one's NvHead.pad is past the one before), then it starts again from empty (gs_vu1.c nv_still_frame). ---- */
static uint32_t s_still_v;               /* (vertices; 0: none) */
static uint32_t s_still0;                /* its first vertex's index in the buffer */
static uint32_t s_still_head;            /* draw thread: vertices handed out since it was last empty */
static void still_size(void) {
    const char *e = getenv("IW_NV_STILL"), *ek = getenv("IW_NV_STILL_KV");
    if (!s_raw_v || (e && atoi(e) == 0)) {
        s_still_v = 0;
        return;
    }
    uint32_t k = ek ? (uint32_t)atoi(ek) : 64u;
    if (k > 512) k = 512;
    s_still_v = k << 10;
}
uint32_t gpu_still_size(void) { return s_arena ? s_still_v : 0u; }
/* n vertices of the still region for the draw thread (their index in the buffer), or NULL: full */
uint8_t *gpu_still_take(uint32_t n, uint32_t *idx) {
    if (s_still_head + n > s_still_v)
        return NULL;
    *idx = s_still0 + s_still_head;
    uint8_t *d = (uint8_t *)s_arena + 48u * (s_still0 + s_still_head);
    s_still_head += n;
    return d;
}
uint32_t gpu_still_used(void) { return s_still_head; }
/* ---- (build 218) The skinned strips' arena (IW_NV_SKA, on by default; IW_NV_SKA_KV its size a copy in thousands of
   vertices, 32 by default: 4 copies, 6 MB): after the still region in the same buffer object, the characters' strips
   (those in the pages the skinning writes) placed once (gs_vu1.c ska_*), and their positions and normals written
   there by the skinning itself (hle_skin.c) each step, into the step's copy (its number mod 4), beside the guest's;
   the draw thread then sends each such strip by reference instead of copying it into the raw ring. ---- */
#define SKA_COPIES 4u
static uint32_t s_ska_v;   /* (vertices a copy; 0: none) */
static uint32_t s_ska0;    /* the first copy's first vertex's index in the buffer */
static void ska_size(void) {
    const char *e = getenv("IW_NV_SKA"), *ek = getenv("IW_NV_SKA_KV");
    if (!s_raw_v || (e && atoi(e) == 0)) {
        s_ska_v = 0;
        return;
    }
    uint32_t k = ek ? (uint32_t)atoi(ek) : 32u;
    if (k > 64) k = 64;
    s_ska_v = k << 10;
}
uint32_t gpu_ska_cap(void) { return __atomic_load_n(&s_arena, __ATOMIC_ACQUIRE) ? s_ska_v : 0u; }
uint8_t *gpu_ska_at(uint32_t c, uint32_t i) { return (uint8_t *)s_arena + 48u * (s_ska0 + c * s_ska_v + i); }
uint32_t gpu_ska_index(uint32_t c, uint32_t i) { return s_ska0 + c * s_ska_v + i; }
/* whether the GPU is done with every list that drew from the ring's vertices up to mark (the ring's head at a frame's end) */
int gpu_raw_done(uint32_t mark) { return (int32_t)(__atomic_load_n(&s_raw_free, __ATOMIC_ACQUIRE) - mark) >= 0; }
void gpu_still_empty(void) { s_still_head = 0; }

/* ------------------------------------------------------------------------------------------------ textures (game side) */

#define SLOTS 1024
typedef struct Slot {
    uint64_t key_tex0, key_texa;
    uint32_t gen;            /* sum of the page generations it was last checked at */
    unsigned upseq;          /* gGsUploadSeq when it was last checked: nothing written to GS memory since */
    uint64_t chash;          /* hash of the GS memory it was decoded from (texture and palette pages) */
    uint32_t w, h;
    uint32_t last_frame;
    int used;
    int patched;             /* tex_patch.c knows it (decoded again when its setting changes) */
    int vita;                /* the Options' Vita picture (upload_replace.c): drawn moved, pad_shift */
    uint16_t pw, ph;         /* the picture uploaded into it whole, from its corner (0: not known): put_box's edges */
    uint8_t relief;          /* a line of text cut by the picture's edge: moved a texel right, soft edges added (text_relief) */
} Slot;
static Slot s_slots[SLOTS];
static uint32_t s_frame;
static uint64_t s_tex_bytes;   /* the decoded textures' size in the slots (each RGBA, its full 2^n size) */
volatile uint32_t g_tex_mb, g_tex_freed;
unsigned gGpuTexDecodes, gGpuTexHits, gGpuTexById, gGpuTexHashed;
uint64_t Gs_PagesHash(uint32_t p, uint32_t n);
uint64_t Gs_TextureIdentity(uint64_t t0, uint64_t texa);

static uint32_t tex_pages(uint32_t tbp, uint32_t tbw, uint32_t psm, uint32_t h, uint32_t *first) {
    int bits = Gs_PsmBits(psm);
    uint32_t rowbytes = (tbw ? tbw : 1) * 64 * (uint32_t)bits / 8;
    uint32_t n = (h * rowbytes + 8191) / 8192 + 1;
    *first = tbp / 32;
    return n > 512 ? 512 : n;
}

static uint32_t page_gen_sum(uint32_t tbp, uint32_t tbw, uint32_t psm, uint32_t h, uint32_t cbp) {
    uint32_t first, n = tex_pages(tbp, tbw, psm, h, &first);
    uint32_t sum = 0;
    for (uint32_t p = first; p < first + n; p++)
        sum = sum * 31 + gGsPageGen[p & 511];
    if (Gs_PsmBits(psm) <= 8)
        sum = sum * 31 + gGsPageGen[(cbp / 32) & 511];
    return sum;
}

/* the texture slot for TEX0 (decoded now if new or changed); records the upload. The game uploads many textures
   again in every frame, often several into the same place in turn: when GS memory changed under a texture, its
   content hash finds a slot already decoded from the same bytes before anything is decoded again. */
static unsigned s_slot_seq;   /* (slots given out or freed so far: state_for_cached's memo of a state's slot) */
/* (once a list) a change of tex_patch.c's setting: the textures it changed decoded again */
extern int tex_patch_gen(void);
static void tex_patch_check(void) {
    static int gen = -1;
    int g = tex_patch_gen();
    if (g != gen) {
        if (gen != -1)
            for (int i = 0; i < SLOTS; i++)
                if (s_slots[i].patched && s_slots[i].used) {
                    s_tex_bytes -= (uint64_t)s_slots[i].w * s_slots[i].h * 4;
                    s_slots[i].used = 0;
                    s_slots[i].patched = 0;
                }
        gen = g;
    }
}
/* The game's help lines (the speech bubbles' text: 4-bit pictures of dark lettering on nothing, lines 26 rows apart)
   were made with the text measured to the pixel: a letter at the start or end of the widest line stands on the
   picture's edge with its outer stroke cut off (its anti-aliasing and the curve outside: the "c" of "configuration",
   the "s" of the main menu's "settings"); at the PS2's resolution and blur it does not show, drawn sharp three or
   four times bigger it is cut flat. Such a picture is moved a texel right in its decoded texture (there is room: the
   texture is the next power of two) with a column either side made from its edge columns at 0.4 of their alpha, the
   stroke's edge as the anti-aliasing would have drawn it; sprite_whole draws the picture out to those columns. Only
   whole pictures uploaded from the texture's corner, all their colours dark, three quarters or more clear, and
   lettering touching the left or right edge. IW_TEXT_RELIEF=0: not. */
static int text_relief(uint32_t *px, uint32_t tw, uint32_t th, uint32_t pw, uint32_t ph, int bits) {
    static int on = -1;
    if (on < 0)
        on = !(getenv("IW_TEXT_RELIEF") && atoi(getenv("IW_TEXT_RELIEF")) == 0);
    if (!on || bits != 4 || !pw || !ph || pw + 2 > tw || ph > th || ph % 26u || pw < 32)
        return 0;
    uint32_t clear = 0, edge = 0;
    for (uint32_t y = 0; y < ph; y++) {
        const uint32_t *r = px + (size_t)y * tw;
        for (uint32_t x = 0; x < pw; x++) {
            uint32_t c = r[x], a = c >> 24;
            if (!a) { clear++; continue; }
            if ((c & 0xFF) > 48 || ((c >> 8) & 0xFF) > 48 || ((c >> 16) & 0xFF) > 48)
                return 0;   /* (not dark lettering) */
        }
        edge |= (r[0] >> 24) >= 0x40 || (r[pw - 1] >> 24) >= 0x40;
    }
    if (!edge || clear * 4 < pw * ph * 3)
        return 0;
    for (uint32_t y = 0; y < ph; y++) {
        uint32_t *r = px + (size_t)y * tw;
        memmove(r + 1, r, pw * 4);
        uint32_t l = r[1], rr = r[pw];
        r[0] = (l & 0xFFFFFF) | ((uint32_t)((l >> 24) * 2 / 5) << 24);
        r[pw + 1] = (rr & 0xFFFFFF) | ((uint32_t)((rr >> 24) * 2 / 5) << 24);
    }
    /* (build 194) the column outside the edge from the same letter elsewhere in the picture: the edge's last (first)
       5 columns of a line found the same, row for row, at another place of a line (the font's glyphs are the same
       pixels wherever they stand), the column after (before) them there is the one the edge lacks: nothing when the
       letter is whole (the main menu's "settings": its "s" ends at the edge, as the "s" of "as" ends before a space,
       and the soft copy made it look cut flat), its curve when the letter was cut. Of the columns found: one seen
       twice or more, else an empty one, else a single one; none found: the soft copy above. */
    int fixed = 0;
    for (uint32_t b0 = 0; b0 + 26 <= ph; b0 += 26)
        for (int side = 0; side < 2; side++) {
            const uint32_t K = 5;
            uint32_t ex = side ? pw - K : 0;   /* (the edge's columns, in the picture's own columns) */
            int ink = 0;
            for (uint32_t y = b0; y < b0 + 26; y++)
                ink |= (px[(size_t)y * tw + 1 + (side ? pw - 1 : 0)] >> 24) >= 0x40;
            if (!ink)
                continue;
            uint32_t cand[8][26];
            int cnt[8], nc = 0, empty_seen = 0;
            for (uint32_t c0 = 0; c0 + 26 <= ph; c0 += 26)
                for (uint32_t x = side ? 0 : 1; x + K + (side ? 1 : 0) <= pw; x++) {
                    if (c0 == b0 && x == ex)
                        continue;
                    int same = 1;
                    for (uint32_t y = 0; y < 26 && same; y++) {
                        const uint32_t *a = px + (size_t)(b0 + y) * tw + 1 + ex, *bb = px + (size_t)(c0 + y) * tw + 1 + x;
                        for (uint32_t k = 0; k < K; k++)
                            if (a[k] != bb[k]) { same = 0; break; }
                    }
                    if (!same)
                        continue;
                    uint32_t col[26], any = 0;
                    uint32_t ox = side ? x + K : x - 1;   /* (the column outside, there) */
                    for (uint32_t y = 0; y < 26; y++) {
                        col[y] = px[(size_t)(c0 + y) * tw + 1 + ox];
                        any |= col[y] >> 24;
                    }
                    if (!any) {
                        empty_seen = 1;
                        continue;
                    }
                    int i;
                    for (i = 0; i < nc && memcmp(cand[i], col, sizeof col); i++) {}
                    if (i < nc)
                        cnt[i]++;
                    else if (nc < 8) {
                        memcpy(cand[nc], col, sizeof col);
                        cnt[nc++] = 1;
                    }
                }
            int best = -1;
            for (int i = 0; i < nc; i++)
                if (cnt[i] >= 2 && (best < 0 || cnt[i] > cnt[best]))
                    best = i;
            if (best < 0 && !empty_seen && nc == 1)
                best = 0;
            if (best < 0 && !empty_seen)
                continue;   /* (nothing like it elsewhere: the soft copy) */
            uint32_t dx = side ? pw + 1 : 0;
            for (uint32_t y = 0; y < 26; y++)
                px[(size_t)(b0 + y) * tw + dx] = best >= 0 ? cand[best][y] : 0;
            fixed++;
        }
    static unsigned n;
    if (n++ < 20)
        rt_log("GPU: a help line's picture (%ux%u) cut at its edge: moved a texel right, its edges softened (%d of them from "
               "the same letter elsewhere)", pw, ph, fixed);
    return 1;
}

static int s_mip_hint;   /* (the state being looked up is a homogeneous (3D) draw's: its texture, if new, mipmapped) */
extern void Gs_IdentityExplain(uint64_t t0);
extern uint64_t Gs_TextureUploadHash(uint64_t t0);
extern int pad_pic_hash(uint64_t h);
extern int Gs_TextureUploadSize(uint64_t t0, uint32_t *w, uint32_t *h);
extern int tex_patch_decoded(uint32_t *px, uint32_t tw, uint32_t th);
static int texture_slot(uint64_t t0, uint64_t texa) {
    uint32_t tbp = t0 & 0x3FFF, tbw = (t0 >> 14) & 0x3F, psm = (t0 >> 20) & 0x3F;
    uint32_t tw = 1u << ((t0 >> 26) & 15), th = 1u << ((t0 >> 30) & 15), cbp = (t0 >> 37) & 0x3FFF;
    if (tw > 1024) tw = 1024;
    if (th > 1024) th = 1024;
    uint64_t mkey = t0 & 0x07FFFFFFFFFFFFFFull & ~(3ull << 34);   /* without TCC / TFX (shader state) */
    /* the slot's key: the texture's shape and formats, not where it is (TBP, CBP, CSA, CLD): what it holds is told
       by its identity, the same wherever the game put it this frame */
    uint64_t key = t0 & ~0x3FFFull & ~(0x3FFFull << 37) & ~(0x1FFull << 56) & ~(3ull << 34);
    int bits = Gs_PsmBits(psm);
    uint64_t ktexa = (bits == 24 || bits == 16 || (bits <= 8 && ((t0 >> 51) & 15) != 0)) ? texa : 0;
    /* nothing written to the texture's GS memory pages (or its palette's) since this TEX0 was last looked up: the
       same slot (the game uploads other textures between draws all the time: a check of the pages, not of every
       upload, saves working out the texture's identity again block by block) */
    static struct { uint64_t key, texa, ch; uint32_t gen; int slot; } memo[256];
    uint32_t mh = (uint32_t)((mkey ^ (mkey >> 29) ^ ktexa) * 0x9E3779B97F4A7C15ull >> 56);
    uint32_t pgen = page_gen_sum(tbp, tbw, psm, th, cbp) ^ 0x80000000u;
    static int nomemo = -1;
    if (nomemo < 0) nomemo = getenv("IW_NO_TMEMO") != NULL;
    if (!nomemo && memo[mh].gen == pgen && memo[mh].key == mkey && memo[mh].texa == ktexa) {
        Slot *s = &s_slots[memo[mh].slot];
        if (s->used && s->key_tex0 == key && s->key_texa == ktexa && s->chash == memo[mh].ch) {   /* (not since taken by another) */
            s->last_frame = s_frame;
            gGpuTexHits++;
            return memo[mh].slot;
        }
    }
    /* what the texture is: the uploads that made it, else the content of its GS memory pages */
    uint64_t ch = Gs_TextureIdentity(t0, texa);
    if (ch) {
        gGpuTexById++;
    } else {
        gGpuTexHashed++;
        if (getenv("IW_TEX_DEBUG")) {
            char k[48];
            snprintf(k, sizeof k, "texmem_%llx", (unsigned long long)(key & 0xFFFFFFFFFFFFull));
            static int shown;
            if (shown++ < 12) {
                rt_log("GPU: texture by memory: tbp %04x tbw %u psm %02x %ux%u cbp %04x cpsm %u", tbp, tbw, psm, tw, th, cbp,
                       (unsigned)((t0 >> 51) & 15));
                Gs_IdentityExplain(t0);
            }
        }
        uint32_t first, n = tex_pages(tbp, tbw, psm, th, &first);
        ch = Gs_PagesHash(first, n);
        if (bits <= 8)
            ch = (ch ^ Gs_PagesHash(cbp / 32, 1)) * 1099511628211ull;
        ch = (ch ^ ((uint64_t)tbp << 20 | cbp)) * 0x9E3779B97F4A7C15ull;   /* (pages read from this place) */
        ch |= 1;   /* (never equal to an identity: those are even) */
    }
    uint32_t h = (uint32_t)((key ^ (key >> 29) ^ ktexa ^ ch) * 0x9E3779B97F4A7C15ull >> 40) % SLOTS;
    int free_slot = -1, oldest = -1;
    for (int k = 0; k < 8; k++) {
        int i = (int)((h + (uint32_t)k) % SLOTS);
        Slot *s = &s_slots[i];
        if (s->used && s->key_tex0 == key && s->key_texa == ktexa && s->chash == ch) {
            s->last_frame = s_frame;
            gGpuTexHits++;
            memo[mh].key = mkey; memo[mh].texa = ktexa; memo[mh].gen = pgen; memo[mh].ch = ch; memo[mh].slot = i;
            return i;
        }
        if (!s->used && free_slot < 0)
            free_slot = i;
        if (oldest < 0 || s->last_frame < s_slots[oldest].last_frame)
            oldest = i;
    }
    if (free_slot < 0)
        free_slot = oldest;
    Slot *s = &s_slots[free_slot];
    if (s->used)
        s_tex_bytes -= (uint64_t)s->w * s->h * 4;
    s_tex_bytes += (uint64_t)tw * th * 4;
    s->used = 1;
    s->key_tex0 = key;
    s->key_texa = ktexa;
    s->chash = ch;
    {
        s->vita = bits == 8 && pad_pic_hash(Gs_TextureUploadHash(t0));
        uint32_t uw, uh;
        Gs_TextureUploadSize(t0, &uw, &uh);
        s->pw = (uint16_t)(uw <= tw ? uw : 0);
        s->ph = (uint16_t)(uh <= th ? uh : 0);
#ifdef IW_PC_DEBUG
        if (getenv("IW_SLOT_LOG") && bits <= 8 && tw >= 128)
            rt_log("slot %d: tbp %04x %ux%u psm %02x picture %ux%u step %u", free_slot, tbp, tw, th, psm, s->pw, s->ph, g_task_steps);
#endif
    }
    s_slot_seq++;
    s->w = tw;
    s->h = th;
    s->last_frame = s_frame;
    memo[mh].key = mkey; memo[mh].texa = ktexa; memo[mh].gen = pgen; memo[mh].ch = ch; memo[mh].slot = free_slot;
    List *L = &s_lists[s_fill];
    GROW(L->op, L->nop, L->cap_op, Op);
    Op *o = &L->op[L->nop++];
    memset(o, 0, sizeof *o);
    o->kind = OP_UPLOAD;
    o->slot = free_slot;
    o->w = tw;
    o->h = th;
    o->hv = (uint8_t)(s_mip_hint && tw >= 16 && th >= 16);   /* (an upload's hv: mipmaps made for it, mip_3d) */
    o->x = tbp | (psm << 16);   /* (IW_GPU_AREA's log) */
    o->y = cbp;
    o->pixels = malloc((size_t)tw * th * 4);
    Gs_DecodeTexture(t0, texa, tw, th, o->pixels);
    s->relief = (uint8_t)text_relief(o->pixels, tw, th, s->pw, s->ph, bits);
    {   /* (tex_patch.c: the stick prompt as a Square button) */
        s->patched = tex_patch_decoded(o->pixels, tw, th);
    }
    gGpuTexDecodes++;
#ifdef IW_PC_DEBUG
    {   /* IW_TEX_DUMP=dir (PC): each texture decoded, as a PAM picture (RGBA) named by its pixels' hash */
        static const char *dir = (const char *)-1;
        if (dir == (const char *)-1) dir = getenv("IW_TEX_DUMP");
        if (dir) {
            uint64_t hh = 1469598103934665603ull;
            for (uint32_t k = 0; k < tw * th; k++) hh = (hh ^ o->pixels[k]) * 1099511628211ull;
            char fn[512];
            snprintf(fn, sizeof fn, "%s/%016llx_%ux%u_slot%d_tbp%04x_psm%02x_cbp%04x_tbw%u.pam", dir, (unsigned long long)hh, tw, th,
                     free_slot, tbp, psm, cbp, tbw);
            FILE *f = fopen(fn, "rb");
            if (!f && (f = fopen(fn, "wb"))) {
                fprintf(f, "P7\nWIDTH %u\nHEIGHT %u\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n", tw, th);
                fwrite(o->pixels, 4, (size_t)tw * th, f);
            }
            if (f) fclose(f);
        }
    }
#endif
    if (getenv("IW_TEX_DEBUG")) {
        static unsigned shown;
        if (shown++ % 50 == 0)
            rt_log("GPU: decode #%u: tbp %04x tbw %u psm %02x %ux%u cbp %04x id %016llx (%s)", shown, tbp, tbw, psm, tw, th, cbp,
                   (unsigned long long)ch, (ch & 1) ? "by memory" : "by upload");
    }
    return free_slot;
}

/* The textures' memory kept within a budget (IW_TEX_MB, 40 MB by default): the slots are never freed otherwise, and a
   fight filled the Vita's video memory with them (2.9 MB left; the rest went to main memory, the GPU's slower
   memory). Over the budget, the slots least recently used, none in the last two seconds, are given up (their GL
   textures deleted by the render thread, at an op in the list after every draw that could have used them) until the
   slots take three quarters of it. A texture wanted again is decoded again. */
static void tex_budget(void) {
    static uint64_t budget;
    if (!budget) {
        const char *e = getenv("IW_TEX_MB");
        budget = (uint64_t)(e ? atoi(e) : 40) << 20;
        if (budget < (8u << 20)) budget = 8u << 20;
    }
    g_tex_mb = (uint32_t)(s_tex_bytes >> 20);
    if (s_tex_bytes <= budget || (s_frame & 15))
        return;
    List *L = &s_lists[s_fill];
    uint64_t goal = budget / 4 * 3;
    while (s_tex_bytes > goal) {
        int oldest = -1;
        for (int i = 0; i < SLOTS; i++)
            if (s_slots[i].used && s_frame - s_slots[i].last_frame > 120 &&
                (oldest < 0 || s_slots[i].last_frame < s_slots[oldest].last_frame))
                oldest = i;
        if (oldest < 0)
            break;
        Slot *sl = &s_slots[oldest];
        s_tex_bytes -= (uint64_t)sl->w * sl->h * 4;
        sl->used = 0;
        s_slot_seq++;
        GROW(L->op, L->nop, L->cap_op, Op);
        Op *o = &L->op[L->nop++];
        memset(o, 0, sizeof *o);
        o->kind = OP_FREE;
        o->slot = oldest;
        g_tex_freed++;
    }
    g_tex_mb = (uint32_t)(s_tex_bytes >> 20);
}

/* ------------------------------------------------------------------------------------------------ render targets (both sides) */

#define TARGETS 24
/* the GS rows a render target keeps (IW_TGT_H, 512 by default): the game's frame buffers are 448 rows (000 and 070
   one after the other in GS memory), its others less; 1024 made each target 960 x 1243 at the screen's resolution,
   colour and depth 9.5 MB of the Vita's 128 MB of video memory (with the textures, a fight ran out of it) */
static int tgt_h(void) {
    static int h;
    if (!h) {
        const char *e = getenv("IW_TGT_H");
        h = e ? atoi(e) : 512;
        h = h <= 256 ? 256 : h <= 512 ? 512 : 1024;
    }
    return h;
}
#define TGT_H tgt_h()
typedef struct Tgt {
    uint32_t fbp, fbw;
    int used;
    GLuint tex, fbo, depth;      /* render thread only */
    int w, h;
    uint32_t last_frame;
    uint32_t drawn_h;            /* rows draws into it reach (scissor): below them, GS memory there is not a picture
                                    the GPU drew (a movie's frame uploaded under a 1024-row target, say) */
} Tgt;
static Tgt s_tgt[TARGETS];       /* game-side view: which fbp are targets (the GL objects are created by the render thread) */

static int target_find(uint32_t fbp) {
    for (int i = 0; i < TARGETS; i++)
        if (s_tgt[i].used && s_tgt[i].fbp == fbp)
            return i;
    return -1;
}

static uint32_t s_tgt_gen;   /* bumped when the render targets change (what textures may come from them) */
uint32_t g_tgen_why[4];      /* (PC log) wider, new, taller, other */
static int target_note(uint32_t fbp, uint32_t fbw) {
    int i = target_find(fbp);
    if (i >= 0) {
        if (fbw > s_tgt[i].fbw) {
            s_tgt[i].fbw = fbw;
            gGsStateSerial++;
            s_tgt_gen++;
            g_tgen_why[0]++;
        }
        s_tgt[i].last_frame = s_frame;
        return i;
    }
    for (i = 0; i < TARGETS; i++)
        if (!s_tgt[i].used)
            break;
    if (i == TARGETS) {
        i = 0;
        for (int k = 1; k < TARGETS; k++)
            if (s_tgt[k].last_frame < s_tgt[i].last_frame)
                i = k;
    }
    s_tgt[i].used = 1;
    s_tgt[i].fbp = fbp;
    s_tgt[i].fbw = fbw ? fbw : 10;
    s_tgt[i].last_frame = s_frame;
    s_tgt[i].drawn_h = 0;
    gGsStateSerial++;   /* textures at this address now come from the target */
    s_tgt_gen++;
    g_tgen_why[1]++;
    return i;
}

/* a render target lives at this GS memory block address (uploads there go to the GPU's copy) */
int GsGpu_TargetAt(uint32_t dbp) {
    for (int i = 0; i < TARGETS; i++)
        if (s_tgt[i].used && s_tgt[i].fbp * 32 == dbp)
            return 1;
    return 0;
}

static int target_width(uint32_t fbw) { return (int)(fbw ? fbw : 10) * 64; }
/* (build 260) A FRAME wider than 1024 pixels is none of the game's (its widest is 512: FBW 8): the planet seen from
   space sent the GS vertex floats as register writes (a VIF1 stream read out of step), FRAMEs among them with FBW up
   to 63 at random places: each made a target of up to 7560 x 622 (36 MB with its depth), the Vita's video memory
   gone in a few, the screen black and the game stopped (players' C2-12828-1). Such draws go to one small target of
   their own (place 7fff, never shown: state_for), and no target of the game's is noted or made again wider for them. */
#define TGT_FBW_MAX 16u
#define TGT_JUNK 0x7FFFu

/* ------------------------------------------------------------------------------------------------ recording (game thread) */

static DState s_cur;
static int s_have_cur;

volatile uint32_t g_gs_state_builds;
static void state_for(int ctx, DState *d) {
    g_gs_state_builds++;
    uint64_t prim = gGs.prim;
    uint64_t frame = gGs.frame[ctx], zbuf = gGs.zbuf[ctx], test = gGs.test[ctx], alpha = gGs.alpha[ctx];
    uint64_t tex0 = gGs.tex0[ctx], tex1 = gGs.tex1[ctx], clamp = gGs.clamp[ctx], sc = gGs.scissor[ctx];
    memset(d, 0, sizeof *d);
    d->fbp = (uint32_t)(frame & 0x1FF);
    d->fbw = (uint32_t)((frame >> 16) & 0x3F);
    if (__builtin_expect(d->fbw > TGT_FBW_MAX, 0)) {
        static unsigned n;
        if (n++ < 4) rt_log("GPU: a FRAME %u pixels wide (place %03x) is not the game's: its draws go nowhere", d->fbw * 64u, d->fbp);
        d->fbp = TGT_JUNK;
        d->fbw = 1;
    }
    d->tex = -1;
    d->tsu = d->tsv = 1.0f;
    if ((prim >> 4) & 1) {   /* TME */
        uint32_t tbp = tex0 & 0x3FFF;
        int t = -1;
        /* the movie's frame: the player's picture stands in for it (the game uploads none) */
        if (tbp == g_movie_tbp && Gs_PsmBits((uint32_t)(tex0 >> 20) & 0x3F) >= 24) {
            uint32_t tw = 1u << ((tex0 >> 26) & 15), th = 1u << ((tex0 >> 30) & 15);
            t = 0;
            d->tex = TEX_MOVIE;
#ifdef PLATFORM_VITA
            /* (the copy's power-of-two planes, the picture in their corner; the game's sprite reaches its g_movie_w x h,
               the picture's own size may be larger: movies/hd) */
            d->tsu = (float)tw / (float)g_movie_w * (float)g_movie_pw / (float)movie_pot((uint32_t)g_movie_pw);
            d->tsv = (float)th / (float)g_movie_h * (float)g_movie_ph / (float)movie_pot((uint32_t)g_movie_ph);
#else
            d->tsu = (float)tw / (float)g_movie_w;
            d->tsv = (float)th / (float)g_movie_h;
#endif
            d->tov = 0;
        }
        /* a render target as texture: its base exactly, else whole page rows inside one */
        for (int i = 0; i < TARGETS && t < 0; i++) {
            if (s_tgt[i].used && s_tgt[i].fbp * 32 == tbp && Gs_PsmBits((uint32_t)(tex0 >> 20) & 0x3F) >= 16) {
                t = i;
                uint32_t tw = 1u << ((tex0 >> 26) & 15), th = 1u << ((tex0 >> 30) & 15);
                d->tex = -2 - (int)s_tgt[i].fbp;
                d->tsu = (float)tw / (float)target_width(s_tgt[i].fbw);
                d->tsv = (float)th / (float)TGT_H;
                d->tov = 0;
            }
        }
        for (int i = 0; i < TARGETS && t < 0; i++) {
            if (!s_tgt[i].used)
                continue;
            uint32_t base = s_tgt[i].fbp * 32, rowblocks = 32 * (s_tgt[i].fbw ? s_tgt[i].fbw : 10);
            if (tbp >= base && tbp < base + rowblocks * (TGT_H / 32) && (tbp - base) % rowblocks == 0 &&
                (tbp - base) / rowblocks * 32 < s_tgt[i].drawn_h && Gs_PsmBits((uint32_t)(tex0 >> 20) & 0x3F) >= 16) {
                t = i;
                uint32_t tw = 1u << ((tex0 >> 26) & 15), th = 1u << ((tex0 >> 30) & 15);
                d->tex = -2 - (int)s_tgt[i].fbp;
                d->tsu = (float)tw / (float)target_width(s_tgt[i].fbw);
                d->tsv = (float)th / (float)TGT_H;
                d->tov = (float)((tbp - base) / rowblocks * 32) / (float)TGT_H;
            }
        }
        if (t < 0) {
            g_gs_where = GSW_TEX;
            d->tex = texture_slot(tex0, gGs.texa);
            g_gs_where = GSW_STATE;
        }
#ifdef IW_PC_DEBUG
        if ((tex1 >> 2) & 7) {   /* (PC: mipmaps asked for: TEX1.MXL, MMIN, L, K) */
            char key[48];
            snprintf(key, sizeof key, "mip%llx/%llx", (unsigned long long)((tex1 >> 2) & 7), (unsigned long long)((tex1 >> 6) & 7));
            rt_log_once(key, "GS: mipmaps asked for: TEX1 %llx (MXL %u MMAG %u MMIN %u L %u K %d), tex0 %llx, step %u",
                        (unsigned long long)tex1, (unsigned)((tex1 >> 2) & 7), (unsigned)((tex1 >> 5) & 1), (unsigned)((tex1 >> 6) & 7),
                        (unsigned)((tex1 >> 19) & 3), (int)(((int64_t)(tex1 << 20)) >> 52), (unsigned long long)tex0, g_task_steps);
        }
#endif
        d->tfx = (uint8_t)((tex0 >> 35) & 3);
        d->tcc = d->tex == TEX_MOVIE ? 0 : (uint8_t)((tex0 >> 34) & 1);   /* (the picture's alpha: the vertices') */
        d->linear = (uint8_t)(((tex1 >> 5) & 1) | ((tex1 >> 6) & 1));
        d->wrap_s = (uint8_t)(clamp & 3);
        d->wrap_t = (uint8_t)((clamp >> 2) & 3);
    }
    if ((test >> 14) & 1)   /* DATE (gc_blend: done by blending where it can be) */
        d->date = (uint8_t)(((test >> 15) & 1) ? 2 : 1);
#ifdef IW_PC_DEBUG
    if ((test >> 14) & 1) {   /* (PC: where the game asks for it) */
        extern volatile uint32_t g_task_steps;
        char key[48];
        snprintf(key, sizeof key, "date%llx/%x", (unsigned long long)(test & 0xFFFFF), (unsigned)(frame & 0x1FF));
        rt_log_once(key, "GS: destination alpha test asked for (TEST %05llx: DATM %u), FRAME %03x psm %02x, tex0 %llx, alpha %llx, step %u",
                    (unsigned long long)(test & 0xFFFFF), (unsigned)((test >> 15) & 1), (unsigned)(frame & 0x1FF),
                    (unsigned)((frame >> 24) & 0x3F), (unsigned long long)tex0, (unsigned long long)alpha, g_task_steps);
    }
#endif
#ifdef IW_PC_DEBUG
    if ((prim >> 7) & 1)   /* (PC: PRIM.AA1, the GS's edge antialiasing: not done) */
        rt_log_once("aa1", "GS: AA1 (edge antialiasing) asked for: PRIM %llx, FRAME %llx, ALPHA %llx, step %u", (unsigned long long)prim,
                    (unsigned long long)frame, (unsigned long long)alpha, g_task_steps);
#endif
    if (test & 1) {   /* ATE */
        d->ate = 1;
        d->atst = (uint8_t)((test >> 1) & 7);
        d->aref = (uint8_t)((test >> 4) & 0xFF);
        d->afail = (uint8_t)((test >> 12) & 3);
    }
    if ((prim >> 6) & 1) {   /* ABE */
        d->abe = 1;
        d->ba = (uint8_t)(alpha & 3);
        d->bb = (uint8_t)((alpha >> 2) & 3);
        d->bc = (uint8_t)((alpha >> 4) & 3);
        d->bd = (uint8_t)((alpha >> 6) & 3);
        d->fix = (uint8_t)((alpha >> 32) & 0xFF);
    }
    if ((test >> 16) & 1) {   /* ZTE */
        d->zte = 1;
        d->ztst = (uint8_t)((test >> 17) & 3);
    } else
        d->ztst = 1;
    d->zmsk = (uint8_t)((zbuf >> 32) & 1);
    d->iip = (uint8_t)((prim >> 3) & 1);
    if ((prim >> 5) & 1) {   /* FGE */
        d->fge = 1;
        d->fog_r = (uint8_t)gGs.fogcol;
        d->fog_g = (uint8_t)(gGs.fogcol >> 8);
        d->fog_b = (uint8_t)(gGs.fogcol >> 16);
    }
    uint32_t fbmsk = (uint32_t)(frame >> 32);
    d->mask_r = (fbmsk & 0xFF) == 0xFF;
    d->mask_g = (fbmsk & 0xFF00) == 0xFF00;
    d->mask_b = (fbmsk & 0xFF0000) == 0xFF0000;
    d->mask_a = (fbmsk & 0xFF000000u) == 0xFF000000u;
    d->sx0 = (uint16_t)(sc & 0x7FF);
    d->sx1 = (uint16_t)((sc >> 16) & 0x7FF);
    d->sy0 = (uint16_t)((sc >> 32) & 0x7FF);
    d->sy1 = (uint16_t)((sc >> 48) & 0x7FF);
}

/* The draw states worked out before, by the registers they come from: the VU1 programs switch between a few
   states thousands of times a frame (an object, its outline, its shadow ...). The texture slot is looked up again
   on a hit (texture_slot's own memo: the texture's GS memory pages unchanged), render targets as textures through
   their generation. */
typedef struct SKey { uint64_t prim, frame, zbuf, test, alpha, tex0, tex1, clamp, sc, texa, fogcol; uint32_t ctx, tgen, mtbp, mw, mh, pad; } SKey;
/* (1024 entries in pairs, by the key's hash: character select draws ~200 states a picture that the 256 entries of
   one way each had lost again by the next picture, all of them worked out again every picture; IW_SCACHE_SMALL=1:
   256 entries, one way, as before) */
#define SCACHE_N 1024
static struct { SKey k; DState d; uint64_t h; int valid; uint32_t used; } s_scache[SCACHE_N];
unsigned g_gs_state_hits, g_gs_state_mru, g_gs_slot_memo;
unsigned g_sc_conflict, g_sc_cold;   /* (PC, IW_TGEN_LOG) */
#ifndef PLATFORM_VITA
static void scache_check(int ctx, const DState *d) {
    static int on = -1;
    static unsigned n, bad;
    if (on < 0) on = getenv("IW_SCACHE_CHECK") != NULL;
    if (!on) return;
    DState f;
    state_for(ctx, &f);
    f.tex = d->tex;   /* (looked up again by the caller) */
    n++;
    if (memcmp(&f, d, sizeof f) && bad++ < 20)
        rt_log("scache check: a state found differs from its working out (prim %llx test %llx alpha %llx tex1 %llx clamp %llx)",
               (unsigned long long)gGs.prim, (unsigned long long)gGs.test[ctx], (unsigned long long)gGs.alpha[ctx],
               (unsigned long long)gGs.tex1[ctx], (unsigned long long)gGs.clamp[ctx]);
    if (n % 500000 == 0) rt_log("scache check: %u states, %u different", n, bad);
}
#endif
static void state_for_cached(int ctx, DState *d) {
    SKey k;
    memset(&k, 0, sizeof k);
    k.prim = gGs.prim; k.frame = gGs.frame[ctx]; k.zbuf = gGs.zbuf[ctx]; k.test = gGs.test[ctx]; k.alpha = gGs.alpha[ctx];
    k.tex0 = gGs.tex0[ctx]; k.tex1 = gGs.tex1[ctx]; k.clamp = gGs.clamp[ctx]; k.sc = gGs.scissor[ctx];
    k.texa = gGs.texa; k.fogcol = gGs.fogcol; k.ctx = (uint32_t)ctx; k.tgen = s_tgt_gen;
    k.mtbp = (uint32_t)g_movie_tbp; k.mw = movie_key_w(); k.mh = movie_key_h();
    /* (only the bits state_for reads: character select's sprites each come with their own region clamp (CLAMP's
       MINU..MAXV, which the state does not use) and TEST's upper word holds whatever the game left there; each such
       draw's state was worked out again, ~200 a picture. IW_SCACHE_FULLKEY=1: the whole registers, as before;
       IW_SCACHE_CHECK=1 (PC): each state found worked out again and compared) */
    static int fullkey = -1;
    if (fullkey < 0) fullkey = getenv("IW_SCACHE_FULLKEY") != NULL;
    if (!fullkey) {
        k.test &= 0x7FFFFull;
        k.alpha &= 0xFF000000FFull;
        k.tex1 &= 0x60ull;
        k.clamp &= 0xFull;
        k.sc &= 0x07FF07FF07FF07FFull;
        k.fogcol = (k.prim >> 5) & 1 ? k.fogcol & 0xFFFFFFull : 0;   /* (read only with FGE; its upper bits junk too) */
    }
    static int off = -1;
    if (off < 0) off = getenv("IW_NO_SCACHE") != NULL;
    if (off) {
        state_for(ctx, d);
        return;
    }
    /* (the last few states first, most recent first: the programs go A B A B, an object and its outline, ~2500 changes
       a picture; the 45 KB table's lines were mostly out of the first-level cache by the time a state came back) */
    /* (and each one's texture slot, with the uploads and the slots given out as they were then: while neither has
       changed since, texture_slot would find the same one) */
    /* (the key's hash looked at before the key itself, and the order kept as indices: a host fight's GS thread spent
       ~2% of its instructions comparing keys of states that were not the one, and moving the entries to the front) */
    uint64_t h = k.prim * 0x9E3779B97F4A7C15ull;
    {
        const uint64_t *w = (const uint64_t *)&k;
        for (unsigned i = 1; i < sizeof k / 8; i++)
            h = (h ^ w[i]) * 0x9E3779B97F4A7C15ull;
    }
    static struct { SKey k; uint64_t h; DState d; int slot; unsigned useq, sseq; } mru[4];
    static uint8_t ord[4] = {0, 1, 2, 3};
    static int mru_n;
    int j;
    for (j = 0; j < mru_n; j++)
        if (mru[ord[j]].h == h && memcmp(&mru[ord[j]].k, &k, sizeof k) == 0)
            break;
    if (j < mru_n) {
        uint8_t e = ord[j];
        if (j) {   /* (to the front) */
            memmove(&ord[1], &ord[0], (size_t)j);
            ord[0] = e;
        }
        *d = mru[e].d;
#ifdef IW_PC_DEBUG
        scache_check(ctx, d);
#endif
        g_gs_state_mru++;
        if (d->tex >= 0) {
            if (mru[e].useq == gGsUploadSeq && mru[e].sseq == s_slot_seq && mru[e].slot >= 0) {
                d->tex = mru[e].slot;
                s_slots[d->tex].last_frame = s_frame;
                gGpuTexHits++;
                g_gs_slot_memo++;
#ifdef IW_PC_DEBUG
                static int chk = -1;
                if (chk < 0) chk = getenv("IW_SLOT_MEMO_CHECK") != NULL;
                if (chk) {   /* (PC: looked up as well, and compared) */
                    static unsigned n_, bad;
                    int t = texture_slot(k.tex0, k.texa);
                    n_++;
                    if (t != d->tex && bad++ < 10)
                        rt_log("slot memo check: %d remembered, %d looked up (tex0 %016llx)", d->tex, t, (unsigned long long)k.tex0);
                    if (n_ % 200000 == 0)
                        rt_log("slot memo check: %u, %u wrong", n_, bad);
                }
#endif
            } else {
                g_gs_where = GSW_TEX;
                d->tex = texture_slot(k.tex0, k.texa);
                g_gs_where = GSW_STATE;
                mru[e].slot = d->tex;
                mru[e].useq = gGsUploadSeq;
                mru[e].sseq = s_slot_seq;
            }
        }
        g_gs_state_hits++;
        return;
    }
    static int small = -1;
    static uint32_t use_clock;
    if (small < 0) small = getenv("IW_SCACHE_SMALL") != NULL;
    unsigned idx;
    int hit;
    if (small) {
        idx = (unsigned)(h >> 56);
        hit = s_scache[idx].valid && memcmp(&s_scache[idx].k, &k, sizeof k) == 0;
    } else {
        unsigned i0 = (unsigned)(h >> 54) & (SCACHE_N - 2), i1 = i0 + 1;
        if (s_scache[i0].valid && s_scache[i0].h == h && memcmp(&s_scache[i0].k, &k, sizeof k) == 0) idx = i0, hit = 1;
        else if (s_scache[i1].valid && s_scache[i1].h == h && memcmp(&s_scache[i1].k, &k, sizeof k) == 0) idx = i1, hit = 1;
        else {   /* (into the empty one, else the one used least lately) */
            hit = 0;
            idx = !s_scache[i0].valid ? i0 : !s_scache[i1].valid ? i1 : (int32_t)(s_scache[i0].used - s_scache[i1].used) <= 0 ? i0 : i1;
        }
        s_scache[idx].used = ++use_clock;
    }
#ifdef IW_PC_DEBUG
    if (!hit) { if (s_scache[idx].valid) g_sc_conflict++; else g_sc_cold++; }
    {   /* (PC, IW_SCACHE_LOG=n: the n misses after the 20000th, their keys) */
        static int lg = -1; static unsigned nm;
        if (lg < 0) lg = getenv("IW_SCACHE_LOG") ? atoi(getenv("IW_SCACHE_LOG")) : 0;
        if (lg && !hit && ++nm > 20000 && nm <= 20000u + (unsigned)lg)
            rt_log("scache miss: prim %llx frame %llx zbuf %llx test %llx alpha %llx tex0 %llx tex1 %llx clamp %llx sc %llx texa %llx fog %llx ctx %u",
                   (unsigned long long)k.prim, (unsigned long long)k.frame, (unsigned long long)k.zbuf, (unsigned long long)k.test,
                   (unsigned long long)k.alpha, (unsigned long long)k.tex0, (unsigned long long)k.tex1, (unsigned long long)k.clamp,
                   (unsigned long long)k.sc, (unsigned long long)k.texa, (unsigned long long)k.fogcol, k.ctx);
    }
#endif
    if (!hit) {
        state_for(ctx, d);   /* (its texture slot looked up in there) */
        s_scache[idx].k = k;
        s_scache[idx].d = *d;
        s_scache[idx].h = h;
        s_scache[idx].valid = 1;
    } else {
        *d = s_scache[idx].d;
#ifdef IW_PC_DEBUG
        scache_check(ctx, d);
#endif
        if (d->tex >= 0) {   /* (the texture slot looked up again, its pages may have changed) */
            g_gs_where = GSW_TEX;
            d->tex = texture_slot(k.tex0, k.texa);
            g_gs_where = GSW_STATE;
        }
    }
    {   /* (into the least recent entry, which goes to the front) */
        uint8_t e = ord[3];
        memmove(&ord[1], &ord[0], 3);
        ord[0] = e;
        mru[e].k = k;
        mru[e].h = h;
        mru[e].d = *d;
        mru[e].slot = d->tex >= 0 ? d->tex : -1;
        mru[e].useq = gGsUploadSeq;
        mru[e].sseq = s_slot_seq;
        if (mru_n < 4) mru_n++;
    }
    if (!hit)
        return;
    g_gs_state_hits++;
}

static void put(List *L, const GsVertex *g, const GsVertex *col, float tw, float th, int fst, float zscale, int ti, float x, float y) {
    GROW(L->v, L->nv, L->cap_v, V);
    V *v = &L->v[L->nv++];
    v->x = x;
    v->y = y;
    v->z = (float)g->z * zscale;
    if (fst) {
        v->s = (float)g->u / 16.0f / tw;
        v->t = (float)g->v / 16.0f / th;
        v->q = 1.0f;
    } else {
        v->s = g->s;
        v->t = g->t;
        v->q = g->q != 0.0f ? g->q : 1.0f;
    }
    v->r = col->r;
    v->g = col->g;
    v->b = col->b;
    v->a = col->a;
    v->f = g->f;
    v->pad[0] = v->pad[1] = v->pad[2] = 0;
    (void)ti;
}

/* ---- the draw for a primitive: the state (only when something it reads changed), the op it goes into ---- */
typedef struct DrawCtx {
    Op *o;
    float tw, th, zscale;
    int fst, flat, ti;
} DrawCtx;

/* (gs.c's reads back) pages n from p marked drawn by the GPU: this thread's own copy first, the shared map only for
   pages new to it */
static void gpu_pages_mark(uint32_t p, uint32_t n) {
    extern volatile uint32_t g_gpu_pages[16];
    static uint32_t seen[16];
    if (n > 512) n = 512;
    while (n) {
        uint32_t pg = p & 511, b = pg & 31, k = 32 - b < n ? 32 - b : n;
        uint32_t m = (k == 32 ? ~0u : ((1u << k) - 1u)) << b;
        if ((seen[pg >> 5] & m) != m) {
            seen[pg >> 5] |= m;
            __atomic_fetch_or(&g_gpu_pages[pg >> 5], m, __ATOMIC_RELAXED);
        }
        p += k;
        n -= k;
    }
}

/* The last few states of each context by the registers' signature (gs_core.c gGsRegSig, build 162): the VU1
   programs' A B A B (an object, its outline) found again without the key built and hashed (state_for_cached), with
   the texture slot remembered as its memo does. IW_GS_SIG=0: not; IW_AB=gssig: not by turns; IW_GS_SIG_CHECK=1 (PC):
   each one found worked out as well, and compared. */
typedef struct { uint64_t sig; DState d; uint32_t tgen, mtbp, mw, mh; int slot, valid; unsigned useq, sseq; } DSig;
static DSig s_dsig[2][4];
static uint8_t s_dsig_next[2];
static int s_dsig_on = -1;
volatile uint32_t g_gs_sig_hits;
static int dsig_find(int ctx, DState *d) {
    extern volatile uint32_t g_ab_mask2;
    extern uint64_t gGsRegSig;
    if (s_dsig_on < 0)
        s_dsig_on = !(getenv("IW_GS_SIG") && atoi(getenv("IW_GS_SIG")) == 0) && !getenv("IW_SCACHE_FULLKEY") && !getenv("IW_NO_SCACHE");
    if (!s_dsig_on || (g_ab_mask2 & 65536u))
        return 0;
    uint64_t sig = gGsRegSig;
    DSig *t = s_dsig[ctx & 1];
    for (int k = 0; k < 4; k++) {
        DSig *e = &t[k];
        if (e->sig != sig || !e->valid || e->tgen != s_tgt_gen || e->mtbp != (uint32_t)g_movie_tbp || e->mw != movie_key_w() ||
            e->mh != movie_key_h())
            continue;
        *d = e->d;
        if (d->tex >= 0) {
            if (e->useq == gGsUploadSeq && e->sseq == s_slot_seq && e->slot >= 0) {
                d->tex = e->slot;
                s_slots[d->tex].last_frame = s_frame;
                gGpuTexHits++;
                g_gs_slot_memo++;
            } else {
                g_gs_where = GSW_TEX;
                d->tex = texture_slot(gGs.tex0[ctx], gGs.texa);
                g_gs_where = GSW_STATE;
                e->slot = d->tex;
                e->useq = gGsUploadSeq;
                e->sseq = s_slot_seq;
            }
        }
#ifdef IW_PC_DEBUG
        {
            static int chk = -1;
            static unsigned n_, bad;
            if (chk < 0) chk = getenv("IW_GS_SIG_CHECK") != NULL;
            if (chk) {
                DState f;
                state_for(ctx, &f);
                n_++;
                if (memcmp(&f, d, sizeof f) && bad++ < 20)
                    rt_log("gs sig check: a state found by signature differs (prim %llx test %llx alpha %llx tex0 %llx tex %d/%d)",
                           (unsigned long long)gGs.prim, (unsigned long long)gGs.test[ctx], (unsigned long long)gGs.alpha[ctx],
                           (unsigned long long)gGs.tex0[ctx], d->tex, f.tex);
                if (n_ % 200000 == 0) rt_log("gs sig check: %u states, %u different", n_, bad);
            }
        }
#endif
        g_gs_state_hits++;
        g_gs_sig_hits++;
        return 1;
    }
    return 0;
}
static void dsig_put(int ctx, const DState *d) {
    extern uint64_t gGsRegSig;
    if (s_dsig_on <= 0)
        return;
    int cx = ctx & 1;
    DSig *e = &s_dsig[cx][s_dsig_next[cx]++ & 3];
    e->sig = gGsRegSig;
    e->d = *d;
    e->tgen = s_tgt_gen;
    e->mtbp = (uint32_t)g_movie_tbp;
    e->mw = movie_key_w();
    e->mh = movie_key_h();
    e->slot = d->tex >= 0 ? d->tex : -1;
    e->useq = gGsUploadSeq;
    e->sseq = s_slot_seq;
    e->valid = 1;
}

static DState s_cached[2];
static unsigned s_cached_serial[2], s_cached_list[2];
static float s_c_tw[2], s_c_th[2], s_c_zscale[2];
static int s_c_fst[2];

/* The state worked out last for a context is the one to draw with while the serial stands (gGsStateSerial: bumped by
   any change to what the state reads). In a fight it moved at nearly every block of the homogeneous fast path with
   nothing changed in the end: each batch's GIF tag writes PRIM, and something between batches writes it back (host:
   6.6M of PRIM's changes against 3.8M looks; at 78% of the looks no register differed from the last look's). So
   the state also stands when the registers' signature (gs_core.c gGsRegSig, as dsig_find uses it) and everything
   else a state depends on - the uploads, the texture slots, the render targets, the movie's picture - are as they
   were when it was worked out: no signature search, no target note, no page marks. (r167's fights: the GS thread's
   "draw states" 17-18% of it, the thread 81-90% busy, the draw thread waiting for it 12-15% of its time.)
   IW_GS_KEEP=0, IW_GS_SIG=0 or IW_AB=gssig: not (the last two as the signature search); IW_GS_SIG_CHECK=1 (PC): each such state worked out as
   well and compared. */
static uint64_t s_cached_sig[2];
static uint32_t s_cached_gen[2][6];
volatile uint32_t g_gs_state_kept;   /* (the gs line: states kept by the signature) */
static void cached_mark(int cx) {
    extern uint64_t gGsRegSig;
    s_cached_sig[cx] = gGsRegSig;
    s_cached_gen[cx][0] = gGsUploadSeq;
    s_cached_gen[cx][1] = s_slot_seq;
    s_cached_gen[cx][2] = s_tgt_gen;
    s_cached_gen[cx][3] = (uint32_t)g_movie_tbp;
    s_cached_gen[cx][4] = movie_key_w();
    s_cached_gen[cx][5] = movie_key_h();
}
static int cached_still(int cx) {
    extern uint64_t gGsRegSig;
    extern volatile uint32_t g_ab_mask2;
    static int keep_on = -1;
    if (keep_on < 0) keep_on = !(getenv("IW_GS_KEEP") && atoi(getenv("IW_GS_KEEP")) == 0);
    if (!keep_on || s_dsig_on <= 0 || (g_ab_mask2 & 65536u) || gGsRegSig != s_cached_sig[cx] || s_cached_gen[cx][0] != gGsUploadSeq ||
        s_cached_gen[cx][1] != s_slot_seq || s_cached_gen[cx][2] != s_tgt_gen || s_cached_gen[cx][3] != (uint32_t)g_movie_tbp ||
        s_cached_gen[cx][4] != movie_key_w() || s_cached_gen[cx][5] != movie_key_h())
        return 0;
#ifdef IW_PC_DEBUG
    {
        static int chk = -1;
        static unsigned n_, bad;
        if (chk < 0) chk = getenv("IW_GS_SIG_CHECK") != NULL;
        if (chk) {
            DState f;
            state_for(cx, &f);
            n_++;
            if (memcmp(&f, &s_cached[cx], sizeof f) && bad++ < 20)
                rt_log("gs sig check: a state kept by signature differs (prim %llx test %llx alpha %llx tex0 %llx tex %d/%d)",
                       (unsigned long long)gGs.prim, (unsigned long long)gGs.test[cx], (unsigned long long)gGs.alpha[cx],
                       (unsigned long long)gGs.tex0[cx], s_cached[cx].tex, f.tex);
            if (n_ % 200000 == 0) rt_log("gs sig check: %u states kept, %u different", n_, bad);
        }
    }
#endif
    s_cached_serial[cx] = gGsStateSerial;
    g_gs_state_kept++;
    return 1;
}

/* the vertices made for the current indexed draw, by GS vertex id: a strip's next triangle shares two of them */
static uint32_t s_vc_id[8], s_vc_ix[8], s_vc_op = ~0u, s_vc_list = ~0u, s_vc_n, s_vc_next;

static int draw_begin(int type, int ctx, int want_indexed, DrawCtx *dc) {
    uint8_t where = g_gs_where;
    g_gs_where = GSW_STATE;
    s_mip_hint = want_indexed == 2;
    List *L = &s_lists[s_fill];
    DState d;
    int cx = ctx & 1;
    if (s_cached_list[cx] == s_frame && s_cached_serial[cx] &&
        (s_cached_serial[cx] == gGsStateSerial || cached_still(cx))) {
        d = s_cached[cx];
    } else {
        unsigned before = gGsStateSerial;
        int by_sig = dsig_find(ctx, &d);
        if (!by_sig)
            state_for_cached(ctx, &d);
        uint64_t tex0 = gGs.tex0[ctx];
        uint32_t zpsm = (uint32_t)((gGs.zbuf[ctx] >> 24) & 15);
        s_c_tw[cx] = (float)(1u << ((tex0 >> 26) & 15));
        s_c_th[cx] = (float)(1u << ((tex0 >> 30) & 15));
        s_c_fst[cx] = (int)((gGs.prim >> 8) & 1);
        s_c_zscale[cx] = zpsm == 0 ? 1.0f / 4294967296.0f : zpsm == 1 ? 1.0f / 16777216.0f : 1.0f / 65536.0f;
        {   /* the pages this draw's frame (and depth, if written) buffer covers: gs.c's reads back of them. Only when
               they differ from the last state's, a word of 32 pages at a time, the shared map written only for pages
               new to it (build 149 looked at every page of both buffers in each state worked out, in a map other
               cores' writes kept taking from this core's cache: the GS thread's states ~70 us each slower, r149a's
               fights 15 drawn a second instead of 20) */
            uint32_t rows = (uint32_t)d.sy1 + 1 > TGT_H ? TGT_H : (uint32_t)d.sy1 + 1;
            uint32_t fpsm = (uint32_t)((gGs.frame[ctx] >> 24) & 0x3F), zbp = (uint32_t)(gGs.zbuf[ctx] & 0x1FF);
            uint32_t zon = !d.zmsk && d.ztst != 1;
            uint32_t key = d.fbp | d.fbw << 9 | rows << 15 | (fpsm & 2) << 25 | (zpsm & 2) << 26 | zon << 28;
            static uint32_t last_key = ~0u, last_zbp = ~0u;
            if (key != last_key || (zon && zbp != last_zbp)) {
                last_key = key;
                last_zbp = zbp;
                uint32_t fh = (fpsm & 2) ? 64u : 32u, zh = (zpsm & 2) ? 64u : 32u;   /* (rows in a page: 16-bit formats 64) */
                uint32_t fw = d.fbw ? d.fbw : 1;
                gpu_pages_mark(d.fbp, fw * ((rows + fh - 1) / fh));
                if (zon)
                    gpu_pages_mark(zbp, fw * ((rows + zh - 1) / zh));
            }
        }
        int ti = target_note(d.fbp, d.fbw);
        if (ti >= 0) {
            uint32_t dh = (uint32_t)d.sy1 + 1 > TGT_H ? TGT_H : (uint32_t)d.sy1 + 1;
            if (dh > s_tgt[ti].drawn_h) {
                s_tgt[ti].drawn_h = dh;
                gGsStateSerial++;   /* textures below the old extent may now come from the target */
                s_tgt_gen++;
                g_tgen_why[2]++;
            }
        }
        if (ti < 0 || before != gGsStateSerial) {
            s_cached_serial[cx] = 0;
        } else {
            s_cached[cx] = d;
            s_cached_serial[cx] = gGsStateSerial;
            s_cached_list[cx] = s_frame;
            cached_mark(cx);
            if (!by_sig)
                dsig_put(ctx, &d);
        }
    }
    static int cur_cx = -1;
    static unsigned cur_serial;
    if (!(s_have_cur && cur_cx == cx && cur_serial == gGsStateSerial && s_cached_serial[cx] == gGsStateSerial) &&
        (!s_have_cur || memcmp(&d, &s_cur, sizeof d) != 0)) {
        GROW(L->st, L->nst, L->cap_st, DState);
        L->st[L->nst++] = d;
        s_cur = d;
        s_have_cur = 1;
    }
    cur_cx = cx;
    cur_serial = gGsStateSerial;
    GLenum prim = type == 0 ? GL_POINTS : type == 1 ? GL_LINES : GL_TRIANGLES;
    if (s_rsx <= 0.0f)
        res_init();
    /* gouraud triangles through indices; not textured ones of the general path drawn bigger: each triangle keeps its
       own box (want_indexed 2: the homogeneous fast path's, 3D, no box, always indexed: build 52 sent them all through
       the general path, a fight's vertices divided and drawn one triangle at a time) */
    uint8_t indexed = want_indexed && d.iip &&
                      (want_indexed == 2 || !(d.tex != -1 && (s_rsx != 1.0f || s_rsy != 1.0f)));
    Op *o = L->nop ? &L->op[L->nop - 1] : NULL;
    if (!o || o->kind != OP_DRAW || o->state != L->nst - 1 || o->prim != (uint8_t)(prim & 0xFF) || o->indexed != indexed || o->hv) {
        GROW(L->op, L->nop, L->cap_op, Op);
        o = &L->op[L->nop++];
        memset(o, 0, sizeof *o);
        o->kind = OP_DRAW;
        o->prim = (uint8_t)prim;
        o->state = L->nst - 1;
        o->first = L->nv;
        o->indexed = indexed;
        o->ifirst = L->nix;
    }
    uint32_t opi = (uint32_t)(o - L->op);
    if (indexed && (s_vc_op != opi || s_vc_list != s_frame)) {
        s_vc_op = opi;
        s_vc_list = s_frame;
        s_vc_n = s_vc_next = 0;
    }
    dc->o = o;
    dc->tw = s_c_tw[cx];
    dc->th = s_c_th[cx];
    dc->zscale = s_c_zscale[cx];
    dc->fst = s_c_fst[cx];
    dc->flat = !d.iip;
    dc->ti = d.tex;
    g_gs_where = where;
    return indexed;
}

/* the index of a GS vertex in the current indexed draw (made now if it is not there yet) */
static inline uint32_t vertex_index(List *L, DrawCtx *dc, const GsVertex *g) {
    for (uint32_t j = 0; j < s_vc_n; j++)
        if (s_vc_id[j] == g->id)
            return s_vc_ix[j];
    put(L, g, g, dc->tw, dc->th, dc->fst, dc->zscale, dc->ti, g->x, g->y);
    uint32_t idx = L->nv - 1;
    dc->o->count++;
    s_vc_id[s_vc_next] = g->id;
    s_vc_ix[s_vc_next] = idx;
    s_vc_next = (s_vc_next + 1) & 7;
    if (s_vc_n < 8) s_vc_n++;
    return idx;
}

/* the box of n vertices just put (their s t when q is 1 everywhere: the 2D draws) */
static void put_box(V *v, int n, const DrawCtx *dc) {
    if (s_rsx == 1.0f && s_rsy == 1.0f)
        return;
    {
        static int tg = -1;
        if (tg < 0)
            tg = getenv("IW_BOX_TGT") && atoi(getenv("IW_BOX_TGT")) != 0;   /* (off by default: build 177) */
        if (!tg && dc->ti <= -2 && dc->ti != TEX_MOVIE)
            return;
    }
    float s0 = v[0].s, s1 = v[0].s, t0 = v[0].t, t1 = v[0].t;
    float x0 = v[0].x, x1 = v[0].x, y0 = v[0].y, y1 = v[0].y;
    for (int k = 0; k < n; k++) {
        if (v[k].q != 1.0f)
            return;
        s0 = v[k].s < s0 ? v[k].s : s0; s1 = v[k].s > s1 ? v[k].s : s1;
        t0 = v[k].t < t0 ? v[k].t : t0; t1 = v[k].t > t1 ? v[k].t : t1;
        x0 = v[k].x < x0 ? v[k].x : x0; x1 = v[k].x > x1 ? v[k].x : x1;
        y0 = v[k].y < y0 ? v[k].y : y0; y1 = v[k].y > y1 ? v[k].y : y1;
    }
    /* (the coordinates at the outermost pixels' centres at the PS2's resolution, half a pixel in from the edges:
       what the GS samples there) */
    if (x1 - x0 >= 1.0f) {
        float d = 0.5f * (s1 - s0) / (x1 - x0);
        s0 += d; s1 -= d;
    }
    if (y1 - y0 >= 1.0f) {
        float d = 0.5f * (t1 - t0) / (y1 - y0);
        t0 += d; t1 -= d;
    }
    /* the centres of the texels inside the primitive's coordinates, the outermost ones: no texel whose centre is
       outside is ever read (the game's coordinates often reach a fraction of a texel past a picture's edge, into
       the next one packed beside it: at the PS2's resolution a faint line, drawn sharp a bright one). (A render
       target's texels are the scaled pixels.) */
    int tgt = dc->ti <= -2 && dc->ti != TEX_MOVIE;
    float tw = dc->tw * (tgt ? s_rsx : 1.0f), th = dc->th * (tgt ? s_rsy : 1.0f);
    /* An outermost texel is in when the GS's own sample there (bilinear, at those outermost pixel centres) takes a
       quarter of it or more (build 180; before, only a texel the sample sat on whole, IW_BOX_EDGE=1): the game's 2D
       pictures are mostly drawn from half a texel in (u 0.5 to w - 0.5), and the GS's outermost pixels read their
       edge texels by half, so a letter standing on a picture's edge showed on the PS2 and was cut here (the "c" of
       "configuration" in the Controller page's help: its left stroke in column 0, gone). A texel of the picture beside
       one the coordinates reach a little past (under a quarter) stays out. */
    static float edge = -1.0f;
    if (edge < 0.0f)
        edge = getenv("IW_BOX_EDGE") ? (float)atof(getenv("IW_BOX_EDGE")) : 0.25f;
    float p0 = s0 * tw - 0.5f, q0 = floorf(p0), f0 = p0 - q0, p1 = s1 * tw - 0.5f, q1 = floorf(p1), f1 = p1 - q1;
    float r0 = t0 * th - 0.5f, k0 = floorf(r0), g0 = r0 - k0, r1 = t1 * th - 0.5f, k1 = floorf(r1), g1 = r1 - k1;
    /* (only a texel of the picture itself: inside the one uploaded whole into the texture from its corner; where
       that is not known, or for a render target, the rule before. A texel past the picture's own edge is often
       whatever was in GS memory there: the fight's timer, 72 x 72 in a 128 x 128 texture drawn to u 72.5, had a
       dotted frame) */
    float pw = 0.0f, ph = 0.0f;
    if (dc->ti >= 0 && !tgt) {
        pw = s_slots[dc->ti].pw;
        ph = s_slots[dc->ti].ph;
    }
    float b[4] = {(f0 == 0.0f || (1.0f - f0 >= edge && q0 >= 0.0f && q0 < pw) ? q0 + 0.5f : q0 + 1.5f) / tw,
                  (g0 == 0.0f || (1.0f - g0 >= edge && k0 >= 0.0f && k0 < ph) ? k0 + 0.5f : k0 + 1.5f) / th,
                  (f1 > 0.0f && f1 >= edge && q1 + 1.0f >= 0.0f && q1 + 1.0f < pw ? q1 + 1.5f : q1 + 0.5f) / tw,
                  (g1 > 0.0f && g1 >= edge && k1 + 1.0f >= 0.0f && k1 + 1.0f < ph ? k1 + 1.5f : k1 + 0.5f) / th};
#ifdef IW_PC_DEBUG
    if (getenv("IW_BOX_EDGE_LOG") && g_task_steps >= (uint32_t)atoi(getenv("IW_BOX_EDGE_LOG"))) {   /* (the boxes the edge rule
                                                                                     widened, from that step: each once) */
        float ob[4] = {(ceilf(s0 * tw - 0.5f) + 0.5f) / tw, (ceilf(t0 * th - 0.5f) + 0.5f) / th,
                       (floorf(s1 * tw - 0.5f) + 0.5f) / tw, (floorf(t1 * th - 0.5f) + 0.5f) / th};
        if (ob[0] != b[0] || ob[1] != b[1] || ob[2] != b[2] || ob[3] != b[3]) {
            static uint64_t seen[4096];
            static unsigned nseen;
            uint64_t key = (gGs.tex0[0] & 0x3FFFFFFFFFull) ^ ((uint64_t)(uint32_t)(s0 * tw * 16) << 20) ^
                           ((uint64_t)(uint32_t)(t1 * th * 16) << 40) ^ (uint64_t)(uint32_t)((x1 - x0) * 16) * 0x9E3779B97F4A7C15ull;
            unsigned h = (unsigned)(key * 0x9E3779B97F4A7C15ull >> 52), k = 0;
            while (k < 4096 && seen[(h + k) & 4095] && seen[(h + k) & 4095] != key) k++;
            if (k < 4096 && !seen[(h + k) & 4095] && nseen < 2000) {
                seen[(h + k) & 4095] = key;
                nseen++;
                rt_log("box edge: ti %d %gx%g xy %.1f,%.1f-%.1f,%.1f st(texels) %.2f,%.2f-%.2f,%.2f sides %c%c%c%c step %u", dc->ti,
                       dc->tw, dc->th, x0, y0, x1, y1, s0 * tw, t0 * th, s1 * tw, t1 * th, ob[0] != b[0] ? 'L' : '-',
                       ob[1] != b[1] ? 'T' : '-', ob[2] != b[2] ? 'R' : '-', ob[3] != b[3] ? 'B' : '-', g_task_steps);
            }
        }
    }
#endif
    if (b[0] > b[2]) b[0] = b[2] = (s0 + s1) * 0.5f;
    if (b[1] > b[3]) b[1] = b[3] = (t0 + t1) * 0.5f;
    for (int k = 0; k < n; k++) {
        memcpy(v[k].box, b, sizeof b);
        v[k].pad[0] = 255;
    }
}

/* A sprite's box (put_box) as its own coordinates instead (IW_BOX_BAKE=0: not): s and t go along x and y in a straight
   line, so the coordinates are moved to give, at the outermost pixel centres drawn, what the box would have clamped
   them to there (the rest in a straight line between: a sprite of N texels across is squeezed by under half a texel
   over its width, the same picture to the eye). Its fragment program then reads the texture with the coordinates
   as they come from the vertices (a read the GPU starts before the program runs, not one the program asks for after
   working the coordinates out: the start screen's layers, sprites covering the screen many times over, were most of
   the GPU's time in those instructions). Sprites under 16 pixels across (a letter of a font, stage select's
   twinkling stars) keep the box: the line out to the edges reaches past it there by half a screen pixel's worth of
   texels, and a pixel row more at an edge than worked out here (the Vita drew one: the stars' 64x64 picture, the star
   in its top left 24x24 and solid pictures right of and below it, minified 2:1, a bright line under or beside a star
   now and then) reads the picture beside. For the same reason a minified sprite's edges are kept inside the box. */
static int s_box_bake = -1;
static void sprite_bake_box(V *q, const DrawCtx *dc) {
    if (s_box_bake < 0)
        s_box_bake = !(getenv("IW_BOX_BAKE") && atoi(getenv("IW_BOX_BAKE")) == 0);
    extern volatile uint32_t g_ab_mask;
    if (!s_box_bake || !q[0].pad[0] || (s_box_bake == 2 && (s_frame & 1)) || (g_ab_mask & 8))   /* (2: every other list) */
        return;
    float x0 = q[0].x, x1 = q[2].x, y0 = q[0].y, y1 = q[2].y;
    if (fabsf(x1 - x0) < 16.0f || fabsf(y1 - y0) < 16.0f)
        return;
    {   /* A magnified sprite keeps the box (the fragment program clamps where it reads): its line squeezed to the box
           moves the picture's texels toward the middle by up to half a texel at each edge, and magnified that is a
           screen pixel or two: the game's text and pictures drawn in pieces side by side (a menu label in two halves,
           a portrait) met a pixel or two out of line, cut at the seam (176p, the Options' "Screen Display Mode";
           the BT3 Vita port never moves the coordinates but the far edge's). Clamped where read, only the outermost
           pixels change. IW_BOX_BAKE_MAG=1: baked as before. */
        static int mag = -1;
        if (mag < 0)
            mag = getenv("IW_BOX_BAKE_MAG") && atoi(getenv("IW_BOX_BAKE_MAG"));
        int tgt = dc->ti <= -2 && dc->ti != TEX_MOVIE;
        float tw = dc->tw * (tgt ? s_rsx : 1.0f), th = dc->th * (tgt ? s_rsy : 1.0f);
        float tpx = fabsf((q[2].s - q[0].s) * tw / ((x1 - x0) * s_rsx)), tpy = fabsf((q[2].t - q[0].t) * th / ((y1 - y0) * s_rsy));
        if (!mag && (tpx < 0.99f || tpy < 0.99f))
            return;
    }
    const float *b = q[0].box;
    /* at the outermost pixel centres drawn (half a pixel of the screen in from the edges, in GS pixels) */
    float hx = 0.5f / s_rsx * (x1 > x0 ? 1.0f : -1.0f), hy = 0.5f / s_rsy * (y1 > y0 ? 1.0f : -1.0f);
    float s0 = q[0].s, s1 = q[2].s, t0 = q[0].t, t1 = q[2].t;
    float ks = (s1 - s0) / (x1 - x0), kt = (t1 - t0) / (y1 - y0);
    float sa = s0 + ks * hx, sb = s1 - ks * hx, ta = t0 + kt * hy, tb = t1 - kt * hy;
    sa = sa < b[0] ? b[0] : sa > b[2] ? b[2] : sa;
    sb = sb < b[0] ? b[0] : sb > b[2] ? b[2] : sb;
    ta = ta < b[1] ? b[1] : ta > b[3] ? b[3] : ta;
    tb = tb < b[1] ? b[1] : tb > b[3] ? b[3] : tb;
    /* the line through those, out to the edges */
    float wx = (x1 - x0) - 2.0f * hx, wy = (y1 - y0) - 2.0f * hy;
    float ns0 = sa - (sb - sa) / wx * hx, ns1 = sb + (sb - sa) / wx * hx;
    float nt0 = ta - (tb - ta) / wy * hy, nt1 = tb + (tb - ta) / wy * hy;
    {   /* the edges themselves inside the box, magnified or minified (build 169: before, only minified): the Vita
           covers a pixel whose centre lies a fraction past where the outermost centre was worked out (a sprite's
           edge at 129 GS pixels is 241.875 screen pixels: pixel 241's centre, 241.5, is drawn, 0.125 past the
           241.375 assumed), and that pixel read past the box. Character and stage select's cloud band at the
           screen's bottom (five 485-pixel sprites of one picture, region-clamped, scrolling across) then had faint
           lines at its sprites' edges that moved with it: the bottom flickered. With the edges inside the box the
           line between them is at most a texel shorter over the whole sprite: the same picture to the eye. */
        ns0 = ns0 < b[0] ? b[0] : ns0 > b[2] ? b[2] : ns0;
        ns1 = ns1 < b[0] ? b[0] : ns1 > b[2] ? b[2] : ns1;
        nt0 = nt0 < b[1] ? b[1] : nt0 > b[3] ? b[3] : nt0;
        nt1 = nt1 < b[1] ? b[1] : nt1 > b[3] ? b[3] : nt1;
    }
    for (int j = 0; j < 6; j++) {
        q[j].s = q[j].x == x0 ? ns0 : ns1;
        q[j].t = q[j].y == y0 ? nt0 : nt1;
        q[j].pad[0] = 0;
    }
}

/* The Options' Vita picture (upload_replace.c) is uploaded as the Controller page has it; on the main menu's grid it
   is drawn moved by (-1.24, +25.2) texels (its picture up and to the right: on the grid's middle). The game slides the
   picture between the page's place (x 191) and the grid's (x 267) over ten steps as either opens, in a straight line;
   the move goes with that slide, in proportion (one diagonal glide, on the way in and out alike). Before build 178 two
   pictures, the grid's uploaded when the menu came back: it jumped into place; 178 eased it over 18 pictures once the
   menu was back, after Pan's speech bubble. Only while the Options' main task is on its grid or the Controller page
   (pad_in_options: once a picture). x0: the sprite's left edge as drawn (GS pixels). The move's share 0..1. */
#define PAD_X_PAGE 191.0f
#define PAD_X_GRID 267.0f
extern int pad_in_options(void);
static float pad_shift(float x0) {
    static uint32_t frame = ~0u;
    static int in;
    if (frame != s_frame) {
        in = pad_in_options();
        frame = s_frame;
    }
    if (!in)
        return 0.0f;
    float t = (x0 - PAD_X_PAGE) / (PAD_X_GRID - PAD_X_PAGE);
    return t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
}

/* The fights' quick-time prompt (the user, 189p: "make the square button prompt and yellow clash shape smaller, as
   Tenkaichi 3 shows its prompts"): the Square button (tex_patch.c, in the stick's cells of the HUD picture) and the
   yellow star behind it, both sprites from that picture (Slot.patched), drawn smaller about their own centres (the
   button sits on the star's centre, so they stay one shape). IW_PROMPT_SCALE (default 0.65; 1: as the game draws
   them). Only those parts of the picture: the cells (rows 0-95) and the star below them (PROMPT_STAR). */
#define PROMPT_STAR_X0 0.0f
#define PROMPT_STAR_X1 128.0f
#define PROMPT_STAR_Y0 96.0f
#define PROMPT_STAR_Y1 176.0f
static float s_prompt_scale = -1.0f;
volatile uint32_t g_prompt_shrunk;
static void prompt_shrink(V *q, float tw, float th) {
    if (s_prompt_scale < 0.0f) {
        const char *e = getenv("IW_PROMPT_SCALE");
        s_prompt_scale = e ? (float)atof(e) : 0.65f;
        if (s_prompt_scale <= 0.0f || s_prompt_scale > 2.0f) s_prompt_scale = 1.0f;
        rt_log("GPU: the fights' Square prompt and its star drawn at %.2f of their size (IW_PROMPT_SCALE)", s_prompt_scale);
    }
    if (s_prompt_scale == 1.0f)
        return;
    const float uc = 0.5f * (q[0].s + q[2].s) * tw, vc = 0.5f * (q[0].t + q[2].t) * th;   /* (the texels' middle) */
    const int cell = vc < 96.0f && uc < 240.0f;
    const int star = uc >= PROMPT_STAR_X0 && uc < PROMPT_STAR_X1 && vc >= PROMPT_STAR_Y0 && vc < PROMPT_STAR_Y1;
    if (!cell && !star)
        return;
    const float cx = 0.5f * (q[0].x + q[2].x), cy = 0.5f * (q[0].y + q[2].y), k = s_prompt_scale;
    for (int j = 0; j < 6; j++) {
        q[j].x = cx + (q[j].x - cx) * k;
        q[j].y = cy + (q[j].y - cy) * k;
    }
    g_prompt_shrunk++;
}

/* The game's motion blur: the picture shown last (the display buffer, 000, at TBP 0) laid over the new one with alpha,
   a sprite over the whole frame into the draw buffer (070), blended ((Cs - Cd) * As + Cd), its alpha as strong as
   it wants the trail (the story's fields: from 0x80, the last picture whole, fading out over ten seconds as a mission
   starts; when dashing). Tuned for 60 pictures a second, where the last one is one step old; on the Vita the last
   one shown is the decimation's two to four steps old, and the blend smeared everything into it: "muddy", "like
   underwater" (the user, 180p, Dragon Mission's third-person fields). Left out, as the intros' feedback since 174
   (IW_FB_BLUR=1: drawn as the game asks). */
static int fb_blur_draw(int ctx, const GsVertex *gv) {
    static int keep = -1;
    if (keep < 0) {
        keep = getenv("IW_FB_BLUR") && atoi(getenv("IW_FB_BLUR")) != 0;
        rt_log("GPU: the game's motion blur (the last picture laid over the next) %s", keep ? "drawn (IW_FB_BLUR=1)" : "left out (IW_FB_BLUR=1: drawn)");
    }
    if (keep)
        return 0;
    uint64_t tex0 = gGs.tex0[ctx], frame = gGs.frame[ctx], prim = gGs.prim;
    if ((tex0 & 0x3FFF) != 0 || (frame & 0x1FF) != 0x70 || !((prim >> 6) & 1) || !((prim >> 4) & 1) ||
        Gs_PsmBits((uint32_t)(tex0 >> 20) & 0x3F) < 24)
        return 0;
    float x0 = gv[0].x < gv[1].x ? gv[0].x : gv[1].x, x1 = gv[0].x < gv[1].x ? gv[1].x : gv[0].x;
    float y0 = gv[0].y < gv[1].y ? gv[0].y : gv[1].y, y1 = gv[0].y < gv[1].y ? gv[1].y : gv[0].y;
    if (x0 > 8.0f || y0 > 8.0f || x1 < 500.0f || y1 < 400.0f || gv[1].a >= 0x80)   /* (the whole frame, translucent) */
        return 0;
    static unsigned n;
    if (!n++)
        rt_log("GPU: the game's motion blur left out (alpha %02x, from 000 into %03x)", gv[1].a, (unsigned)(frame & 0x1FF));
    return 1;
}

/* A picture drawn whole, by its texels' centres (u 0.5 to w - 0.5, v 0.5 to h - 0.5, the game's way with its 2D
   pictures), is drawn out to its edges here: the quad half a texel bigger all round, the box its outermost texels.
   The GS draws such a sprite with half of each outermost texel outside it; at its resolution, blurred, nothing shows,
   but drawn sharp at three or four times as many pixels a letter standing on the picture's edge was cut straight
   down the middle of its stroke (the "c" of "configuration" in the Controller page's help: column 0, after build
   180's box still flat on its left, the user: "still cut off"). Only a picture uploaded whole into the texture's
   corner (Slot pw / ph), the whole of it drawn: pieces of a picture (a label drawn in two halves) are left as they
   are. IW_SPRITE_WHOLE=0: not. */
/* A sprite's two triangles cut to its target and scissor on the CPU (build 195g): the GS draws a sprite's pixels and
   no further; the GL's two triangles reached past the target's edges (the clouds at the bottom of character and stage
   select: five 485-pixel sprites of one picture scrolling across, from x -438 to 946 on a 512-pixel target, one of
   them 4 rows below it), and the GPU cut them there itself. The five are at one depth, GEQUAL and written: each one
   drawn over another must pass where the other wrote that same depth. On the Vita at some of their positions a sprite
   did not (r194t, r194xe: one sprite's span missing from single pictures at the same states in run after run, not
   the PC, not Vita3K; nothing in the list's drawing different, r194xd's notes), the picture there darker: the
   flicker. Cut here, along x and y at the box of the target and the scissor (a GS pixel past the scissor, which the
   GL scissor then trims as before), the coordinates and colours moved in proportion: no vertex beyond the target,
   the same pixels drawn. IW_SPRITE_CLIP=0: not. */
volatile uint32_t g_sprite_clips;
static void sprite_clip(V *q, const DState *d) {
    static int on = -1;
    if (on < 0)
        on = !(getenv("IW_SPRITE_CLIP") && atoi(getenv("IW_SPRITE_CLIP")) == 0);
    if (!on)
        return;
    float bx0 = d->sx0 > 0 ? (float)d->sx0 - 1.0f : 0.0f, by0 = d->sy0 > 0 ? (float)d->sy0 - 1.0f : 0.0f;
    float bx1 = (float)d->sx1 + 2.0f, by1 = (float)d->sy1 + 2.0f;
    float tw = (float)target_width(d->fbw), th = (float)TGT_H;
    if (bx1 > tw) bx1 = tw;
    if (by1 > th) by1 = th;
    if (bx1 <= bx0 || by1 <= by0)
        return;
    float x0 = q[0].x, x1 = q[2].x, y0 = q[0].y, y1 = q[2].y;
    int cut = 0;
    if (x1 != x0) {
        float lo = x0 < x1 ? x0 : x1, hi = x0 < x1 ? x1 : x0;
        if (lo < bx0 || hi > bx1) {
            float nlo = lo < bx0 ? bx0 : lo, nhi = hi > bx1 ? bx1 : hi;
            if (nhi <= nlo)
                return;   /* (nothing of it inside: left for the scissor) */
            float nx0 = x0 < x1 ? nlo : nhi, nx1 = x0 < x1 ? nhi : nlo;
            float k = 1.0f / (x1 - x0), a0 = (nx0 - x0) * k, a1 = (nx1 - x0) * k;
            float s0 = q[0].s, s1 = q[2].s, qq0 = q[0].q, qq1 = q[2].q;
            float ns0 = s0 + (s1 - s0) * a0, ns1 = s0 + (s1 - s0) * a1, nq0 = qq0 + (qq1 - qq0) * a0, nq1 = qq0 + (qq1 - qq0) * a1;
            for (int j = 0; j < 6; j++) {
                int at0 = q[j].x == x0;
                q[j].x = at0 ? nx0 : nx1;
                q[j].s = at0 ? ns0 : ns1;
                q[j].q = at0 ? nq0 : nq1;
            }
            cut = 1;
        }
    }
    if (y1 != y0) {
        float lo = y0 < y1 ? y0 : y1, hi = y0 < y1 ? y1 : y0;
        if (lo < by0 || hi > by1) {
            float nlo = lo < by0 ? by0 : lo, nhi = hi > by1 ? by1 : hi;
            if (nhi <= nlo)
                return;
            float ny0 = y0 < y1 ? nlo : nhi, ny1 = y0 < y1 ? nhi : nlo;
            float k = 1.0f / (y1 - y0), a0 = (ny0 - y0) * k, a1 = (ny1 - y0) * k;
            float t0 = q[0].t, t1 = q[2].t;
            float nt0 = t0 + (t1 - t0) * a0, nt1 = t0 + (t1 - t0) * a1;
            for (int j = 0; j < 6; j++) {
                int at0 = q[j].y == y0;
                q[j].y = at0 ? ny0 : ny1;
                q[j].t = at0 ? nt0 : nt1;
            }
            cut = 1;
        }
    }
    g_sprite_clips += (uint32_t)cut;
}
static void sprite_whole(V *q, const DrawCtx *dc, const GsVertex *a, const GsVertex *b, int fst) {
    static int on = -1;
    if (on < 0)
        on = !(getenv("IW_SPRITE_WHOLE") && atoi(getenv("IW_SPRITE_WHOLE")) == 0);
    if (!on || dc->ti < 0 || s_rsx == 1.0f)
        return;
    const Slot *sl = &s_slots[dc->ti];
    if (!sl->pw || !sl->ph)
        return;
    float tw = dc->tw, th = dc->th;
    float ua = fst ? a->u / 16.0f : a->s * tw, ub = fst ? b->u / 16.0f : b->s * tw;
    float va = fst ? a->v / 16.0f : a->t * th, vb = fst ? b->v / 16.0f : b->t * th;
    if (!fst && ((a->q != 0.0f && a->q != 1.0f) || (b->q != 0.0f && b->q != 1.0f)))
        return;
    float u0 = ua < ub ? ua : ub, u1 = ua < ub ? ub : ua, v0 = va < vb ? va : vb, v1 = va < vb ? vb : va;
    float x0 = q[0].x, x1 = q[2].x, y0 = q[0].y, y1 = q[2].y, s0 = q[0].s, s1 = q[2].s, t0 = q[0].t, t1 = q[2].t;
    if (x1 == x0 || y1 == y0 || s1 == s0 || t1 == t0)
        return;
    if (sl->relief && fabsf(u0) < 0.01f && fabsf(v0) < 0.01f && fabsf(u1 - (float)sl->pw) < 0.01f &&
        fabsf(v1 - (float)sl->ph) < 0.01f) {
        /* (build 194) a text_relief picture drawn by its texels' edges (u 0 to w: the main menu's help bubble,
           184 texels into 157 pixels): the picture is a texel right in its texture, so the quad as the game has it
           showed the soft left column and lost the last one (the "s" of "settings" cut flat): the texture read a
           texel on, the quad a texel wider each side for the two added columns */
        float one = (s1 > s0 ? 1.0f : -1.0f) / tw, kx = (x1 - x0) / (s1 - s0), sh = 1.0f / tw;
        float b4[4] = {0.5f / tw, 0.5f / th, ((float)sl->pw + 1.5f) / tw, ((float)sl->ph - 0.5f) / th};
        for (int j = 0; j < 6; j++) {
            int ax = q[j].x == x0;
            q[j].x = ax ? x0 - one * kx : x1 + one * kx;
            q[j].s = (ax ? s0 - one : s1 + one) + sh;
            memcpy(q[j].box, b4, sizeof b4);
            q[j].pad[0] = 255;
        }
        return;
    }
    if (fabsf(u0 - 0.5f) > 0.01f || fabsf(v0 - 0.5f) > 0.01f || fabsf(u1 - ((float)sl->pw - 0.5f)) > 0.01f ||
        fabsf(v1 - ((float)sl->ph - 0.5f)) > 0.01f)
        return;
    float hs = (s1 > s0 ? 0.5f : -0.5f) / tw, ht = (t1 > t0 ? 0.5f : -0.5f) / th;   /* (half a texel, outward) */
    float kx = (x1 - x0) / (s1 - s0), ky = (y1 - y0) / (t1 - t0);
    float rx = sl->relief ? 3.0f : 1.0f;   /* (text_relief: the picture a texel right, a soft column either side) */
    float ds = sl->relief ? 1.0f / tw : 0.0f;
    float nx0 = x0 - hs * rx * kx, nx1 = x1 + hs * rx * kx, ny0 = y0 - ht * ky, ny1 = y1 + ht * ky;
    float b4[4] = {0.5f / tw, 0.5f / th, ((float)sl->pw - 0.5f) / tw + 2.0f * ds, ((float)sl->ph - 0.5f) / th};
    for (int j = 0; j < 6; j++) {
        int ax = q[j].x == x0, ay = q[j].y == y0;
        q[j].x = ax ? nx0 : nx1;
        q[j].s = (ax ? s0 - hs * rx : s1 + hs * rx) + ds;
        q[j].y = ay ? ny0 : ny1;
        q[j].t = ay ? t0 - ht : t1 + ht;
        memcpy(q[j].box, b4, sizeof b4);
        q[j].pad[0] = 255;
    }
}

extern int gsSkipFrame;   /* (gs.c's picture skip: this picture's primitives not drawn) */
void GsGpu_Draw(int type, int ctx, const GsVertex *gv) {
    if (gsSkipFrame)
        return;
    if (!s_ready)
        return;
    if (type == 6 && fb_blur_draw(ctx, gv))
        return;
    List *L = &s_lists[s_fill];
    DrawCtx dc;
    int indexed = draw_begin(type, ctx, type == 3, &dc);
    Op *o = dc.o;
    float tw = dc.tw, th = dc.th, zscale = dc.zscale;
    int fst = dc.fst, ti = dc.ti, flat = dc.flat;
    switch (type) {
    case 0:
        put(L, &gv[0], &gv[0], tw, th, fst, zscale, ti, gv[0].x, gv[0].y);
        o->count += 1;
        break;
    case 1:
        put(L, &gv[0], flat ? &gv[1] : &gv[0], tw, th, fst, zscale, ti, gv[0].x, gv[0].y);
        put(L, &gv[1], &gv[1], tw, th, fst, zscale, ti, gv[1].x, gv[1].y);
        o->count += 2;
        break;
    case 3:
        if (indexed) {
            GROW(L->ix, L->nix + 2, L->cap_ix, uint32_t);
            uint32_t i0 = vertex_index(L, &dc, &gv[0]), i1 = vertex_index(L, &dc, &gv[1]), i2 = vertex_index(L, &dc, &gv[2]);
            L->ix[L->nix++] = i0;
            L->ix[L->nix++] = i1;
            L->ix[L->nix++] = i2;
            o->icount += 3;
        } else {
            for (int k = 0; k < 3; k++)
                put(L, &gv[k], flat ? &gv[2] : &gv[k], tw, th, fst, zscale, ti, gv[k].x, gv[k].y);
            if (ti != -1)
                put_box(&L->v[L->nv - 3], 3, &dc);
            o->count += 3;
        }
        break;
    case 6: {
        /* a sprite: two corners; colour and depth of the second */
        GsVertex a = gv[0], b = gv[1];
#ifdef IW_PC_DEBUG
        {   /* IW_SPRITE_LOG=tbp (hex, PC): the sprites drawn from the texture there, as the game sends them */
            static int lt = -2;
            if (lt == -2) lt = getenv("IW_SPRITE_LOG") ? (int)strtoul(getenv("IW_SPRITE_LOG"), NULL, 16) : -1;
            static int rl = -1;   /* (IW_RELIEF_LOG=1: the sprites of text_relief's pictures) */
            if (rl < 0) rl = getenv("IW_RELIEF_LOG") != NULL;
            if ((lt >= 0 && (int)(gGs.tex0[ctx] & 0x3FFF) == lt) || (rl && ti >= 0 && s_slots[ti].relief)) {
                static unsigned nlog;
                if (tw >= 128.0f && nlog++ < 200)
                    rt_log("sprite %x: xy %.2f,%.2f - %.2f,%.2f fst %d uv %.2f,%.2f - %.2f,%.2f st %.4f,%.4f - %.4f,%.4f tex %gx%g ti %d rgba %02x%02x%02x%02x alpha %llx frame %llx step %u",
                           lt, a.x, a.y, b.x, b.y, fst, a.u / 16.0f, a.v / 16.0f, b.u / 16.0f, b.v / 16.0f, a.s, a.t, b.s, b.t, tw, th, ti,
                           b.r, b.g, b.b, b.a, (unsigned long long)gGs.alpha[ctx], (unsigned long long)gGs.frame[ctx], g_task_steps);
            }
        }
#endif
        GsVertex c1 = a, c2 = b;   /* (x of a, y of b) and (x of b, y of a) */
        c1.y = b.y; c1.v = b.v; c1.t = b.t;
        c2.y = a.y; c2.v = a.v; c2.t = a.t;
        a.z = b.z; c1.z = b.z; c2.z = b.z;
        a.f = b.f; c1.f = b.f; c2.f = b.f;
        put(L, &a, &gv[1], tw, th, fst, zscale, ti, a.x, a.y);
        put(L, &c2, &gv[1], tw, th, fst, zscale, ti, b.x, a.y);
        put(L, &b, &gv[1], tw, th, fst, zscale, ti, b.x, b.y);
        put(L, &a, &gv[1], tw, th, fst, zscale, ti, a.x, a.y);
        put(L, &b, &gv[1], tw, th, fst, zscale, ti, b.x, b.y);
        put(L, &c1, &gv[1], tw, th, fst, zscale, ti, a.x, b.y);
        /* the texture coordinates of the other two corners: u of one, v of the other */
        V *q = &L->v[L->nv - 6];
        q[0].pad[1] = 6;   /* (made from a sprite: IW_GPU_AREA's log) */
        q[1].s = q[2].s;
        q[1].t = q[0].t;
        q[5].s = q[0].s;
        q[5].t = q[2].t;
        if (s_rsx <= 0.0f)
            res_init();
        if (s_rsx != 1.0f || s_rsy != 1.0f) {
            /* drawn bigger than the GS draws it: the edges on whole GS pixels, the pixels it covers at the PS2's
               resolution (sprites side by side, a picture in tiles, meet without a gap or an overlap between them at
               any scale), the texture coordinates moved with them */
            float x0 = q[0].x, x1 = q[2].x, y0 = q[0].y, y1 = q[2].y;
            if (x1 != x0) {
                float nx0 = ceilf(x0 - 0.5f), nx1 = ceilf(x1 - 0.5f);
                float s0 = q[0].s, s1 = q[2].s, k = (s1 - s0) / (x1 - x0);
                float ns0 = s0 + k * (nx0 - x0), ns1 = s0 + k * (nx1 - x0);
                for (int j = 0; j < 6; j++) {
                    int at0 = q[j].x == x0;
                    q[j].x = at0 ? nx0 : nx1;
                    q[j].s = at0 ? ns0 : ns1;
                }
            }
            if (y1 != y0) {
                float ny0 = ceilf(y0 - 0.5f), ny1 = ceilf(y1 - 0.5f);
                float t0 = q[0].t, t1 = q[2].t, k = (t1 - t0) / (y1 - y0);
                float nt0 = t0 + k * (ny0 - y0), nt1 = t0 + k * (ny1 - y0);
                for (int j = 0; j < 6; j++) {
                    int at0 = q[j].y == y0;
                    q[j].y = at0 ? ny0 : ny1;
                    q[j].t = at0 ? nt0 : nt1;
                }
            }
        }
        if (ti >= 0 && s_slots[ti].patched)
            prompt_shrink(q, tw, th);
        if (ti != -1) {
            put_box(q, 6, &dc);   /* (its edge texels sampled at their centres: no line of the next one along an edge) */
            if (ti >= 0 && s_slots[ti].vita) {   /* (moved inside its box: past its edges, the edges' empty texels) */
                float e = pad_shift(q[0].x);
#ifdef IW_PC_DEBUG
                if (getenv("IW_PAD_LOG")) {   /* (where the game draws it, as that changes) */
                    static float lx, ly, lw;
                    float w = q[2].x - q[0].x;
                    if (q[0].x != lx || q[0].y != ly || w != lw) {
                        rt_log("padpic: step %u: drawn at %.1f, %.1f, %.1f wide (moved %.2f)", g_task_steps, q[0].x, q[0].y, w, e);
                        lx = q[0].x; ly = q[0].y; lw = w;
                    }
                }
#endif
                if (e > 0.0f) {
                    float ds = -1.2422f * e / tw, dt = 25.2066f * e / th;
                    for (int j = 0; j < 6; j++) {
                        q[j].s += ds;
                        q[j].t += dt;
                    }
                    if (!q[0].pad[0]) {   /* (no box: put_box's whole picture instead) */
                        float b[4] = {0.5f / tw, 0.5f / th, 231.5f / tw, 159.5f / th};
                        for (int j = 0; j < 6; j++) {
                            memcpy(q[j].box, b, sizeof b);
                            q[j].pad[0] = 255;
                        }
                    }
                }
            }
            sprite_whole(q, &dc, &gv[0], &gv[1], fst);
            sprite_bake_box(q, &dc);
        }
        sprite_clip(q, &L->st[o->state]);
        o->count += 6;
        break;
    }
    }
}

/* ---- The VU1 programs' packets, fast: a PACKED GIF tag of vertices (ST, RGBAQ, UV, XYZ2 / XYZF2 / XYZ3 / XYZF3,
   FOG, NOP) for gouraud triangles, lists, strips or fans. The same as the registers one at a time through
   gs_core.c's vertex() and GsGpu_Draw, without them: each vertex is made once, the triangles are indices. The GS's
   vertex queue is handed back as the general path keeps it. Returns 0 when the tag is not one of those. ---- */
/* ---- the homogeneous fast path's vertices (gs_core.c: a block in the GIF stream after its tag's PRIM was
   written): one indexed draw of them, the GS's state as for any draw; the GPU divides by w and clips ---- */
volatile uint32_t g_gs_hv_verts, g_gs_hv_blocks;
/* the four at a time layout (hv_block.h) turned into one record a vertex: whole groups transposed (NEON on the
   Vita), the slots before the first vertex and after the last left out */
static void hv_from_soa(HV *hv, const uint8_t *data, uint32_t n, uint32_t soff) {
    uint32_t v = 0;
    uint32_t w[9];
    /* the first group's vertices, up to a group boundary */
    for (; v < n && ((v + soff) & 3u); v++) {
        hv_vertex(data, HV_SOA | soff << 3, v, w);
        memcpy(&hv[v], w, 36);
    }
#if defined(__ARM_NEON)
    for (; v + 4 <= n; v += 4) {
        const float *g = (const float *)(data + 36u * (v + soff));
        __builtin_prefetch(g + 144);   /* (four groups ahead) */
        __builtin_prefetch(g + 152);
        __builtin_prefetch(g + 160);
        __builtin_prefetch(g + 168);
        __builtin_prefetch(g + 176);
        float32x4_t x = vld1q_f32(g), y = vld1q_f32(g + 4), z = vld1q_f32(g + 8), ww = vld1q_f32(g + 12);
        float32x4_t s = vld1q_f32(g + 16), t = vld1q_f32(g + 20), q = vld1q_f32(g + 24), c = vld1q_f32(g + 28);
        float32x4_t f = vld1q_f32(g + 32);
        /* 4x4 transposes: (x y z w) and (s t q c) of each vertex */
        float32x4x2_t p0 = vtrnq_f32(x, y), p1 = vtrnq_f32(z, ww);
        float32x4_t r0 = vcombine_f32(vget_low_f32(p0.val[0]), vget_low_f32(p1.val[0]));
        float32x4_t r1 = vcombine_f32(vget_low_f32(p0.val[1]), vget_low_f32(p1.val[1]));
        float32x4_t r2 = vcombine_f32(vget_high_f32(p0.val[0]), vget_high_f32(p1.val[0]));
        float32x4_t r3 = vcombine_f32(vget_high_f32(p0.val[1]), vget_high_f32(p1.val[1]));
        float32x4x2_t q0 = vtrnq_f32(s, t), q1 = vtrnq_f32(q, c);
        float32x4_t u0 = vcombine_f32(vget_low_f32(q0.val[0]), vget_low_f32(q1.val[0]));
        float32x4_t u1 = vcombine_f32(vget_low_f32(q0.val[1]), vget_low_f32(q1.val[1]));
        float32x4_t u2 = vcombine_f32(vget_high_f32(q0.val[0]), vget_high_f32(q1.val[0]));
        float32x4_t u3 = vcombine_f32(vget_high_f32(q0.val[1]), vget_high_f32(q1.val[1]));
        float *o = (float *)&hv[v];
        /* (the four records' 144 bytes as nine whole quadwords, stored one after another: the arena is uncached
           memory, where each store is a bus write; twelve, four of them single words, before) */
        float32x4_t f0 = vdupq_lane_f32(vget_low_f32(f), 0), f1 = vdupq_lane_f32(vget_low_f32(f), 1);
        float32x4_t f2 = vdupq_lane_f32(vget_high_f32(f), 0), f3 = vdupq_lane_f32(vget_high_f32(f), 1);
        float32x4_t o2 = vextq_f32(f0, r1, 3);
        float32x4_t o3 = vextq_f32(r1, u1, 3);
        float32x4_t o4 = vcombine_f32(vget_low_f32(vextq_f32(u1, f1, 3)), vget_low_f32(r2));
        float32x4_t o5 = vcombine_f32(vget_high_f32(r2), vget_low_f32(u2));
        float32x4_t o6 = vcombine_f32(vget_high_f32(u2), vget_low_f32(vextq_f32(f2, r3, 3)));
        float32x4_t o7 = vextq_f32(r3, u3, 1);
        float32x4_t o8 = vextq_f32(u3, f3, 1);
        vst1q_f32(o, r0); vst1q_f32(o + 4, u0); vst1q_f32(o + 8, o2); vst1q_f32(o + 12, o3); vst1q_f32(o + 16, o4);
        vst1q_f32(o + 20, o5); vst1q_f32(o + 24, o6); vst1q_f32(o + 28, o7); vst1q_f32(o + 32, o8);
    }
#else
    for (; v + 4 <= n; v += 4) {   /* (the PC: four at a time too, so that the function has the Vita's shape: PGO) */
        hv_vertex(data, HV_SOA | soff << 3, v, w); memcpy(&hv[v], w, 36);
        hv_vertex(data, HV_SOA | soff << 3, v + 1, w); memcpy(&hv[v + 1], w, 36);
        hv_vertex(data, HV_SOA | soff << 3, v + 2, w); memcpy(&hv[v + 2], w, 36);
        hv_vertex(data, HV_SOA | soff << 3, v + 3, w); memcpy(&hv[v + 3], w, 36);
    }
#endif
    for (; v < n; v++) {
        hv_vertex(data, HV_SOA | soff << 3, v, w);
        memcpy(&hv[v], w, 36);
    }
}

volatile uint32_t g_hv_merged;   /* (homogeneous blocks drawn with the one before: the render line) */
static int hv_merge_on(void) {
    static int on = -1;
    if (on < 0)
        on = !(getenv("IW_HV_MERGE") && atoi(getenv("IW_HV_MERGE")) == 0);
    extern volatile uint32_t g_ab_mask2;
    return on && !(g_ab_mask2 & (1u << 23));   /* (IW_AB=hvmerge) */
}

int GsGpu_HV(uint64_t tag_lo, uint64_t tag_hi, const uint8_t *data, uint32_t n, uint32_t flags) {
    uint32_t dbase = 0;
    if (flags & HV_ARENA) {   /* (the records handed out so far: the list's end, drawn or not) */
        uint32_t dend;
        memcpy(&dbase, data + 16, 4);
        memcpy(&dend, data + 20, 4);
        s_arena_seen = dend;
    }
    if (gsSkipFrame)
        return 1;   /* (taken, not drawn) */
    uint8_t cull = (uint8_t)(flags & HV_CULL), stu = (uint8_t)((flags & HV_STU) != 0);
    if (!s_ready || n == 0 || n > 256)   /* (gs_vu1.c's strips run together: up to its CO_MAXV) */
        return 0;
    uint32_t type = (uint32_t)(gGs.prim & 7);
    if (type < 3 || type > 5)
        return 0;
    uint32_t nreg = (uint32_t)(tag_lo >> 60) & 15, has_st = 0, zfac = 1;
    if (!nreg) nreg = 16;
    for (uint32_t r = 0; r < nreg; r++) {
        uint32_t id = (uint32_t)(tag_hi >> (4 * r)) & 15;
        if (id == 2) has_st = 1;
        if (id == 5) zfac = 16;   /* (XYZ2: z is the whole word, FTOI4's four fraction bits included) */
    }
    int ctx = (int)((gGs.prim >> 9) & 1);
    List *L = &s_lists[s_fill];
    DrawCtx dc;
    if (!draw_begin(3, ctx, 2, &dc))
        return 0;
    float xo = (float)(uint32_t)(gGs.xyoffset[ctx] & 0xFFFF) / 16.0f, yo = (float)(uint32_t)((gGs.xyoffset[ctx] >> 32) & 0xFFFF) / 16.0f;
    float zs = 2.0f * dc.zscale * (float)zfac;
    /* draw_begin made (or found) an op of the general vertices: one of the homogeneous ones instead */
    Op *o = dc.o;
    /* where the vertices go: the GPU arena (their records' index there), or the list */
    HV *hv;
    uint32_t base;
    uint8_t where = 1;
    if (s_arena && !direct_on() && !L->arena_off && s_arena_head + n + 96 - s_arena_list0 > ARENA_RECS / 2) {
        L->arena_off = 1;   /* (half the arena in one list: the rest in its own memory, lest it wait for itself) */
        g_arena_lists_off++;
    }
    if (flags & HV_ARENA) {   /* (there already) */
        base = dbase;
        hv = &s_arena[base];
        L->narena += n;
    } else if (s_arena && !direct_on() && !L->arena_off) {
        base = arena_reserve(n);
        hv = &s_arena[base];
        L->narena += n;
    } else {
        while (L->cap_hv < L->nhv + n) { L->cap_hv = L->cap_hv ? L->cap_hv * 2 : 4096; L->hv = realloc(L->hv, sizeof(HV) * L->cap_hv); }
        base = L->nhv;
        hv = &L->hv[base];
        L->nhv += n;
        where = s_arena ? 2 : 1;
    }
    /* (draw_begin starts a new op after a homogeneous one: when nothing differs from the block before - the same
       state, offsets, depth scale, culling, its vertices and indices following on - the block goes on with that op,
       one draw for the run. A fight's list had ~2900 draws, ~2700 of them following one like them in everything
       (IW_SPLIT_LOG): the render thread's GL calls and the GPU's per-draw work were mostly that. Not where the op's
       drawing depends on its triangles being alone: the alpha test's second pass (AFAIL) and the destination alpha
       test's passes. IW_HV_MERGE=0: not; IW_AB=hvmerge: not every other period.) */
    if (L->nop >= 2 && o == &L->op[L->nop - 1] && o->kind == OP_DRAW && !o->count && !o->icount && !o->hv && hv_merge_on()) {
        Op *p = o - 1;
        const DState *ps = &L->st[p->state];
        if (p->kind == OP_DRAW && p->hv == where && p->state == o->state && p->indexed && p->xo == xo && p->yo == yo &&
            p->zs == zs && p->cull == cull && p->stu == stu && p->first + p->count == base && p->ifirst + p->icount == L->nix &&
            !ps->date && !(ps->ate && ps->afail && ps->atst > 1)) {
            L->nop--;
            o = p;
            s_vc_op = ~0u;
            g_hv_merged++;
        }
    }
    if (o->hv != where || o->xo != xo || o->yo != yo || o->zs != zs || o->cull != cull || o->stu != stu || o->first + o->count != base) {
        if (o->count || o->icount || o->hv) {
            GROW(L->op, L->nop, L->cap_op, Op);
            o = &L->op[L->nop++];
            memset(o, 0, sizeof *o);
            o->kind = OP_DRAW;
            o->prim = (uint8_t)GL_TRIANGLES;
            o->state = L->nst - 1;
        }
        o->hv = where;
        o->indexed = 1;
        o->first = base;
        o->count = 0;
        o->ifirst = L->nix;
        o->icount = 0;
        o->xo = xo; o->yo = yo; o->zs = zs;
        o->cull = cull;
        o->stu = stu;
        s_vc_op = ~0u;
    }
    while (L->cap_ix < L->nix + 3 * n) { L->cap_ix = L->cap_ix ? L->cap_ix * 2 : 1024; L->ix = realloc(L->ix, sizeof(uint32_t) * L->cap_ix); }
    if (flags & HV_ARENA)
        ;
    else if (flags & HV_SOA)
        hv_from_soa(hv, data, n, (flags >> 3) & 3u);
    else
        memcpy(hv, data, sizeof(HV) * n);
    if (!has_st || dc.fst) {
        /* texture coordinates from the registers: UV (fst), or ST / Q as they are */
        float cs, ct, cq = 1.0f;
        if (dc.fst) {
            cs = (float)(uint32_t)(gGs.uv & 0x3FFF) / 16.0f / dc.tw;
            ct = (float)(uint32_t)((gGs.uv >> 16) & 0x3FFF) / 16.0f / dc.th;
        } else {
            uint32_t s32 = (uint32_t)gGs.st, t32 = (uint32_t)(gGs.st >> 32);
            memcpy(&cs, &s32, 4);
            memcpy(&ct, &t32, 4);
            cq = gGs.q != 0.0f ? gGs.q : 1.0f;
        }
        for (uint32_t k = 0; k < n; k++) { hv[k].s = cs; hv[k].t = ct; hv[k].q = cq; }
    }
    /* the triangles, as the GS kicks them: each by its last vertex, unless that vertex has the ADC bit (its fog
       word's bit 8: read from the block, not from the records, which may be in the GPU's uncached memory) */
    uint32_t *ix = &L->ix[L->nix], ni = 0;
    if (!(flags & (HV_ARENA | HV_SOA)) && type == 4) {
        /* (one vertex after another, a strip: the ADC bytes read where they lie, no pass to gather them first: the
           strips are most of the fast path's blocks, and that pass was 4% of the GS thread's instructions) */
        const uint8_t *ab = data + 36u * 2u + 33u;
        for (uint32_t k = 0; k + 3 <= n; k++, ab += 36)
            if (!*ab) {
                uint32_t sw = cull & k;
                ix[ni] = base + k + sw; ix[ni + 1] = base + k + 1 - sw; ix[ni + 2] = base + k + 2; ni += 3;
            }
        goto hv_indexed;
    }
    uint8_t adc[256];
    if (flags & HV_ARENA) {
        for (uint32_t k = 0; k < n; k++)
            adc[k] = (uint8_t)((data[k >> 3] >> (k & 7)) & 1);
    } else if (flags & HV_SOA) {
        uint32_t soff = (flags >> 3) & 3u;
        for (uint32_t k = 0; k < n; k++) {
            uint32_t slot = k + soff;
            adc[k] = data[144u * (slot >> 2) + 128u + 4u * (slot & 3u) + 1u];
        }
    } else {
        for (uint32_t k = 0; k < n; k++)
            adc[k] = data[36u * k + 33u];
    }
    if (type == 3) {
        for (uint32_t k = 0; k + 3 <= n; k += 3)
            if (!adc[k + 2]) { ix[ni] = base + k; ix[ni + 1] = base + k + 1; ix[ni + 2] = base + k + 2; ni += 3; }
    } else if (type == 4) {
        /* (culling: every other triangle of a strip turned round, so that all are wound as the first) */
        for (uint32_t k = 0; k + 3 <= n; k++)
            if (!adc[k + 2]) {
                uint32_t sw = cull & k;
                ix[ni] = base + k + sw; ix[ni + 1] = base + k + 1 - sw; ix[ni + 2] = base + k + 2; ni += 3;
            }
    } else {
        for (uint32_t k = 1; k + 2 <= n; k++)
            if (!adc[k + 1]) { ix[ni] = base; ix[ni + 1] = base + k; ix[ni + 2] = base + k + 1; ni += 3; }
    }
hv_indexed:
    L->nix += ni;
    o->count += n;
    o->icount += ni;
    g_gs_hv_verts += n;
    g_gs_hv_blocks++;
    return 1;
}

/* ---- The native strips sent in full this picture (hv_block.h: numbered from 0 at each picture, by the draw thread and
   here alike), where their vertices are: 3 the arena, 4 the list's raw, 5 the fallback's (gs_core.c's nv_block,
   s_nvfb), 0 not kept (a skipped picture's) ---- */
typedef struct NvSeg { uint32_t base, n; uint8_t where, q1; } NvSeg;
static NvSeg s_nvseg[NV_IDS];
static uint32_t s_nvseg_n;
static uint8_t *s_nvfb;
static uint32_t s_nvfb_n, s_nvfb_cap;   /* (vertices) */
void nv_gs_frame(void) { s_nvseg_n = 0; s_nvfb_n = 0; }   /* (gs.c: each G_FRAME) */
static inline void nv_seg_add(uint32_t base, uint32_t n, uint8_t where, uint8_t q1) {
    uint32_t id = s_nvseg_n++;
    if (id < NV_IDS) {
        s_nvseg[id].base = base;
        s_nvseg[id].n = n;
        s_nvseg[id].where = where;
        s_nvseg[id].q1 = q1;
    }
}
/* strip id's n vertices for the CPU, or NULL (not kept, or not that strip) */
const uint8_t *nv_seg_cpu(uint32_t id, uint32_t n) {
    if (id >= s_nvseg_n || id >= NV_IDS || s_nvseg[id].n != n)
        return NULL;
    const NvSeg *g = &s_nvseg[id];
    if (g->where == 3)
        return s_arena ? (const uint8_t *)s_arena + 48u * g->base : NULL;
    if (g->where == 4)
        return s_lists[s_fill].raw + 48u * g->base;
    if (g->where == 5)
        return s_nvfb + 48u * g->base;
    return NULL;
}
/* (gs_core.c's nv_block) a strip sent in full that its fallback took: its vertices kept for the picture */
void nv_seg_keep(const uint8_t *v, uint32_t n) {
    if (s_nvseg_n >= NV_IDS) {
        s_nvseg_n++;
        return;
    }
    while (s_nvfb_cap < s_nvfb_n + n) { s_nvfb_cap = s_nvfb_cap ? s_nvfb_cap * 2 : 4096; s_nvfb = realloc(s_nvfb, 48u * s_nvfb_cap); }
    memcpy(s_nvfb + 48u * s_nvfb_n, v, 48u * n);
    nv_seg_add(s_nvfb_n, n, 5, 0);
    s_nvfb_n += n;
}
/* q 1 at all n vertices at v (s t q as they are: quadword 3's, 0 made 1; exactly: the game's data has 1.0) */
static inline uint8_t nv_q1(const uint8_t *v, uint32_t n) {
    uint32_t bad = 0;
    for (uint32_t k = 0; k < n; k++) {
        uint32_t q;
        memcpy(&q, v + 48u * k + 40u, 4);
        bad |= (q != 0x3f800000u) & ((q & 0x7fffffffu) != 0u);
    }
    return !bad;
}

/* (gs_core.c) a native block (hv_block.h): 0 not taken (the GS thread then makes the fast path's vertices of it).
   One op a mesh's pass (its constants the op's: List.nu), its raw vertices into the arena or the list, its strips'
   triangles as indices; the render thread draws it with the kind's vertex program (k_vs_nat). IW_NATIVE_GPU=0: all
   through the fast path's vertices (the GS thread making them as the GPU's programs would: nv_vertex). */
static int s_nv_gpu = -1;
volatile uint32_t g_gs_nv_blocks, g_gs_nv_refs;
/* (build 222) c indices from sb on (a strip's, or a list's whole triangles), four at a time on the A9 (the strips'
   index loops were ~7% of the GS thread's ARM model, gs221) */
static inline void ix_seq(uint32_t *ix, uint32_t sb, uint32_t c) {
    uint32_t k = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    if (c >= 8) {
        static const uint32_t step[4] = {0, 1, 2, 3};
        uint32x4_t v = vaddq_u32(vdupq_n_u32(sb), vld1q_u32(step));
        const uint32x4_t four = vdupq_n_u32(4);
        for (; k + 4 <= c; k += 4) {
            vst1q_u32(ix + k, v);
            v = vaddq_u32(v, four);
        }
    }
#endif
    for (; k < c; k++)
        ix[k] = sb + k;
}
int GsGpu_NV(uint64_t tag_lo, uint64_t tag_hi, const uint8_t *data, uint32_t n, uint32_t flags) {
    if (s_nv_gpu < 0) {
        s_nv_gpu = !(getenv("IW_NATIVE_GPU") && atoi(getenv("IW_NATIVE_GPU")) == 0);
        rt_log("GPU: native blocks %s", s_nv_gpu ? "drawn by the GPU's native vertex programs" : "made into the fast path's vertices by the GS thread (IW_NATIVE_GPU=0)");
    }
    const NvHead *u = (const NvHead *)data;
    if (flags & NV_DIRECT)   /* (the raw ring's vertices handed out so far: the list's end, drawn or not; build 214:
                                before the IW_NATIVE_GPU=0 return too, or nothing freed the ring: r213z1 stopped at
                                character select, "waited 2 s for the raw ring ... the GS thread's furthest 0") */
        s_raw_seen = u->pad;
    if (!s_nv_gpu)
        return 0;
    const uint8_t *vx = data + NV_HEAD;
    const uint32_t *st = (const uint32_t *)(vx + 48u * u->ni);
    if (gsSkipFrame && (flags & NV_DIRECT))
        return 1;
    if (gsSkipFrame) {   /* (taken, not drawn: its strips sent in full not kept) */
        for (uint32_t s = 0; s < u->ns; s++)
            if ((st[s] >> 16) == NV_INLINE)
                nv_seg_add(0, 0, 0, 0);
        return 1;
    }
    uint32_t type = (uint32_t)(gGs.prim & 7);
    if (!s_ready || n == 0 || n > 4096 || type < 3 || type > 4 || ((gGs.prim >> 8) & 1))
        return 0;   /* (triangles or strips, with s t q only) */
    uint32_t nreg = (uint32_t)(tag_lo >> 60) & 15, has_st = 0, zfac = 1;
    if (!nreg) nreg = 16;
    for (uint32_t r = 0; r < nreg; r++) {
        uint32_t id = (uint32_t)(tag_hi >> (4 * r)) & 15;
        if (id == 2) has_st = 1;
        if (id == 5) zfac = 16;
    }
    if (!has_st || u->kind < NV_FLAT || u->kind >= NV_KINDS || u->n != n || u->ns == 0 || u->ni > n || ((flags & NV_DIRECT) && !s_raw_v))
        return 0;
    int ctx = (int)((gGs.prim >> 9) & 1);
    List *L = &s_lists[s_fill];
    DrawCtx dc;
    if (!draw_begin(3, ctx, 2, &dc))
        return 0;
    float xo = (float)(uint32_t)(gGs.xyoffset[ctx] & 0xFFFF) / 16.0f, yo = (float)(uint32_t)((gGs.xyoffset[ctx] >> 32) & 0xFFFF) / 16.0f;
    float zs = 2.0f * dc.zscale * (float)zfac;
    uint8_t cull = (uint8_t)(flags & HV_CULL), stu = (uint8_t)((flags & HV_STU) != 0);
    Op *o = dc.o;
    /* where this block's vertices go: the GPU arena (four records hold three of them, the first at a multiple of four),
       or the list's own; then how many go there: its strips sent in full, and those sent before that are elsewhere */
    uint8_t where;
    int dir = (flags & NV_DIRECT) != 0;
    if (!dir && s_arena && !direct_on() && !L->arena_off && s_arena_head + (n * 4u + 2u) / 3u + 8 + 96 - s_arena_list0 > ARENA_RECS / 2) {
        L->arena_off = 1;
        g_arena_lists_off++;
    }
    where = dir || (s_arena && !direct_on() && !L->arena_off) ? 3 : 4;
    uint32_t need = 0;
    for (uint32_t s = 0; s < u->ns && !dir; s++) {
        uint32_t ref = st[s] >> 16, c = st[s] & 0xFFFFu;
        if (ref == NV_INLINE || ref >= s_nvseg_n || ref >= NV_IDS || s_nvseg[ref].where != where || s_nvseg[ref].n != c)
            need += c;
    }
    uint32_t base = 0;
    uint8_t *dst = NULL;
    if (need) {
        if (where == 3) {
            uint32_t recs = ((need * 4u + 2u) / 3u + 3u) & ~3u;
            uint32_t at = (arena_reserve(recs + 3) + 3u) & ~3u;
            dst = (uint8_t *)&s_arena[at];
            base = at / 4u * 3u;
            L->narena += recs + 3;
        } else {
            while (L->cap_raw < L->nraw + need) { L->cap_raw = L->cap_raw ? L->cap_raw * 2 : 8192; L->raw = realloc(L->raw, 48u * L->cap_raw); }
            base = L->nraw;
            dst = L->raw + 48u * base;
            L->nraw += need;
        }
    }
    /* (as GsGpu_HV: the block goes on with the op before when nothing differs, its constants too) */
    /* (strips drawn as one indexed triangle strip an op, joined by degenerate triangles: half the indices of the triangles
       one by one, which the GS thread wrote and the render thread handed to the GPU; lists as triangles) */
    /* (build 214, IW_NV_TRI=1: a test of the fighters' flicker on the Vita (r213 rounds): the strips as triangles one by
       one, every other one turned round as a strip's, as the fast path draws them, instead of one triangle strip) */
    static int nv_tri = -1;
    if (nv_tri < 0) {
        nv_tri = getenv("IW_NV_TRI") && atoi(getenv("IW_NV_TRI")) != 0;
        if (nv_tri)
            rt_log("GPU: native strips drawn as triangles one by one (IW_NV_TRI)");
    }
    uint8_t prim = (uint8_t)(type == 4 && !nv_tri ? GL_TRIANGLE_STRIP : GL_TRIANGLES);
    /* where its indices go: the index ring (room for the most it can write, the rest given back after), or the list's */
    uint32_t imax = 3 * n + 4 * u->ns, ipos;
    extern volatile uint32_t g_ab_mask3;
    uint8_t ring = s_ixr && !L->ixr_off && !(g_ab_mask3 & (1u << 17));   /* (IW_AB=ixr: not by turns) */
    if (ring && s_ixr_head + imax + 64 - s_ixr_list0 > s_ixr_n / 2) {
        L->ixr_off = 1;
        ring = 0;
        g_ixr_lists_off++;
    }
    if (ring)
        ipos = ixr_reserve(imax);
    else {
        while (L->cap_ix < L->nix + imax) { L->cap_ix = L->cap_ix ? L->cap_ix * 2 : 1024; L->ix = realloc(L->ix, sizeof(uint32_t) * L->cap_ix); }
        ipos = L->nix;
    }
#define NV_SAME(p) ((p)->hv == where && (p)->nk == u->kind && (p)->prim == prim && (p)->xo == xo && (p)->yo == yo && (p)->zs == zs && \
                    (p)->cull == cull && (p)->stu == stu && (p)->ixr == ring && (p)->ifirst + (p)->icount == ipos && !memcmp(&L->nu[(p)->nat], u, NV_UCMP))
    if (L->nop >= 2 && o == &L->op[L->nop - 1] && o->kind == OP_DRAW && !o->count && !o->icount && !o->hv && hv_merge_on()) {
        Op *p = o - 1;
        const DState *ps = &L->st[p->state];
        if (p->kind == OP_DRAW && p->state == o->state && p->indexed && NV_SAME(p) && !ps->date && !(ps->ate && ps->afail && ps->atst > 1)) {
            L->nop--;
            o = p;
            s_vc_op = ~0u;
            g_hv_merged++;
        }
    }
    if (!(o == &L->op[L->nop - 1] && NV_SAME(o))) {
        if (o->count || o->icount || o->hv) {
            GROW(L->op, L->nop, L->cap_op, Op);
            o = &L->op[L->nop++];
            memset(o, 0, sizeof *o);
            o->kind = OP_DRAW;
            o->state = L->nst - 1;
        }
        o->prim = prim;
        GROW(L->nu, L->nnu, L->cap_nu, NvHead);
        memcpy(&L->nu[L->nnu], u, sizeof *u);
        o->nat = L->nnu++;
        o->hv = where;
        o->nk = (uint8_t)u->kind;
        o->q1 = stu ? 1 : 0;   /* (q times w 1: only with s t q as they are) */
        o->indexed = 1;
        o->ixr = ring;
        o->first = base;
        o->count = 0;
        o->ifirst = ipos;
        o->icount = 0;
        o->xo = xo; o->yo = yo; o->zs = zs;
        o->cull = cull;
        o->stu = stu;
        s_vc_op = ~0u;
    }
#undef NV_SAME
    /* the strips: their vertices (copied here, or where they went before) and triangles, each its own (a strip's
       every other one turned round when culling); none with the ADC bit */
    uint32_t *ix = ring ? &s_ixr[ipos] : &L->ix[ipos], ni = 0, put = 0, inl = 0;
    uint32_t opn = o->icount;   /* (the op's indices before this block's: a strip's place in the op's strip) */
    /* (the op's last index so far, for the join: kept, not read back from the ring's uncached memory) */
    uint32_t lastix = !opn ? 0 : ring ? s_ixr_last : L->ix[ipos - 1];
    int adc = (u->fog >> 15) & 1, cel = u->kind == NV_CEL;
    for (uint32_t s = 0; s < u->ns; s++) {
        uint32_t ref = st[s] >> 16, c = st[s] & 0xFFFFu, sb;
        uint8_t q1 = 1;
        if (dir) {   /* (count | q 1 << 15, its first vertex's index) */
            c = st[2 * s] & 0x7FFFu;
            q1 = (uint8_t)((st[2 * s] >> 15) & 1u);
            sb = st[2 * s + 1];
        } else if (ref == NV_INLINE) {
            const uint8_t *v = vx + 48u * inl;
            inl += c;
            memcpy(dst + 48u * put, v, 48u * c);
            if (!cel && o->q1)
                q1 = nv_q1(v, c);
            sb = base + put;
            put += c;
            nv_seg_add(sb, c, where, q1);
        } else if (ref < s_nvseg_n && ref < NV_IDS && s_nvseg[ref].where == where && s_nvseg[ref].n == c) {
            sb = s_nvseg[ref].base;
            q1 = s_nvseg[ref].q1;
            g_gs_nv_refs++;
        } else {
            const uint8_t *v = nv_seg_cpu(ref, c);
            if (!v) {   /* (not kept: not drawn) */
                put += c;
                continue;
            }
            memcpy(dst + 48u * put, v, 48u * c);
            if (!cel && o->q1)
                q1 = nv_q1(dst + 48u * put, c);
            sb = base + put;
            put += c;
        }
        if (!cel)
            o->q1 &= q1;
        if (adc || c < 3)
            continue;
        if (ni + 3 * c + 3 > imax)   /* (never, from the draw thread's blocks: the room reserved not overrun) */
            break;
        if (type == 4 && nv_tri) {   /* (IW_NV_TRI: triangle k as the strip has it, the odd ones turned round) */
            for (uint32_t k = 0; k + 3 <= c; k++) {
                ix[ni] = sb + k + (k & 1); ix[ni + 1] = sb + k + 1 - (k & 1); ix[ni + 2] = sb + k + 2; ni += 3;
            }
        } else if (type == 4) {
            /* (joined to the op's strip before it by repeating its last index and this one's first, and once more when
               this one would begin at an odd place: its first triangle wound as a strip's first; the triangles with
               a repeated index have no area. Culling: the GPU turns every other triangle of a strip itself, as the
               GS did) */
            if (opn + ni) {
                ix[ni++] = lastix;
                ix[ni++] = sb;
                if ((opn + ni) & 1)
                    ix[ni++] = sb;
            }
            ix_seq(ix + ni, sb, c);
            ni += c;
            lastix = sb + c - 1;
        } else {   /* (a list's whole triangles: its vertices in order) */
            uint32_t c3 = c - c % 3u;
            ix_seq(ix + ni, sb, c3);
            ni += c3;
        }
    }
    if (ring) {
        s_ixr_head -= imax - ni;   /* (what it did not use, back) */
        if (ni)
            s_ixr_last = lastix;
    } else
        L->nix += ni;
    if (dir)
        L->nraw_dir++;
    if (need) {   /* (the span of the op's own copies: the PC's arena upload, IW_ARENA_HOST) */
        if (!o->count)
            o->first = base;
        if (base >= o->first && base + need - o->first > o->count)
            o->count = base + need - o->first;
        else if (base < o->first)
            L->nraw_dir++;   /* (the arena went round within the op: the PC uploads it whole) */
    }
    o->icount += ni;
    g_gs_hv_verts += n;
    g_gs_hv_blocks++;
    g_gs_nv_blocks++;
    return 1;
}

int GsGpu_Packed(const uint64_t *q, uint32_t loops, uint32_t nreg, uint64_t regs, uint32_t qwc) {
    if (!s_ready || (uint64_t)loops * nreg > qwc || loops == 0 || gsSkipFrame)
        return 0;   /* (skipping: through the registers, the kicks not drawn) */
    uint32_t type = (uint32_t)(gGs.prim & 7);
    if (type < 3 || type > 5 || !((gGs.prim >> 3) & 1))
        return 0;
    for (uint32_t r = 0; r < nreg; r++) {
        uint32_t id = (uint32_t)(regs >> (4 * r)) & 15;
        if (!(id == 1 || id == 2 || id == 3 || id == 4 || id == 5 || id == 0xA || id == 0xC || id == 0xD || id == 0xF))
            return 0;
    }
    int ctx = (int)((gGs.prim >> 9) & 1);
    List *L = &s_lists[s_fill];
    DrawCtx dc;
    /* (the time in draw_begin, for the perf report's gs line: one call in 16 timed, as the caller times the whole) */
    extern volatile uint64_t g_gs_begin_us;
    static unsigned tb_n;
    int tb = (tb_n++ & 63) == 0;
    uint64_t tb0 = tb ? rt_now_us() : 0;
    /* textured and drawn bigger: indexed (shared vertices) only when the packet is 3D (a q other than 1); a 2D
       one's triangles each keep their own box, through the general path */
    int want = 2;
    if (((gGs.prim >> 4) & 1) && (s_rsx != 1.0f || s_rsy != 1.0f)) {
        want = 1;
        uint64_t lay0 = regs & (nreg >= 16 ? ~0ull : ((1ull << (4 * nreg)) - 1));
        if (nreg == 3 && lay0 == 0x412 && !((gGs.prim >> 8) & 1))
            for (uint32_t l = 0; l < loops; l++) {
                float fq;
                uint32_t q32 = (uint32_t)q[l * 6 + 1];
                memcpy(&fq, &q32, 4);
                if (fq != 1.0f && fq != 0.0f) { want = 2; break; }
            }
    }
    int ib = draw_begin(3, ctx, want, &dc);
    if (tb)
        g_gs_begin_us += (rt_now_us() - tb0) * 64;
    if (!ib)
        return 0;   /* (not gouraud after all) */
    float xo = (float)(uint32_t)(gGs.xyoffset[ctx] & 0xFFFF), yo = (float)(uint32_t)((gGs.xyoffset[ctx] >> 32) & 0xFFFF);   /* (32-bit: a 64-bit one is a library call on the A9) */
    uint64_t rgbaq = gGs.rgbaq, st = gGs.st, uv = gGs.uv, fog = gGs.fog;
    float qv = gGs.q;
    /* the queue so far, as indices (the general path's vertices, found or made through their ids) */
    uint32_t qi[3];
    GsVertex qg[3];
    int n = gGs.vcount;
    for (int k = 0; k < n; k++) {
        qg[k] = gGs.vtx[k];
        qi[k] = vertex_index(L, &dc, &qg[k]);
    }
    static uint32_t next_id = 0x80000000u;   /* (ids of their own: never the same as vertex()'s) */
    uint64_t lay = regs & (nreg >= 16 ? ~0ull : ((1ull << (4 * nreg)) - 1));
    if ((nreg == 3 && lay == 0x412) || (nreg == 2 && lay == 0x41)) {
        /* the programs' two layouts (ST, RGBAQ, XYZF2 and RGBAQ, XYZF2: nine in ten of the vertices): straight
           through, no register dispatch, the vertices written directly */
        int has_st = nreg == 3;
        const uint64_t *qp[3] = {NULL, NULL, NULL};
        GROW(L->v, L->nv + loops, L->cap_v, V);
        while (L->cap_v < L->nv + loops) { L->cap_v *= 2; L->v = realloc(L->v, sizeof(V) * L->cap_v); }
        while (L->cap_ix < L->nix + 3 * loops + 3) { L->cap_ix = L->cap_ix ? L->cap_ix * 2 : 1024; L->ix = realloc(L->ix, sizeof(uint32_t) * L->cap_ix); }
        V *vv = &L->v[L->nv];
        uint32_t *ix = &L->ix[L->nix], base = L->nv, nidx = 0;
        float xo16 = xo / 16.0f, yo16 = yo / 16.0f, zs = dc.zscale;
        /* texture coordinates when they do not come from ST: UV (fst), or the ST / Q registers as they are */
        float cs = 0, ct = 0, cq = 1;
        if (dc.fst) {
            cs = (float)(uv & 0x3FFF) / 16.0f / dc.tw;
            ct = (float)((uv >> 16) & 0x3FFF) / 16.0f / dc.th;
        } else if (!has_st) {
            memcpy(&cs, &st, 4);
            { uint32_t tt = (uint32_t)(st >> 32); memcpy(&ct, &tt, 4); }
            cq = qv != 0.0f ? qv : 1.0f;
        }
        const uint64_t *p = q;
        for (uint32_t l = 0; l < loops; l++) {
            const uint64_t *vp = p;
            V *v = vv++;
            /* (the packets were written by the draw thread on another core, the vertices go to a list the render
               thread last had: both are cache misses, asked for a few vertices ahead) */
            __builtin_prefetch((const uint8_t *)p + 384);
            __builtin_prefetch((const uint8_t *)v + 256, 1);
            if (has_st) {
                uint32_t s32 = (uint32_t)p[0], t32 = (uint32_t)(p[0] >> 32), q32 = (uint32_t)p[1];
                if (dc.fst) {
                    v->s = cs; v->t = ct; v->q = 1.0f;
                } else {
                    float fq;
                    memcpy(&v->s, &s32, 4);
                    memcpy(&v->t, &t32, 4);
                    memcpy(&fq, &q32, 4);
                    v->q = fq != 0.0f ? fq : 1.0f;
                }
                p += 2;
            } else {
                v->s = cs; v->t = ct; v->q = cq;
            }
            uint64_t clo = p[0], chi = p[1], xlo = p[2], xhi = p[3];
            p += 4;
            v->r = (uint8_t)clo; v->g = (uint8_t)(clo >> 32); v->b = (uint8_t)chi; v->a = (uint8_t)(chi >> 32);
            v->x = (float)(int)(xlo & 0xFFFF) * (1.0f / 16.0f) - xo16;
            v->y = (float)(int)((xlo >> 32) & 0xFFFF) * (1.0f / 16.0f) - yo16;
            v->z = (float)(uint32_t)((xhi >> 4) & 0xFFFFFF) * zs;
            v->f = (uint8_t)(xhi >> 36);
            uint32_t idx = base + l;
            if (n < 3) { qi[n] = idx; qp[n] = vp; n++; }
            else { qi[0] = qi[1]; qi[1] = qi[2]; qi[2] = idx; qp[0] = qp[1]; qp[1] = qp[2]; qp[2] = vp; qg[0] = qg[1]; qg[1] = qg[2]; }
            if (n == 3) {
                if (!((xhi >> 47) & 1)) {
                    ix[nidx] = qi[0]; ix[nidx + 1] = qi[1]; ix[nidx + 2] = qi[2];
                    nidx += 3;
                }
                if (type == 3) n = 0;
                else if (type == 5) { qi[1] = qi[2]; qp[1] = qp[2]; qg[1] = qg[2]; n = 2; }
            }
        }
        L->nv += loops;
        L->nix += nidx;
        dc.o->count += loops;
        dc.o->icount += nidx;
        /* the registers as the last vertex left them, and the queue as GsVertex (vertex()'s form) */
        const uint64_t *lp = q + 2 * nreg * (loops - 1);
        if (has_st) {
            st = lp[0];
            uint32_t q32 = (uint32_t)lp[1];
            memcpy(&qv, &q32, 4);
            lp += 2;
        }
        { uint32_t qq; memcpy(&qq, &qv, 4);
          rgbaq = (lp[0] & 0xFF) | ((lp[0] >> 32) & 0xFF) << 8 | (lp[1] & 0xFF) << 16 | ((lp[1] >> 32) & 0xFF) << 24 | (uint64_t)qq << 32; }
        for (int k = 0; k < n; k++) {
            if (!qp[k])
                continue;   /* (one from before the tag: qg has it) */
            const uint64_t *d = qp[k];
            GsVertex *g = &qg[k];
            memset(g, 0, sizeof *g);
            float fq = qv;
            uint64_t sst = st;
            if (has_st) {
                sst = d[0];
                uint32_t q32 = (uint32_t)d[1];
                memcpy(&fq, &q32, 4);
                d += 2;
            }
            g->r = d[0] & 0xFF; g->g = (d[0] >> 32) & 0xFF; g->b = d[1] & 0xFF; g->a = (d[1] >> 32) & 0xFF;
            g->x = ((float)(int)(d[2] & 0xFFFF) - xo) / 16.0f;
            g->y = ((float)(int)((d[2] >> 32) & 0xFFFF) - yo) / 16.0f;
            g->z = (uint32_t)((d[3] >> 4) & 0xFFFFFF);
            g->f = (uint8_t)(d[3] >> 36);
            memcpy(&g->s, &sst, 4);
            { uint32_t tt = (uint32_t)(sst >> 32); memcpy(&g->t, &tt, 4); }
            g->q = fq;
            g->u = (int)(uv & 0x3FFF);
            g->v = (int)((uv >> 16) & 0x3FFF);
            g->id = ++next_id;
        }
        q += 2 * nreg * loops;
        goto back;
    }
    for (uint32_t l = 0; l < loops; l++) {
        for (uint32_t r = 0; r < nreg; r++, q += 2) {
            uint32_t id = (uint32_t)(regs >> (4 * r)) & 15;
            uint64_t lo = q[0], hi = q[1];
            if (id == 1) {
                rgbaq = (lo & 0xFF) | ((lo >> 32) & 0xFF) << 8 | (hi & 0xFF) << 16 | ((hi >> 32) & 0xFF) << 24 | (rgbaq & 0xFFFFFFFF00000000ull);
                { uint32_t qq; memcpy(&qq, &qv, 4); rgbaq = (rgbaq & 0xFFFFFFFFull) | (uint64_t)qq << 32; }
                continue;
            }
            if (id == 2) { st = lo; { uint32_t qq = (uint32_t)hi; memcpy(&qv, &qq, 4); } continue; }
            if (id == 3) { uv = (lo & 0x3FFF) | ((lo >> 32) & 0x3FFF) << 16; continue; }
            if (id == 0xA) { fog = ((hi >> 36) & 0xFF) << 56; continue; }
            if (id == 0xF) continue;
            /* a vertex */
            GsVertex g;
            int kick;
            uint32_t z, f;
            if (id == 4 || id == 0xC) { z = (uint32_t)((hi >> 4) & 0xFFFFFF); f = (uint32_t)(hi >> 36) & 0xFF; }
            else { z = (uint32_t)hi; f = (uint32_t)(fog >> 56); }
            kick = (id == 4 || id == 5) && !((hi >> 47) & 1);
            g.x = ((float)(int)(lo & 0xFFFF) - xo) / 16.0f;
            g.y = ((float)(int)((lo >> 32) & 0xFFFF) - yo) / 16.0f;
            g.z = z;
            g.r = rgbaq & 0xFF; g.g = (rgbaq >> 8) & 0xFF; g.b = (rgbaq >> 16) & 0xFF; g.a = (rgbaq >> 24) & 0xFF;
            memcpy(&g.s, &st, 4);
            { uint32_t tt = (uint32_t)(st >> 32); memcpy(&g.t, &tt, 4); }
            g.q = qv;
            g.u = (int)(uv & 0x3FFF);
            g.v = (int)((uv >> 16) & 0x3FFF);
            g.f = (uint8_t)f;
            g.id = ++next_id;
            put(L, &g, &g, dc.tw, dc.th, dc.fst, dc.zscale, dc.ti, g.x, g.y);
            uint32_t idx = L->nv - 1;
            dc.o->count++;
            /* the queue, as vertex() keeps it */
            if (n < 3) { qg[n] = g; qi[n] = idx; n++; }
            else { qg[0] = qg[1]; qg[1] = qg[2]; qg[2] = g; qi[0] = qi[1]; qi[1] = qi[2]; qi[2] = idx; }
            if (n == 3) {
                if (kick) {
                    GROW(L->ix, L->nix + 2, L->cap_ix, uint32_t);
                    L->ix[L->nix++] = qi[0];
                    L->ix[L->nix++] = qi[1];
                    L->ix[L->nix++] = qi[2];
                    dc.o->icount += 3;
                }
                if (type == 3) n = 0;
                else if (type == 5) { qg[1] = qg[2]; qi[1] = qi[2]; n = 2; }
            }
        }
    }
back:
    /* back to the GS: its registers and its queue (the vertices' ids known to the indexed draw) */
    gGs.rgbaq = rgbaq; gGs.st = st; gGs.uv = uv; gGs.fog = fog; gGs.q = qv;
    for (int k = 0; k < n; k++) {
        gGs.vtx[k] = qg[k];
        s_vc_id[s_vc_next] = qg[k].id;
        s_vc_ix[s_vc_next] = qi[k];
        s_vc_next = (s_vc_next + 1) & 7;
        if (s_vc_n < 8) s_vc_n++;
    }
    gGs.vcount = n;
    gGs.strip += (int)loops;
    return (int)(loops * nreg);
}

/* A picture the GPU drew read back (the GS thread, as the read is set up: in draw order): the target's picture as it
   is at that point copied on the GPU (OP_SNAPSHOT, the render thread), for when gs.c's answer (FB_MARKER words) is
   written back. The stage intro's cross fade: each step it reads the 070 buffer back (the last picture), draws the
   new shot, writes the picture it read into 070 and draws the new shot over it a little more opaque each step: a
   dissolve from one camera shot to the next. Read as zeros (GS memory never holds the GPU's picture) each cut faded
   up from black, and the seven strips of zeros it wrote back took the Vita's render thread 21 ms a picture. */
static volatile int s_snap_ok;   /* (a copy has been asked for: the marker's words mean it) */
void GsGpu_ReadBack(uint32_t sbp, uint32_t sbw, uint32_t spsm, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    (void)sbw;
    static int on = -1;
    if (on < 0) on = getenv("IW_FB_FEEDBACK") && atoi(getenv("IW_FB_FEEDBACK")) != 0;   /* (off by default: build 173) */
    if (!s_ready || !on || spsm != 0 || w < 256 || h < 224)
        return;
    for (int i = 0; i < TARGETS; i++) {
        if (!s_tgt[i].used || s_tgt[i].fbp * 32 != sbp)
            continue;
        List *L = &s_lists[s_fill];
        GROW(L->op, L->nop, L->cap_op, Op);
        Op *o = &L->op[L->nop++];
        memset(o, 0, sizeof *o);
        o->kind = OP_SNAPSHOT;
        o->slot = (int)s_tgt[i].fbp;
        o->x = x;
        o->y = y;
        o->w = w;
        o->h = h;
        o->pixels = NULL;
        s_snap_ok = 1;
        s_have_cur = 0;
        return;
    }
}

/* pixels written into GS memory where a render target lives: copy them into the target, in draw order. src: the
   rectangle's pixels as they came, row after row (the upload whole in one piece), else NULL (read from GS memory) */
int g_xfer_solid;          /* (gs_core.c, build 194) the upload is g_xfer_solid_c all over: src not read */
uint32_t g_xfer_solid_c;
void GsGpu_Transfer(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint8_t *src) {
    if (!s_ready || w == 0 || h == 0)
        return;
    for (int i = 0; i < TARGETS; i++) {
        if (!s_tgt[i].used || s_tgt[i].fbp * 32 != dbp || Gs_PsmBits(dpsm) < 16)
            continue;
        List *L = &s_lists[s_fill];
        uint32_t *px = NULL;
        int solid;
        uint32_t c0 = 0;
        if (g_xfer_solid) {
            solid = 1;
            c0 = g_xfer_solid_c;
        } else {
        px = malloc((size_t)w * h * 4);
        solid = px != NULL;
        if (px && src && dpsm == 0x00) {
            /* (32-bit pixels as they came: no read through GS memory's swizzle, ~30 instructions a pixel, 229k pixels a
               step through the stage intro's dissolves) */
            memcpy(px, src, (size_t)w * h * 4);
            for (uint32_t k = 1; k < w * h && solid; k++)
                solid = px[k] == px[0];
#ifdef IW_PC_DEBUG
            {   /* IW_XFER_CHECK=1 (PC): the pixels read back through GS memory as well, and compared */
                static int chk = -1;
                static unsigned n_, bad;
                if (chk < 0) chk = getenv("IW_XFER_CHECK") != NULL;
                if (chk) {
                    n_++;
                    for (uint32_t yy = 0; yy < h; yy++)
                        for (uint32_t xx = 0; xx < w; xx++)
                            if (Gs_Expand(Gs_VramRead(dbp, dbw, dpsm, x + xx, y + yy), dpsm) != px[yy * w + xx]) {
                                if (bad++ < 10) rt_log("xfer check: %ux%u at %u,%u: pixel %u,%u differs", w, h, x, y, xx, yy);
                                yy = h;
                                break;
                            }
                    if (n_ % 100 == 0) rt_log("xfer check: %u uploads into targets, %u different", n_, bad);
                }
            }
#endif
        } else if (px)
            for (uint32_t yy = 0; yy < h; yy++)
                for (uint32_t xx = 0; xx < w; xx++) {
                    uint32_t c = Gs_Expand(Gs_VramRead(dbp, dbw, dpsm, x + xx, y + yy), dpsm);
                    px[yy * w + xx] = c;
                    solid &= c == px[0];
                }
        if (px)
            c0 = px[0];
        }
        /* One colour all over (the stage intro's cross fade clears the frame every step by writing 512 x 448 zeros
           into it, seven strips of 64 rows: on the Vita each list took 21 ms more on the render thread, each strip's
           pixels drawn out to the screen's resolution by the CPU and written into the target's texture): a fill on
           the GPU instead, a strip just under the one before with the same colour making it taller. IW_COPY_FILL=0:
           not. */
        static int fill_on = -1;
        if (fill_on < 0) fill_on = !(getenv("IW_COPY_FILL") && atoi(getenv("IW_COPY_FILL")) == 0);
        /* the words gs.c answered a read back of a GPU picture with (FB_MARKER), written back: the picture as it was
           at that read (GsGpu_ReadBack's copy) put in instead; a fill of their colour otherwise */
        int fb = solid && c0 == 0x7a5b3c01u && s_snap_ok;
        if (solid && (fill_on || fb)) {
            uint32_t c = c0 == 0x7a5b3c01u && !fb ? 0u : c0;   /* (the marker with no copy taken: zeros, as before) */
            uint32_t kind = fb ? 2 : 1;
            free(px);
            Op *p = L->nop ? &L->op[L->nop - 1] : NULL;
            if (p && p->kind == OP_COPY_TO_TARGET && p->count == kind && p->first == c && p->slot == (int)s_tgt[i].fbp && p->x == x &&
                p->w == w && p->y + p->h == y) {
                p->h += h;
            } else {
                GROW(L->op, L->nop, L->cap_op, Op);
                Op *o = &L->op[L->nop++];
                memset(o, 0, sizeof *o);
                o->kind = OP_COPY_TO_TARGET;
                o->slot = (int)s_tgt[i].fbp;
                o->x = x;
                o->y = y;
                o->w = w;
                o->h = h;
                o->count = kind;   /* (1 a fill: its colour in first; 2 the read back picture put in) */
                o->first = c;
                o->pixels = NULL;
            }
            s_have_cur = 0;
            return;
        }
        if (!px) {   /* (one colour, not a fill: its pixels made) */
            px = malloc((size_t)w * h * 4);
            if (!px)
                return;
            for (uint32_t k = 0; k < w * h; k++)
                px[k] = c0;
        }
        GROW(L->op, L->nop, L->cap_op, Op);
        Op *o = &L->op[L->nop++];
        memset(o, 0, sizeof *o);
        o->kind = OP_COPY_TO_TARGET;
        o->slot = (int)s_tgt[i].fbp;
        o->x = x;
        o->y = y;
        o->w = w;
        o->h = h;
        o->pixels = px;
#ifdef IW_PC_DEBUG
        {   /* IW_COPY_LOG=1 (PC): each picture written into a target */
            static int on = -1;
            if (on < 0) on = getenv("IW_COPY_LOG") != NULL;
            extern volatile uint32_t g_task_steps;
            uint32_t hh = 2166136261u, a0 = 0, a1 = 0;
            for (uint32_t k = 0; k < w * h; k++) { hh = (hh ^ o->pixels[k]) * 16777619u; uint32_t al = o->pixels[k] >> 24; a0 += al == 0; a1 += al >= 0x80; }
            if (on) rt_log("copy into target %03x: %ux%u at %u,%u psm %02x dbw %u (step %u, list %u, op %u) hash %08x, alpha 0: %u, alpha >= 0x80: %u, px0 %08x", s_tgt[i].fbp, w, h, x, y, dpsm, dbw,
                           g_task_steps, s_frame, L->nop - 1, hh, a0, a1, o->pixels[w * h / 2]);
        }
#endif
        s_have_cur = 0;
        return;
    }
}

/* ------------------------------------------------------------------------------------------------ the render thread */

static GLuint s_vbo, s_ibo, s_hvbo, s_arenabo, s_white, s_black, s_blit_prog, s_grade_prog, s_copy_prog;
static GLuint s_ebo_cur;   /* (the render thread: the element buffer bound now; 0: not known) */
static inline void ebo_for(const Op *o) {   /* (an indexed op's: the index ring's or the list's) */
    GLuint e = o->ixr ? s_ixrbo : s_ibo;
    if (e != s_ebo_cur) {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, e);
        s_ebo_cur = e;
    }
}
/* the copy of a read back picture (GsGpu_ReadBack): its texture and frame buffer, its size, the GL rows it holds */
static GLuint s_snap_tex, s_snap_fbo;
static int s_snap_w, s_snap_h, s_snap_rows;
volatile uint32_t g_rt_snaps;
/* a quad of the copy program over the frame buffer bound: x0..x1, y0..y1 in -1..1, the texture's u0..u1, v0..v1, read
   nearest (each texel onto its own pixel: the same size) */
static void copy_quad(GLuint tex, float x0, float x1, float y0, float y1, float u0, float u1, float v0, float v1) {
    float q[] = {x0, y0, u0, v0, x1, y0, u1, v0, x0, y1, u0, v1, x1, y1, u1, v1};
    glUseProgram(s_copy_prog);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDisableVertexAttribArray(2);
    glDisableVertexAttribArray(3);
    glDisableVertexAttribArray(4);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, q);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, q + 2);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glEnableVertexAttribArray(2);   /* (the draws' own, as draw_list enables them: their pointers set again by vertex_format) */
    glEnableVertexAttribArray(3);
    glEnableVertexAttribArray(4);
}
static GLint s_slot_tex[SLOTS];
static int s_screen_w = 960, s_screen_h = 544;

/* Positions in GS pixels already offset (w = 1, the general vertices have no w: not read); or, for the homogeneous
   fast path (u_hv), before the division by w: the offset and depth scale applied here, times w. s t q times w: the
   GPU's perspective-correct interpolation then gives the GS's (linear s, t, q in screen space; the fragment shader
   divides by q); u_hv 2: s t q as the program had them before its division by w, as they are. */
static const char *k_vs =
    "attribute vec4 a_pos;\n"
    "attribute vec3 a_tc;\n"
    "attribute vec4 a_col;\n"
    "attribute vec2 a_fog;\n"
    "attribute vec4 a_box;\n"
    "#if VTEX\n"
    "varying vec3 v_tc;\n"
    "#endif\n"
    "varying vec4 v_col;\n"
    "#if VFOG\n"
    "varying float v_fog;\n"
    "#endif\n"
    "#if VBOX\n"
    "varying vec4 v_box;\n"
    "#endif\n"
    "uniform vec2 u_xy;\n"
    "uniform vec4 u_ofs;\n"
    "uniform float u_hv;\n"
    "uniform vec3 u_tscale;\n"
    "uniform vec4 u_cmul;\n"
    "void main() {\n"
    "  float w = u_hv > 0.5 ? a_pos.w : 1.0;\n"
    "  gl_Position = vec4((a_pos.x - u_ofs.x * w) * u_xy.x - w, (a_pos.y - u_ofs.y * w) * u_xy.y - w, a_pos.z * u_ofs.z - w * u_ofs.w, w);\n"
    "  gl_PointSize = 1.0;\n"
    "#if VTEX\n"
    "  vec3 tc = vec3(a_tc.x * u_tscale.x, a_tc.y * u_tscale.y + a_tc.z * u_tscale.z, a_tc.z);\n"
    "  v_tc = u_hv > 1.5 ? tc : tc * w;\n"
    "#endif\n"
    "  v_col = a_col * u_cmul;\n"
    "#if VFOG\n"
    "  v_fog = a_fog.x;\n"
    "#endif\n"
    "#if VBOX\n"
    "  vec2 b0 = vec2(a_box.x * u_tscale.x, a_box.y * u_tscale.y + u_tscale.z);\n"
    "  vec2 b1 = vec2(a_box.z * u_tscale.x, a_box.w * u_tscale.y + u_tscale.z);\n"
    "  v_box = a_fog.y > 0.5 ? vec4(min(b0, b1), max(b0, b1)) : vec4(-65536.0, -65536.0, 65536.0, 65536.0);\n"
    "#endif\n"
    "}\n";
/* The native draws' vertex programs (build 207, GsGpu_NV): the fight's VU programs' arithmetic (hv_block.h's
   nv_vertex) from the raw vertices (a_pos quadword 1, a_col quadword 2 as floats, a_tc quadword 3) and the op's
   constants, then k_vs's own formula. NATK: 1 flat (the colour a constant), 2 cel (s from the normal: the ramp), 3
   the stage (the colour quadword 2 times a constant, its integer's low byte as the VU's FTOI0 and the GS have it), 4
   x and y not divided by w (times w here: the GPU divides them), 5 the outline (pushed out along the normal). */
static const char *k_vs_nat =
    "attribute vec4 a_pos;\n"
    "attribute vec4 a_tc;\n"
    "attribute vec4 a_col;\n"
    "#if VTEX\n"
    "varying vec3 v_tc;\n"
    "#endif\n"
    "varying vec4 v_col;\n"
    "#if VFOG\n"
    "varying float v_fog;\n"
    "uniform float u_nfog;\n"
    "#endif\n"
    "#if VBOX\n"
    "varying vec4 v_box;\n"
    "#endif\n"
    "uniform vec2 u_xy;\n"
    "uniform vec4 u_ofs;\n"
    "uniform float u_hv;\n"
    "uniform vec3 u_tscale;\n"
    "uniform vec4 u_cmul;\n"
    "uniform vec4 u_m0;\n"
    "uniform vec4 u_m1;\n"
    "uniform vec4 u_m2;\n"
    "uniform vec4 u_m3;\n"
    "uniform vec4 u_nc;\n"
    "#if NATK == 2 || NATK == 6 || NATK == 8\n"
    "uniform vec4 u_l0;\n"
    "#endif\n"
    "#if NATK == 8\n"
    "uniform vec4 u_l1;\n"
    "uniform vec4 u_l2;\n"
    "uniform vec4 u_l3;\n"
    "#endif\n"
    "#if NATK == 2 || NATK == 5 || NATK == 7\n"
    "uniform vec2 u_nk;\n"
    "#endif\n"
    "void main() {\n"
    "#if NATK == 5\n"
    "  vec3 e = a_pos.xyz + a_col.xyz * u_nk.x;\n"
    "  vec4 p = u_m3 * a_pos.w + u_m0 * e.x + u_m1 * e.y + u_m2 * e.z;\n"
    "#else\n"
    "  vec4 p = u_m0 * a_pos.x + u_m1 * a_pos.y + u_m2 * a_pos.z + u_m3 * a_pos.w;\n"
    "#endif\n"
    "#if NATK == 4\n"
    "  p.xy = p.xy * p.w;\n"
    "#endif\n"
    "#ifdef ZJIT\n"
    "  p.w = p.w * (1.0 + ZJIT * (fract(sin(dot(a_pos.xyz, vec3(12.9898, 78.233, 37.719))) * 43758.5453) - 0.5));\n"
    "#endif\n"
    "  float w = p.w;\n"
    "  gl_Position = vec4((p.x - u_ofs.x * w) * u_xy.x - w, (p.y - u_ofs.y * w) * u_xy.y - w, p.z * u_ofs.z - w * u_ofs.w, w);\n"
    "  gl_PointSize = 1.0;\n"
    "#if VTEX\n"
    "#if NATK == 2\n"
    "  vec3 q3 = vec3(clamp((dot(u_l0, a_col) + 1.0) * u_nk.x, 0.0, 1.0), u_nk.y, 1.0);\n"
    "#elif NATK == 8\n"   /* (build 228, NV_PROJ: s t q the second matrix times the position) */
    "  vec4 pt = u_l0 * a_pos.x + u_l1 * a_pos.y + u_l2 * a_pos.z + u_l3 * a_pos.w;\n"
    "  vec3 q3 = vec3(pt.x, pt.y, pt.z == 0.0 ? 1.0 : pt.z);\n"
    "#elif NATK == 7\n"   /* (build 227, NV_STAGEU: s t moved) */
    "  vec3 q3 = vec3(a_tc.x + u_nk.x, a_tc.y + u_nk.y, a_tc.z == 0.0 ? 1.0 : a_tc.z);\n"
    "#else\n"
    "  vec3 q3 = vec3(a_tc.x, a_tc.y, a_tc.z == 0.0 ? 1.0 : a_tc.z);\n"
    "#endif\n"
    "  vec3 tc = vec3(q3.x * u_tscale.x, q3.y * u_tscale.y + q3.z * u_tscale.z, q3.z);\n"
    "  v_tc = u_hv > 1.5 ? tc : tc * w;\n"
    "#endif\n"
    "#if NATK == 3 || NATK == 6 || NATK == 7\n"
    "  vec4 c = floor(a_col * u_nc);\n"
    "  v_col = (c - 256.0 * floor(c / 256.0)) * (1.0 / 255.0) * u_cmul;\n"
    "#else\n"
    "  v_col = u_nc * u_cmul;\n"
    "#endif\n"
    "#if VFOG\n"
    "#if NATK == 6\n"   /* (build 227, NV_STAGEF: the fog by the depth, the VU's FTOI4 of the clamp: its whole part) */
    "  v_fog = floor(max(min((u_l0.w - w) * u_l0.z, u_l0.x), u_l0.y)) * (1.0 / 255.0);\n"
    "#else\n"
    "  v_fog = u_nfog;\n"
    "#endif\n"
    "#endif\n"
    "#if VBOX\n"
    "  v_box = vec4(-65536.0, -65536.0, 65536.0, 65536.0);\n"
    "#endif\n"
    "}\n";
/* (build 192: k_vs comes with VTEX / VFOG / VBOX defined, vs_for: a variant's vertex program writes only the varyings
   its fragment program reads, every one for the general program. The shader sweep in Vita3K with the Vita's
   compiler: 46 instructions a vertex for all, now 15 for the untextured draws, 27-28 for the 3D ones, 45 for the 2D
   ones with their box; 8-16 output words instead of 20, the parameter buffer's share of each vertex with them) */

/* Colours in GL's units, the GS's arithmetic folded into factors: the vertex shader multiplies the vertex colour by
   u_cmul (cmul() below: 255/128 where the GS divides by 128, 255*255/128/128 for a modulated alpha), so that the
   fragment shader's texture function is one multiply (a pixel's work was some twenty instructions, the GS's 0..255
   units scaled in and out: the start screen's layers at the screen's resolution were the GPU's whole frame time).
   Alpha out: 1.0 = the GS's 0x80. The texture coordinates come scaled to the texture already (u_tscale), the box
   too. (On the Vita vitaGL turns this into Cg: avoid Cg's reserved words such as pass/texture/sampler/half/fixed,
   and the names s, t, st that its header #defines; tools/cg/cgcheck.py checks.) */
static const char *k_fs =
    "precision mediump float;\n"
    "varying vec3 v_tc;\n"
    "varying vec4 v_col;\n"
    "varying float v_fog;\n"
    "varying vec4 v_box;\n"
    "uniform sampler2D u_tex;\n"
    "uniform float u_textured;\n"
    "uniform float u_tfx;\n"
    "uniform float u_tcc;\n"
    "uniform float u_ate;\n"
    "uniform float u_atst;\n"
    "uniform float u_aref;\n"
    "uniform float u_fix;\n"
    "uniform vec4 u_fog;\n"
    "void main() {\n"
    "  vec4 c = v_col;\n"
    "  if (u_textured > 0.5) {\n"
    "    vec4 tx = texture2D(u_tex, clamp(v_tc.xy / v_tc.z, v_box.xy, v_box.zw));\n"
    "    if (u_tfx < 0.5) { c.rgb = tx.rgb * v_col.rgb; c.a = u_tcc > 0.5 ? tx.a * v_col.a : v_col.a; }\n"
    "    else if (u_tfx < 1.5) { c.rgb = tx.rgb; c.a = u_tcc > 0.5 ? tx.a * 1.9921875 : v_col.a; }\n"
    "    else if (u_tfx < 2.5) { c.rgb = tx.rgb * v_col.rgb + v_col.a; c.a = (u_tcc > 0.5 ? tx.a + v_col.a : v_col.a) * 1.9921875; }\n"
    "    else { c.rgb = tx.rgb * v_col.rgb + v_col.a; c.a = (u_tcc > 0.5 ? tx.a : v_col.a) * 1.9921875; }\n"
    "  }\n"
    "  if (u_fog.w > 0.5) c.rgb = mix(u_fog.rgb, c.rgb, v_fog);\n"
    "  if (u_ate > 0.5) {\n"
    "    float a = floor(c.a * 128.0 + 0.5);\n"
    "    bool keep = true;\n"
    "    if (u_atst < 0.5) keep = false;\n"
    "    else if (u_atst < 1.5) keep = true;\n"
    "    else if (u_atst < 2.5) keep = a < u_aref;\n"
    "    else if (u_atst < 3.5) keep = a <= u_aref;\n"
    "    else if (u_atst < 4.5) keep = a == u_aref;\n"
    "    else if (u_atst < 5.5) keep = a >= u_aref;\n"
    "    else if (u_atst < 6.5) keep = a > u_aref;\n"
    "    else keep = a != u_aref;\n"
    "    if (!keep) discard;\n"
    "  }\n"
    "  if (u_fix >= 0.0) c.a = u_fix;\n"
    "  gl_FragColor = clamp(c, 0.0, 1.0);\n"
    "}\n";

/* The alpha test (build 192): the GS's alpha (floor(c.a * 128 + 0.5), its 0..255) against AREF by TEST.ATST is a
   test of x = c.a * 128 + 0.5 against an interval: floor(x) in [lo, hi] is x in [lo, hi + 1) (x never lands on an
   integer: the alphas are n / 128, a texture's alpha times 255 / 128), so u_atv = (lo, hi + 1, 1) keeps
   (x - lo) * (hi + 1 - x) >= 0, and NOTEQUAL / NEVER flip it with -1 (gc_atest). The seven-way chain of comparisons
   with the test in a uniform it replaces: 75-84 instructions a pixel by the Vita's compiler (shader sweep, Vita3K),
   now 15-25; the alpha-tested draws were ~30% of a fight's and a field's fragment work by that measure.
   The vertex colour read as half4 (build 193, the Vita, the variants without the alpha test): the iterators hand it
   over at half precision (11 bits: the colours are 8), no conversion in the program and half the registers:
   untextured 4 -> 2 instructions, the fixed-alpha ones 4 -> 3 by the Vita's compiler (with the alpha test it cost
   1-2 more, so not there). The colour's clamp to 1 only (build 192): nothing here is ever below 0 (textures, vertex colours times a positive
   factor, their sums and products, fog's mix with a coefficient in 0..1, interpolated within a triangle), so
   min(c, 1) is clamp(c, 0, 1), an instruction fewer a pixel by the Vita's compiler (5 to 4 for the untextured draws).
   The same for one combination of texture function, alpha source, fog and alpha test (#defines in front): no branches,
   and no discard unless the alpha test is on (on the Vita's GPU a shader with a discard makes every draw that uses
   it a punch-through object, whether it discards or not). The varyings as in the general one (vitaGL pairs them by
   name). */
static const char *k_fs_var =
    "precision mediump float;\n"
    "#if TEX\n"
    "varying vec3 v_tc;\n"
    "#endif\n"
    "#if HALF && !ATE\n"
    "varying half4 v_col;\n"
    "#else\n"
    "varying vec4 v_col;\n"
    "#endif\n"
    "#if FOG\n"
    "varying float v_fog;\n"
    "#endif\n"
    "#if TEX && (BOX == 0 || BOX == 1)\n"
    "varying vec4 v_box;\n"
    "#endif\n"
    "uniform sampler2D u_tex;\n"
    "uniform vec3 u_atv;\n"
    "uniform float u_fix;\n"
    "uniform vec4 u_fog;\n"
    "uniform highp vec2 u_tsz;\n"
    "#if HALF\n"
    "#define CV4 half4\n"
    "#define CV3 half3\n"
    "#define CF half\n"
    "#else\n"
    "#define CV4 vec4\n"
    "#define CV3 vec3\n"
    "#define CF float\n"
    "#endif\n"
    "void main() {\n"
    "  CV4 col = CV4(v_col);\n"
    "#if TEX\n"
    "#if BOX == 1 && SHARP\n"
    "  highp vec2 sp = v_tc.xy * u_tsz;\n"
    "  highp vec2 sc = floor(sp + 0.5);\n"
    "  highp vec2 sfw = max(abs(dFdx(sp)) + abs(dFdy(sp)), vec2(0.001, 0.001));\n"
    "  highp vec2 sq = (sc + clamp((sp - sc) / sfw, -0.5, 0.5)) / u_tsz;\n"
    "  CV4 tx = CV4(texture2D(u_tex, clamp(sq, v_box.xy, v_box.zw)));\n"
    "#elif BOX == 1\n"
    "  CV4 tx = CV4(texture2D(u_tex, clamp(v_tc.xy, v_box.xy, v_box.zw)));\n"
    "#elif BOX == 3\n"
    "  CV4 tx = CV4(texture2D(u_tex, v_tc.xy));\n"
    "#elif BOX == 2 && MIPB\n"
    "  CV4 tx = CV4(texture2D(u_tex, v_tc.xy / v_tc.z, MIPBIAS));\n"
    "#elif BOX == 2\n"
    "  CV4 tx = CV4(texture2D(u_tex, v_tc.xy / v_tc.z));\n"
    "#else\n"
    "  CV4 tx = CV4(texture2D(u_tex, clamp(v_tc.xy / v_tc.z, v_box.xy, v_box.zw)));\n"
    "#endif\n"
    "#if TFX == 0\n"
    "#if TCC\n"
    "  CV4 c = tx * col;\n"
    "#else\n"
    "  CV4 c = CV4(tx.rgb * col.rgb, col.a);\n"
    "#endif\n"
    "#elif TFX == 1\n"
    "#if TCC\n"
    "  CV4 c = CV4(tx.rgb, tx.a * CF(1.9921875));\n"
    "#else\n"
    "  CV4 c = CV4(tx.rgb, col.a);\n"
    "#endif\n"
    "#else\n"
    "  CV4 c;\n"
    "  c.rgb = tx.rgb * col.rgb + col.a;\n"
    "#if TCC && TFX == 2\n"
    "  c.a = (tx.a + col.a) * CF(1.9921875);\n"
    "#elif TCC\n"
    "  c.a = tx.a * CF(1.9921875);\n"
    "#else\n"
    "  c.a = col.a * CF(1.9921875);\n"
    "#endif\n"
    "#endif\n"
    "#else\n"
    "  CV4 c = col;\n"
    "#endif\n"
    "#if FOG\n"
    "  c.rgb = mix(CV3(u_fog.rgb), c.rgb, CF(v_fog));\n"
    "#endif\n"
    "#if ATE\n"
    "  float ax = float(c.a) * 128.0 + 0.5;\n"
    "  if (u_atv.z * (ax - u_atv.x) * (u_atv.y - ax) < 0.0) discard;\n"
    "#endif\n"
    "#if FIX\n"
    "  c.a = CF(u_fix);\n"
    "#endif\n"
    "#if PREMUL\n"
    "  c.rgb *= min(c.a, CF(1.0));\n"
    "#endif\n"
    "  gl_FragColor = vec4(min(c, CF(1.0)));\n"
    "}\n";

static const char *k_blit_vs =
    "attribute vec2 a_pos;\n"
    "attribute vec2 a_uv;\n"
    "varying vec2 v_uv;\n"
    "void main() { gl_Position = vec4(a_pos, 0.0, 1.0); v_uv = a_uv; }\n";
static const char *k_blit_fs =
    "precision mediump float;\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_tex;\n"
    "void main() { gl_FragColor = vec4(texture2D(u_tex, v_uv).rgb, 1.0); }\n";
static const char *k_copy_fs =   /* (a target's picture copied as it is, its alpha too: GsGpu_ReadBack) */
    "precision mediump float;\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_tex;\n"
    "void main() { gl_FragColor = texture2D(u_tex, v_uv); }\n";
/* the picture onto the screen with a colour grade (u_grade: saturation, contrast, brightness, gamma): the game's
   colours were made for a television of its day (more saturated, more contrast than they are on the Vita's screen) */
/* the colour grade on the way to the screen: saturation, then a straight line (contrast, brightness and the black
   point folded into one multiply-add), then gamma only if it is not 1 */
static const char *k_grade_fs =
    "precision mediump float;\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_tex;\n"
    "uniform vec4 u_grade;\n"
    "void main() {\n"
    "  vec3 c = texture2D(u_tex, v_uv).rgb;\n"
    "  float l = dot(c, vec3(0.299, 0.587, 0.114));\n"
    "  c = mix(vec3(l), c, u_grade.x) * u_grade.y + u_grade.z;\n"
    "  gl_FragColor = vec4(pow(clamp(c, 0.0, 1.0), vec3(u_grade.w)), 1.0);\n"
    "}\n";
/* (gamma 1, the default: the grade is linear, a 3 x 4 matrix on (r, g, b, 1): saturation's mix with the luma and the
   straight line folded into three rows, u_r0..u_r2 (grade_rows); 8 instructions a pixel by the Vita's compiler
   against 11 for the mix-and-multiply form it replaces (build 193), on every pixel of every picture) */
static const char *k_grade_lin_fs =
    "precision mediump float;\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_tex;\n"
    "uniform vec4 u_r0;\n"
    "uniform vec4 u_r1;\n"
    "uniform vec4 u_r2;\n"
    "void main() {\n"
    "  vec4 t = vec4(texture2D(u_tex, v_uv).rgb, 1.0);\n"
    "  gl_FragColor = vec4(clamp(vec3(dot(t, u_r0), dot(t, u_r1), dot(t, u_r2)), 0.0, 1.0), 1.0);\n"
    "}\n";

/* (build 209) the game's flip without its draws (IW_FLIP_ELIDE): the deflicker it does (a row and the next averaged)
   in the screen's pass, with the colour grade (u_dv: a GS row in the texture's coordinates), and the same average into
   the displayed buffer when something needs that buffer after all (u_a: the alpha the flip's blended draws leave) */
static const char *k_defl_grade_fs =
    "precision mediump float;\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_tex;\n"
    "uniform vec4 u_r0;\n"
    "uniform vec4 u_r1;\n"
    "uniform vec4 u_r2;\n"
    "uniform float u_dv;\n"
    "void main() {\n"
    "  vec4 t = vec4(0.5 * (texture2D(u_tex, v_uv).rgb + texture2D(u_tex, v_uv + vec2(0.0, u_dv)).rgb), 1.0);\n"
    "  gl_FragColor = vec4(clamp(vec3(dot(t, u_r0), dot(t, u_r1), dot(t, u_r2)), 0.0, 1.0), 1.0);\n"
    "}\n";
static const char *k_defl_fs =
    "precision mediump float;\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_tex;\n"
    "uniform float u_dv;\n"
    "uniform float u_a;\n"
    "void main() {\n"
    "  gl_FragColor = vec4(0.5 * (texture2D(u_tex, v_uv).rgb + texture2D(u_tex, v_uv + vec2(0.0, u_dv)).rgb), u_a);\n"
    "}\n";
static GLuint s_defl_grade_prog, s_defl_prog;
static volatile int s_flip_ok, s_flip_want;   /* (the render thread's, once its programs are made: the programs built; IW_FLIP_ELIDE) */
volatile uint32_t g_flips_elided, g_flips_made;

static volatile const char *s_init_stage = "starting";   /* (where the render thread's set-up is, for the log) */
static GLuint compile(GLenum kind, const char *src) {
    uint64_t t0 = rt_now_us();
    s_init_stage = kind == GL_VERTEX_SHADER ? "compiling a vertex shader" : "compiling a fragment shader";
    GLuint s = glCreateShader(kind);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLenum err = glGetError();
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    rt_log("GPU: %s shader compiled (%d, GL error %x) in %u ms", kind == GL_VERTEX_SHADER ? "vertex" : "fragment", ok,
           (unsigned)err, (unsigned)((rt_now_us() - t0) / 1000));
    if (err == GL_INVALID_OPERATION)
        rt_log("GPU: (on the Vita: the shader compiler did not start; it needs ur0:data/libshacccg.suprx)");
    if (!ok || err) {
        char log[1024] = "";
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        rt_log("GPU: shader does not compile: %s", log);
        static char text[16384];
        text[0] = 0;
        glGetShaderSource(s, sizeof text, NULL, text);
        int ln = 1;
        for (char *p = text; *p; ln++) {
            char *e = strchr(p, '\n');
            if (e) *e = 0;
            if (*p) rt_log("  %3d| %s", ln, p);
            if (!e) break;
            p = e + 1;
        }
        glDeleteShader(s);
        return 0;
    }
    return s;
}

/* ---- The programs as the shader compiler made them, kept on the memory card (ux0:data/iw/shaders, one file a
   program, named by a hash of its sources): each takes the compiler half a second or more, a stall the first time a
   draw wants it (the start screen's first picture waited for three) and some seconds at every start. Loaded again
   with glProgramBinary. IW_SHADER_CACHE=0: not. ---- */
#ifdef PLATFORM_VITA
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
static int s_pcache = -1;
static uint64_t prog_key(const char *vs, const char *fs, int blit) {
    uint64_t h = 1469598103934665603ull ^ (uint64_t)blit ^ 0x6977736831ull;   /* (and a version: change it to drop them all) */
    for (const char *p = vs; *p; p++) h = (h ^ (uint8_t)*p) * 1099511628211ull;
    h = (h ^ 0xFF) * 1099511628211ull;
    for (const char *p = fs; *p; p++) h = (h ^ (uint8_t)*p) * 1099511628211ull;
    return h;
}
static GLuint prog_load(uint64_t key) {
    char path[96];
    snprintf(path, sizeof path, "ux0:data/iw/shaders/%016llx.bin", (unsigned long long)key);
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) {
        /* (the ones packed with the build: app0:shaders, the programs a test run made on the Vita, so that a new
           install starts with none to compile; a file there that will not load is left alone, compiled again) */
        snprintf(path, sizeof path, "app0:shaders/%016llx.bin", (unsigned long long)key);
        fd = sceIoOpen(path, SCE_O_RDONLY, 0);
        if (fd < 0)
            return 0;
    }
    int len = (int)sceIoLseek(fd, 0, SCE_SEEK_END);
    sceIoLseek(fd, 0, SCE_SEEK_SET);
    void *buf = len > 64 && len < (1 << 20) ? malloc((size_t)len) : NULL;
    int got = buf ? sceIoRead(fd, buf, (SceSize)len) : -1;
    sceIoClose(fd);
    if (got != len) {
        free(buf);
        return 0;
    }
    GLuint p = glCreateProgram();
    glProgramBinary(p, 0, buf, len);
    free(buf);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        glDeleteProgram(p);
        if (path[0] == 'u')
            sceIoRemove(path);
        return 0;
    }
    return p;
}
static void prog_save(GLuint p, uint64_t key) {
    GLint len = 0;
    glGetProgramiv(p, GL_PROGRAM_BINARY_LENGTH, &len);
    if (len <= 64 || len > (1 << 20))
        return;
    void *buf = malloc((size_t)len + 4096);
    if (!buf)
        return;
    GLsizei got = 0;
    GLenum fmt = 0;
    glGetProgramBinary(p, len + 4096, &got, &fmt, buf);
    if (got > 64) {
        sceIoMkdir("ux0:data/iw/shaders", 0777);
        char path[96], tmp[100];
        snprintf(path, sizeof path, "ux0:data/iw/shaders/%016llx.bin", (unsigned long long)key);
        snprintf(tmp, sizeof tmp, "%s.tmp", path);
        SceUID fd = sceIoOpen(tmp, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
        if (fd >= 0) {
            int w = sceIoWrite(fd, buf, (SceSize)got);
            sceIoClose(fd);
            if (w == got)
                sceIoRename(tmp, path);
            else
                sceIoRemove(tmp);
        }
    }
    free(buf);
}
#endif
static GLuint program_compile(const char *vs, const char *fs, int blit);
static GLuint program(const char *vs, const char *fs, int blit) {
#ifdef PLATFORM_VITA
    if (s_pcache < 0)
        s_pcache = !(getenv("IW_SHADER_CACHE") && atoi(getenv("IW_SHADER_CACHE")) == 0);
    uint64_t key = s_pcache ? prog_key(vs, fs, blit) : 0;
    if (s_pcache) {
        uint64_t t0 = rt_now_us();
        GLuint p = prog_load(key);
        if (p) {
            static unsigned n;
            if (n++ < 3 || n % 16 == 0)
                rt_log("GPU: program %016llx from the memory card in %u ms (%u so far)", (unsigned long long)key, (unsigned)((rt_now_us() - t0) / 1000), n);
            return p;
        }
    }
    GLuint p = program_compile(vs, fs, blit);
    if (p && s_pcache)
        prog_save(p, key);
    return p;
#else
    return program_compile(vs, fs, blit);
#endif
}
static GLuint program_compile(const char *vs, const char *fs, int blit) {
    GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
    if (!v || !f)
        return 0;   /* (vitaGL would crash linking a shader that did not compile) */
    GLuint p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    if (blit) {
        glBindAttribLocation(p, 0, "a_pos");
        glBindAttribLocation(p, 1, "a_uv");
    } else {
        glBindAttribLocation(p, 0, "a_pos");
        glBindAttribLocation(p, 1, "a_tc");
        glBindAttribLocation(p, 2, "a_col");
        glBindAttribLocation(p, 3, "a_fog");
        glBindAttribLocation(p, 4, "a_box");
    }
    s_init_stage = "linking a program";
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    rt_log("GPU: program linked (%d)", ok);
    if (!ok) {
        char log[1024] = "";
        glGetProgramInfoLog(p, sizeof log, NULL, log);
        rt_log("GPU: program does not link: %s", log);
        return 0;
    }
    return p;
}

typedef struct RTgt {
    uint32_t fbp;
    int used;
    GLuint tex, fbo, depth;
    int w, h;          /* in GS pixels */
    int pw, ph;        /* its GL texture's size: times the resolution scale */
    uint32_t vrows;    /* the GS rows its scenes cover (0: all; target_region) */
    uint32_t last;
    uint32_t param;   /* texture parameters last set on its texture (draw_list) */
} RTgt;
static RTgt s_rt[TARGETS];

/* The resolution the targets are drawn at: the game draws 512 x 448 pictures (the PS2's TV stretched them); here
   every target is that many times bigger in GL pixels, so that a picture comes out at the screen's own 960 x 544 and
   goes up without being stretched (one filter instead of two, and edges, text and textures drawn at the screen's
   resolution). Positions are in GS pixels mapped to -1..1 by the target's GS size, texture coordinates are
   normalised: only the GL sizes, viewports, scissors and the CPU's writes into targets see the scale.
   IW_RES=1: the PS2's resolution (as before); IW_RES=x: x times; default: the screen's (1.875 x 1.214). */
int ux_res_pct(void);   /* (ux.c: Vita Settings > Resolution, build 258) */
static void res_init(void) {
    if (s_rsx > 0.0f)
        return;
    const char *e = getenv("IW_RES");
    float f = e ? (float)atof(e) : 0.0f;
    if (f > 0.25f && f <= 4.0f) {
        s_rsx = s_rsy = f;
    } else {   /* (build 258: Vita Settings > Resolution, 100 / 90 / 80 / 70% of the screen's, read here once) */
        float p = (float)ux_res_pct() / 100.0f;
        if (!(p >= 0.5f && p <= 1.0f)) p = 1.0f;
        s_rsx = 960.0f / 512.0f * p;
        s_rsy = 544.0f / 448.0f * p;
    }
    rt_log("GPU: targets drawn at %.3f x %.3f the PS2's resolution%s", s_rsx, s_rsy, e ? " (IW_RES)" : " (the screen's)");
}
static inline int rsx(int x) { return (int)((float)x * s_rsx + 0.5f); }
static inline int rsy(int y) { return (int)((float)y * s_rsy + 0.5f); }

/* A target is GS memory's 1024 rows deep, its pictures 448: the GPU's scenes cover only the rows the draws into it
   reach (their scissors, rounded up to 32), not the whole surface: the tiles below are neither drawn nor loaded and
   stored at each scene (vitagl-iw.patch's vglFramebufferValidRegion; it grows when a draw reaches further, a new
   scene then). IW_VALID_REGION=0: all of it. */
#ifdef PLATFORM_VITA
void vglFramebufferValidRegion(GLuint fb, GLint w, GLint h);
void vglFramebufferDepthMode(GLuint fb, GLboolean load, GLboolean store);
#endif
static void target_region(RTgt *t, int sy1) {
    static int on = -1;
    if (on < 0)
        on = !(getenv("IW_VALID_REGION") && atoi(getenv("IW_VALID_REGION")) == 0);
    uint32_t rows = sy1 < 0 ? 1u : (uint32_t)sy1 + 1;
    rows = (rows + 31) & ~31u;
    if (rows > TGT_H) rows = TGT_H;
    if (!on || rows <= t->vrows)
        return;
    t->vrows = rows;
    int ph = rsy((int)rows);
    ph = ph > t->ph ? t->ph : ph;
#ifdef PLATFORM_VITA
    vglFramebufferValidRegion(t->fbo, t->pw, ph);
#endif
    rt_log("GPU: target %03x: scenes cover its first %u rows (%d)", t->fbp, rows, ph);
}
static uint32_t s_rframe;

void GsGpu_MemInfo(char *buf, int n);
static RTgt *rtarget(uint32_t fbp, uint32_t fbw, int create) {
    if (create && fbw > TGT_FBW_MAX) {   /* (state_for has these already) */
        fbp = TGT_JUNK;
        fbw = 1;
    }
    int w = target_width(fbw);
    for (int i = 0; i < TARGETS; i++)
        if (s_rt[i].used && s_rt[i].fbp == fbp) {
            if (w > s_rt[i].w && create) {
                /* wider than before: make it again (the content is lost; rare) */
                glDeleteFramebuffers(1, &s_rt[i].fbo);
                glDeleteTextures(1, &s_rt[i].tex);
                glDeleteRenderbuffers(1, &s_rt[i].depth);
                s_rt[i].used = 0;
                break;
            }
            s_rt[i].last = s_rframe;
            return &s_rt[i];
        }
    if (!create)
        return NULL;
    int k = -1;
    for (int i = 0; i < TARGETS; i++)
        if (!s_rt[i].used) { k = i; break; }
    if (k < 0) {
        k = 0;
        for (int i = 1; i < TARGETS; i++)
            if (s_rt[i].last < s_rt[k].last) k = i;
        glDeleteFramebuffers(1, &s_rt[k].fbo);
        glDeleteTextures(1, &s_rt[k].tex);
        glDeleteRenderbuffers(1, &s_rt[k].depth);
    }
    RTgt *t = &s_rt[k];
    memset(t, 0, sizeof *t);
    t->used = 1;
    t->fbp = fbp;
    t->w = w;
    t->h = TGT_H;
    res_init();
    t->pw = rsx(t->w);
    t->ph = rsy(t->h);
    t->last = s_rframe;
    glGetError();
    glGenTextures(1, &t->tex);
    glBindTexture(GL_TEXTURE_2D, t->tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, t->pw, t->ph, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenRenderbuffers(1, &t->depth);
    glBindRenderbuffer(GL_RENDERBUFFER, t->depth);
#if defined(PLATFORM_VITA)
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, t->pw, t->ph);
#elif defined(GL_DEPTH_COMPONENT24_OES)
    {   /* IW_DEPTH_F32=1 (PC): a float depth buffer as the Vita's (vitaGL's DF32M), which keeps the fractions
           the 24-bit one rounds away: the Vita's depth ties seen here (zlead_init) */
        static int f32 = -1;
        if (f32 < 0) f32 = getenv("IW_DEPTH_F32") && atoi(getenv("IW_DEPTH_F32")) != 0;
        glGetError();
        glRenderbufferStorage(GL_RENDERBUFFER, f32 ? 0x8CAC /* GL_DEPTH_COMPONENT32F */ : GL_DEPTH_COMPONENT24_OES, t->pw, t->ph);
        if (f32 && glGetError() != GL_NO_ERROR) {
            rt_log("GPU: no float depth here (IW_DEPTH_F32): 24-bit");
            f32 = 0;
            glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24_OES, t->pw, t->ph);
        }
    }
#else
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, t->pw, t->ph);
#endif
    glGenFramebuffers(1, &t->fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->tex, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, t->depth);
    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER), ge = glGetError();
    if (st != GL_FRAMEBUFFER_COMPLETE || ge != GL_NO_ERROR) {   /* (build 259: with the GPU's memory left) */
        char mi[160];
        GsGpu_MemInfo(mi, (int)sizeof mi);
        rt_log("GPU: render target %03x (%dx%d) incomplete: %x, GL error %x%s", fbp, t->pw, t->ph, st, ge, mi);
    }
    glViewport(0, 0, t->pw, t->ph);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_TRUE);
    glClearColor(0, 0, 0, 0);
    glClearDepthf(zclear_value(0.0f));
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    rt_log("GPU: render target %03x, %dx%d (%dx%d drawn)", fbp, t->w, t->h, t->pw, t->ph);
    return t;
}

static GLenum wrap_mode(int m) { return (m == 1 || m == 2) ? GL_CLAMP_TO_EDGE : GL_REPEAT; }

/* ---- GL state as last set by draw_list: calls that would not change anything are not made (vitaGL's calls cost
   on the Vita's CPU, and the game changes its draw state every few primitives). Reset at the start of each list:
   other code (targets, the picture) sets state behind its back. ---- */
static struct {
    int scissor_on, blend_on, depth_on, cull_on;
    GLint sc[4];
    GLenum beq, beqa, bsf, bdf, bsa, bda, dfunc;
    int dmask, cmask;
    GLuint tex;
} G;

/* the programs: the general one and the variants (made when first wanted; one that does not build is not tried
   again and the general one stands in), each with its uniforms' locations and the values last given them */
enum { U_TEXTURED, U_TSCALE, U_TFX, U_TCC, U_ATE, U_ATST, U_AREF, U_FIX, U_FOG, U_XY, U_OFS, U_HV, U_TEX, U_CMUL, U_TSZ, U_ATV,
       U_M0, U_M1, U_M2, U_M3, U_L0, U_NK, U_NC, U_NFOG, U_L1, U_L2, U_L3, NU };
static const char *const k_unames[NU] = {"u_textured", "u_tscale", "u_tfx", "u_tcc", "u_ate", "u_atst", "u_aref",
                                         "u_fix", "u_fog", "u_xy", "u_ofs", "u_hv", "u_tex", "u_cmul", "u_tsz", "u_atv",
                                         "u_m0", "u_m1", "u_m2", "u_m3", "u_l0", "u_nk", "u_nc", "u_nfog", "u_l1", "u_l2", "u_l3"};
typedef struct Prog { GLuint p; int st; GLint loc[NU]; float u[NU][4]; } Prog;
/* PV_BOX1: every vertex of the draw has its box (2D, q 1: the coordinates clamped, not divided); PV_BOX2: none has
   (divided, not clamped); neither: some have (both, as the general one) */
/* (both bits, PV_BOX3: q 1 everywhere and no box: the coordinates as they come, a read the GPU starts itself);
   PV_FIX: the alpha a fixed value (ALPHA.C 2); PV_SHARP: a 2D draw's nearest texels read sharp (sharp_2d) */
enum { PV_TEX = 1, PV_TFX = 2, PV_TCC = 8, PV_FOG = 16, PV_ATE = 32, PV_BOX1 = 64, PV_BOX2 = 128, PV_BOX3 = 192, PV_FIX = 256, PV_PREMUL = 512, PV_SHARP = 1024, NPV = 2048 };
static int s_fs_half = -1, s_fs_box = -1;   /* IW_FS_HALF=1: colours in half precision; IW_FS_BOX=0: no box variants */
static Prog s_uber, s_var[NPV];
static Prog *s_curp;
volatile uint32_t g_rt_prog_switches;
static GLuint program(const char *vs, const char *fs, int blit);
static void prog_setup(Prog *P, GLuint p) {
    P->p = p;
    P->st = p ? 1 : -1;
    if (!p)
        return;
    for (int k = 0; k < NU; k++)
        P->loc[k] = glGetUniformLocation(p, k_unames[k]);
    glUseProgram(p);
    if (P->loc[U_TEX] != -1)
        glUniform1i(P->loc[U_TEX], 0);
    memset(P->u, 0xFF, sizeof P->u);
    s_curp = NULL;
}
/* The 3D draws' textures read from mipmaps a level sharper than the GPU would pick (a LOD bias of -1, IW_MIP_BIAS):
   the textures were made to be seen with no mipmaps, and with the GPU's own choice the far cliffs, mountains and
   ground went soft next to the PS2's picture; a level sharper keeps their detail and still takes most of the
   shimmer away. (No effect on textures without mipmaps.) */
static float mip_bias(void) {
    static float b = 1.0f;
    if (b > 0.5f) b = getenv("IW_MIP_BIAS") ? (float)atof(getenv("IW_MIP_BIAS")) : -1.0f;
    if (b > 0.0f) b = 0.0f;
    return b;
}
#ifdef PLATFORM_VITA
static const char k_deriv_ext[] = "";   /* (vitaGL's translator drops #extension and has dFdx / dFdy) */
#else
static const char k_deriv_ext[] = "#extension GL_OES_standard_derivatives : enable\n";
#endif
/* the vertex program for a variant (key -1: the general program's, every varying) */
static const char *vs_for(int key) {
    static char vsrc[2560];
    int tex = key < 0 || (key & PV_TEX), fog = key < 0 || (key & PV_FOG);
    int box = (key & PV_BOX3) == PV_BOX3 ? 3 : key & PV_BOX1 ? 1 : key & PV_BOX2 ? 2 : 0;
    snprintf(vsrc, sizeof vsrc, "#define VTEX %d\n#define VFOG %d\n#define VBOX %d\n%s", tex ? 1 : 0, fog ? 1 : 0,
             key < 0 || (tex && (box == 0 || box == 1)) ? 1 : 0, k_vs);
    return vsrc;
}
static Prog *prog_for(int key);
static const char *fs_src_for(int key);
/* a native kind's program for a draw state (made when first wanted, kept in a small table: the native draws use a few
   states), or NULL: it does not build (the op then drawn as its kind's vertices could not be: not drawn) */
static struct { int key, nk; Prog P; } s_nvp[96];
static int s_nnvp;
static Prog *prog_for_nat(int nk, int key) {
    Prog *gen = prog_for(key);   /* (the fragment program variant as the hv draws': the same key's rules applied) */
    if (gen == &s_uber)
        key = -1;
    else
        key = (int)(gen - s_var);
    for (int i = 0; i < s_nnvp; i++)
        if (s_nvp[i].key == key && s_nvp[i].nk == nk)
            return s_nvp[i].P.st > 0 ? &s_nvp[i].P : NULL;
    if (s_nnvp == (int)(sizeof s_nvp / sizeof s_nvp[0]))
        return NULL;
    static char vsrc[4096];
    int tex = key < 0 || (key & PV_TEX), fog = key < 0 || (key & PV_FOG);
    int box = key < 0 ? 0 : (key & PV_BOX3) == PV_BOX3 ? 3 : key & PV_BOX1 ? 1 : key & PV_BOX2 ? 2 : 0;
    /* (IW_NV_ZJIT=x, a test: each native vertex's w times 1 + x * a number in -0.5..0.5 of its own, x scaled and
       signed by its program (the kind and whether it reads a texture: the Vita's compiler may round each program's
       sums its own way; the shader's text kept, the bank's keys with it; x, y and z / w move with w): the Vita's
       GPU's rounding, which the PC's GL does not have, so that the fights' passes over each other tie as on the
       Vita; with a float depth buffer, IW_DEPTH_F32=1, as the PC's 24-bit one rounds the ulps away) */
    char zjit[48] = "";
    if (getenv("IW_NV_ZJIT"))
        snprintf(zjit, sizeof zjit, "#define ZJIT %.3e\n", atof(getenv("IW_NV_ZJIT")) * (((nk * 2 + (tex ? 1 : 0)) & 1) ? -1.0 : 1.0) * (1.0 + 0.37 * nk));
    snprintf(vsrc, sizeof vsrc, "%s#define VTEX %d\n#define VFOG %d\n#define VBOX %d\n#define NATK %d\n%s", zjit, tex ? 1 : 0, fog ? 1 : 0,
             key < 0 || (tex && (box == 0 || box == 1)) ? 1 : 0, nk, k_vs_nat);
    int i = s_nnvp++;
    s_nvp[i].key = key;
    s_nvp[i].nk = nk;
    uint64_t t0 = rt_now_us();
    prog_setup(&s_nvp[i].P, program(vsrc, key < 0 ? k_fs : fs_src_for(key), 0));
    rt_log("GPU: native vertex program %d with fragment program %03x %s in %u ms", nk, key & 0xFFF, s_nvp[i].P.st > 0 ? "made" : "does not build",
           (unsigned)((rt_now_us() - t0) / 1000));
    return s_nvp[i].P.st > 0 ? &s_nvp[i].P : NULL;
}
/* the fragment program's source for a variant */
static const char *fs_src_for(int key) {
    static char src[4096];
    int box = (key & PV_BOX3) == PV_BOX3 ? 3 : key & PV_BOX1 ? 1 : key & PV_BOX2 ? 2 : 0;
    snprintf(src, sizeof src, "%s#define TEX %d\n#define TFX %d\n#define TCC %d\n#define FOG %d\n#define ATE %d\n#define BOX %d\n#define HALF %d\n#define FIX %d\n#define PREMUL %d\n#define SHARP %d\n#define MIPB %d\n#define MIPBIAS %.2f\n%s",
             key & PV_SHARP ? k_deriv_ext : "",
             key & PV_TEX ? 1 : 0, (key / PV_TFX) & 3, key & PV_TCC ? 1 : 0, key & PV_FOG ? 1 : 0, key & PV_ATE ? 1 : 0, box,
             s_fs_half > 0, key & PV_FIX ? 1 : 0, key & PV_PREMUL ? 1 : 0, key & PV_SHARP ? 1 : 0, mip_bias() != 0.0f, mip_bias(), k_fs_var);
    return src;
}
/* the program for a draw state: its variant, or the general one */
static Prog *prog_for(int key) {
    static int uber = -1;
    if (uber < 0) {
        uber = getenv("IW_GPU_UBER") != NULL;   /* (the general program for everything, to compare) */
        if (uber) rt_log("GPU: the general fragment program for every draw (IW_GPU_UBER)");
    }
    if (uber)
        return &s_uber;
    if (s_fs_half < 0) {
        s_fs_half = getenv("IW_FS_HALF") ? atoi(getenv("IW_FS_HALF")) != 0 :
#ifdef PLATFORM_VITA
            1;
#else
            0;   /* half4 is vitaGL's; desktop GLSL has none */
#endif   /* (r65c: the start screen's draws 5% quicker) */
        s_fs_box = getenv("IW_FS_BOX") ? atoi(getenv("IW_FS_BOX")) != 0 : 1;
        rt_log("GPU: fragment programs: colours in %s precision, %s", s_fs_half ? "half" : "full",
               s_fs_box ? "2D draws' coordinates clamped without a division, 3D draws' divided without a clamp" : "every draw's coordinates divided and clamped");
    }
    if (!s_fs_box)
        key &= ~(PV_BOX1 | PV_BOX2);
    Prog *P = &s_var[key];
    if (P->st == 0) {
        uint64_t t0 = rt_now_us();
        int box = (key & PV_BOX3) == PV_BOX3 ? 3 : key & PV_BOX1 ? 1 : key & PV_BOX2 ? 2 : 0;
        prog_setup(P, program(vs_for(key), fs_src_for(key), 0));
        rt_log("GPU: fragment program variant %03x (texture %d, function %d, alpha %d, fog %d, alpha test %d, box %d%s%s%s) %s in %u ms", key,
               key & PV_TEX ? 1 : 0, (key / PV_TFX) & 3, key & PV_TCC ? 1 : 0, key & PV_FOG ? 1 : 0, key & PV_ATE ? 1 : 0, box,
               key & PV_FIX ? ", fixed alpha" : key & PV_PREMUL ? ", colour times alpha" : "", key & PV_SHARP ? ", sharp" : "", s_fs_half > 0 ? ", half" : "", P->st > 0 ? "made" : "does not build: the general one instead",
               (unsigned)((rt_now_us() - t0) / 1000));
        if (P->st <= 0 && (key & PV_SHARP))   /* (a sharp variant that does not build: the nearest one) */
            return prog_for(key & ~PV_SHARP);
        if (P->st <= 0 && (key & (PV_BOX1 | PV_BOX2)))   /* (a box variant that does not build: the plain one) */
            return prog_for(key & ~(PV_BOX1 | PV_BOX2));
    }
    return P->st > 0 ? P : &s_uber;
}
static void use_prog(Prog *P) {
    if (s_curp != P) {
        s_curp = P;
        glUseProgram(P->p);
        g_rt_prog_switches++;
    }
}
static uint32_t s_slot_param[SLOTS];   /* texture parameters set on each slot's texture (0: unknown) */
static uint16_t s_slot_wh[SLOTS][2];    /* (render thread: each slot's texture's size, as last uploaded) */
static uint8_t s_slot_mip[SLOTS];       /* (render thread: its texture has mipmaps, mip_3d) */
volatile uint32_t g_rt_mips;

/* Mipmaps for the 3D draws' textures (build 167): the game asks for none (TEX1.MXL 0 everywhere), so the PS2 reads
   the full picture at any distance; the ground's grass, the cliffs and the buildings far off or at a grazing angle
   shimmered and crawled as the camera moved (the Vita draws at 1.9 x the PS2's width, but the textures are minified
   all the same). A texture first decoded for a homogeneous (3D) draw, 16x16 or bigger, gets its mipmaps when it is
   uploaded (vitaGL: the GPU's transfer engine halves it level by level), and the 3D draws that filter it bilinearly
   and have no alpha test (leaves and fences, cut out by their alpha, would thin out in the distance) read it from
   its nearest level (a level sharper than the GPU's choice: mip_bias), bilinearly; 2D draws of the same texture
   still read its full picture. A minified texture read from its smaller levels is also kinder to the GPU's texture
   cache (r152a's samples: the GPU busy 36-52 ms a fight picture). IW_MIP=0: none; 1: trilinear (two reads a
   pixel); 2: the nearest level (the default). IW_AB=mip: not read from them by turns. */
static float mip_bias(void);
/* (a homogeneous draw of this state reads its texture's mipmaps: the draw's texture filter, want & 64, below. Not a
   blended one (IW_MIP_BLEND=1: as well): the effects (beams, auras, flashes: additive sprites of a 64x64 or 128x64
   picture over up to 13 screens in one draw, the GPU's 50-60 ms lists) are mostly magnified, where the mipmaps
   change nothing, and as the PS2 drew them (it has none) where they are not; without them their read is one the GPU
   starts itself (PV_BOX3, hv_qw1_on), not the LOD-biased one the program computes) */
static int hv_mip_sampled(const DState *d) {
    extern volatile uint32_t g_ab_mask2;
    static int blend = -1;
    if (blend < 0) blend = getenv("IW_MIP_BLEND") && atoi(getenv("IW_MIP_BLEND")) != 0;
    int ate_eff = d->ate && d->atst != 1 && !(d->afail != 0 && d->atst == 0);
    return d->tex >= 0 && d->linear && s_slot_mip[d->tex] && !ate_eff && (blend || !d->abe) && !(g_ab_mask2 & (1u << 19));
}
volatile uint32_t g_rt_qw1;   /* (homogeneous draws read without the division: the render line) */
volatile uint32_t g_rt_nat_draws;   /* (native draws: the render line) */
static int hv_qw1_on(void) {
    static int on = -1;
    if (on < 0) on = !(getenv("IW_HV_QW1") && atoi(getenv("IW_HV_QW1")) == 0);
    extern volatile uint32_t g_ab_mask2;
    return on && !(g_ab_mask2 & (1u << 24));   /* (IW_AB=qw1) */
}
/* The depth of a 3D draw's pass over geometry drawn before (builds 214, 215): the fights draw much of a picture again
   over itself with ZTST GEQUAL, and the PS2's VU programs give every pass the same integer Z. Each fighter's body
   part (IW_OPS_DUMP, dq3's replay): its colours (native kind 1, depth written), the cel shading over them (kind 2,
   DATE, blended, depth written), later the outline (kind 5, the back faces pushed out), a blended pass of kind 1
   untextured over the whole body (depth written), the highlights (no depth written); a few batches of each pass
   the native path does not take, made by the CPU (hv 1). Each player's shadow: the ground pieces drawn again with
   the shadow map (the fast path: the CPU's arithmetic; DATE) over the ground (the stage's native kind 3: the
   GPU's). The Vita's GPU rounds the vertex programs' sums otherwise than the CPU does, and each program (kind,
   texture or not) maybe its own way (a fused multiply-add, an ulp here and there), so a pass over another side's
   or another program's ties or falls a hair behind: the shadows came and went and the fighters flickered as they
   and the camera moved (r213a / d, from build 207's native draws; the PC's GL rounds as its CPU does, every
   program alike, so it never showed there). Each pass is drawn a step nearer than the one it goes over, by its
   layer: the colours 0, the DATE passes (cel shading, shadows) 2 steps, the other blended ones 4, those that write
   no depth 6, the fast path's (the CPU's vertices) 1 more than the GPU's of their layer. The step: IW_ZBIAS
   millionths of the GL's depth range -1..1 (default 2: some 17 of the GS's 24-bit Z units, ~30 of the float steps
   the GPU's z / w takes near -1, where a perspective's depth puts most of a fight's scene; the GPU's and the CPU's
   differ by a few), that much at the far end and less towards the near one, nothing at it (z + eb (1 - z) / 2:
   nothing pushed out past the near plane, folded into u_ofs's scale and offset), on the GEQUAL draws only
   (GREATER keeps its strictness, ALWAYS has none to win). It also brings back what the PS2 shows and the float
   depth did not, on the PC as well: its Z an integer at each vertex, a pass a fraction of a unit behind the one
   under it ties there and is drawn (dq3 against the GS reference's picture: the red trim of Goku's boots, the
   highlights on Trunks' arm and legs, the outlines kept). The PC's replay (dq3, 58 pictures, a float depth buffer:
   IW_DEPTH_F32=1) with each native vertex's w jittered by up to 2e-7, by program (IW_NV_ZJIT=4e-7): 0.57% of the
   pixels changed without the steps (up to 1.6% a picture: the flicker), 0.54% with 214c's first steps (the fast
   path's 1, no depth written 2 more: the shadows held, the fighters did not; r214d), 0.005% with the layers.
   IW_ZBIAS=0: none; IW_ZLAYER=0: 214c's first steps; IW_AB=zbias: not by turns. */
/* The depth's mapping (build 216): the GS's Z / its range (d, 0..1) in the depth buffer as it was, but carried
   through the clip space as itself (z / w = d, the viewport's depth transform the identity: vitaGL's glDepthRangef
   -1..1, unclamped; the PC's GL_EXT_clip_control, 0..1) instead of as 2 d - 1 (the GL's usual -1..1, the viewport
   halving it back). A perspective's depth puts a fight's whole scene at d under 0.01 (the Plains: the stage from
   0.00007, the fighters ~0.005, IW_OPS_DUMP's z), and 2 d - 1 carried it as floats near -1: steps of 6e-8 there,
   ~0.03% of the far hills' d, the GPU's and the CPU's passes over each other a step apart by turns (the flicker,
   zbias), and zbias's steps had to be absolute, 2e-6 of -1..1: 1% of the far hills' d a step, so that 215's
   layers drew the sky's haze over the far mountains and hills (r215a: "the background's hills blink in and out";
   the PC, IW_TWICE=25,zbias with a float depth buffer: 7000-14000 pixels a picture changed, the mountains behind
   the dome house gone). Carried as itself d keeps the float's 24 bits of its own (a step 6e-8 of d, wherever),
   and zbias's steps are 4 millionths of d (IW_ZBIAS in millionths: a mismatch of a few float steps at each vertex
   and the edges' fraction of a pixel covered) and one of the GS's Z units (IW_ZUNITS: the fights' 24-bit Z, 6e-8
   of d; the PS2's own tie, its Z an integer at each vertex). The PC (a float depth buffer): the steps change a
   fight's picture by a median 51 pixels (IW_TWICE=25,zbias, the Plains, 398 lists: scattered edges; 215's 7000 to
   14000, the far hills), and dq3's replay with the GPU's rounding emulated (IW_NV_ZJIT=4e-7 by program) changes
   0.003% of the pixels with them, 0.47% without. Depth clears: vitaGL draws them through the viewport (its value
   v as 2 v - 1), so the value given it is (v + 1) / 2 (the targets' clears; the screen's own takes no depth).
   IW_ZDIRECT=0: 2 d - 1 as before (zbias's absolute steps, 2 millionths of -1..1). */
static int s_zdirect;
static void zmap_init(void) {
    const char *e = getenv("IW_ZDIRECT");
    int want = !e || atoi(e) != 0;
#ifdef PLATFORM_VITA
    if (want) {
        glDepthRangef(-1.0f, 1.0f);
        s_zdirect = 1;
    }
#else
    if (want) {
        const char *ext = (const char *)glGetString(GL_EXTENSIONS);
        void (*cc)(GLenum, GLenum) = ext && strstr(ext, "GL_EXT_clip_control") ? (void (*)(GLenum, GLenum))plat_gl_proc("glClipControlEXT") : NULL;
        if (cc) {
            cc(0x8CA1 /* GL_LOWER_LEFT_EXT */, 0x935F /* GL_ZERO_TO_ONE_EXT */);
            s_zdirect = 1;
        }
    }
#endif
    rt_log("GPU: depth carried %s (IW_ZDIRECT)", s_zdirect ? "as the GS's Z / its range itself, the viewport's depth the identity" :
           want ? "as 2 d - 1 (no GL_EXT_clip_control)" : "as 2 d - 1 (IW_ZDIRECT=0)");
}
/* (a depth clear's value as vitaGL's clear needs it) */
static float zclear_value(float v) {
#ifdef PLATFORM_VITA
    if (s_zdirect)
        return (v + 1.0f) * 0.5f;
#endif
    return v;
}
/* (zbias: the steps a draw is drawn nearer by, as above; zofs: its depth's scale and offset, u_ofs.z / .w) */
static float s_zb_step = -1.0f, s_zb_units;
static int s_zb_layered = 1;
static int zbias(const Op *o, const DState *d) {
    if (s_zb_step < 0.0f) {
        s_zb_step = getenv("IW_ZBIAS") ? (float)atof(getenv("IW_ZBIAS")) * 1e-6f : s_zdirect ? 4e-6f : 2e-6f;
        if (s_zb_step < 0.0f) s_zb_step = 0.0f;
        s_zb_units = !s_zdirect ? 0.0f : getenv("IW_ZUNITS") ? (float)atof(getenv("IW_ZUNITS")) : 1.0f;
        s_zb_layered = !getenv("IW_ZLAYER") || atoi(getenv("IW_ZLAYER")) != 0;
        if (s_zdirect)
            rt_log("GPU: passes over earlier 3D drawn nearer by steps of %.1f millionths of the depth and %.2f of the GS's Z units: the fast path's 1, %s (IW_ZBIAS, IW_ZUNITS, IW_ZLAYER)",
                   s_zb_step * 1e6f, s_zb_units, s_zb_layered ? "DATE 2, blended 4, no depth written 6 more" : "no depth written 2 more (build 214's first)");
        else
            rt_log("GPU: passes over earlier 3D drawn nearer by steps of %.1f millionths of -1..1: the fast path's 1, %s (IW_ZBIAS, IW_ZLAYER)",
                   s_zb_step * 1e6f, s_zb_layered ? "DATE 2, blended 4, no depth written 6 more" : "no depth written 2 more (build 214's first)");
    }
    extern volatile uint32_t g_ab_mask3;
    if (d->ztst != 2 || (s_zb_step == 0.0f && s_zb_units == 0.0f) || (g_ab_mask3 & (1u << 10)))
        return 0;
#ifdef IW_PC_DEBUG
    if (s_twice_off == 7)
        return 0;
#endif
    int layer = !s_zb_layered ? (d->zmsk ? 1 : 0) : d->zmsk ? 3 : d->date ? 1 : d->abe ? 2 : 0;
    return (o->hv < 3 ? 1 : 0) + 2 * layer;
}
static void zofs(const Op *o, const DState *d, float *zsc, float *zof) {
    int n = zbias(o, d);
    if (s_zdirect) {   /* (z / w = d (1 + n r) + n u: zmap_init; u the GS's Z unit, zs / 2 its depth scale times 1 or 16, XYZ2's fraction) */
        int ex;
        frexpf(o->zs * 0.5f, &ex);   /* (2^-32, -24, -16 a unit; 2^-28, -20, -12 sixteen) */
        float unit = (ex - 1) % 8 == 0 ? o->zs * 0.5f : o->zs * 0.5f / 16.0f;
        *zsc = o->zs * 0.5f * (1.0f + (float)n * s_zb_step);
        *zof = -(float)n * s_zb_units * unit;
    } else {   /* (z' = z + eb (1 - z) / 2 in -1..1: eb at the far end, nothing at the near one, never past it) */
        float eb = (float)n * s_zb_step;
        *zsc = o->zs * (1.0f - 0.5f * eb);
        *zof = 1.0f - eb;
    }
}
static int mip_3d(void) {
    static int m = -1;
    if (m < 0) {
        m = getenv("IW_MIP") ? atoi(getenv("IW_MIP")) : 2;
        rt_log("GPU: 3D textures %s, LOD bias %.2f", m == 0 ? "without mipmaps (IW_MIP=0)" : m == 2 ? "mipmapped, read from the nearest level (IW_MIP=1: trilinearly, 0: none)" : "mipmapped, read trilinearly (IW_MIP=1)", mip_bias());
    }
    return m;
}

/* Upscaled 2D read sharp (build 167): the game's 2D pictures with nearest texels (TEX1 MMAG/MMIN 0: its lettering,
   the HUD) drawn 1.875 x 1.214 bigger (the squeezed HUD of the wide screen 1.4 x 1.214) took each texel 1 or 2
   screen pixels by turns, unevenly: thin letters (the small black lettering) uneven and broken up. Read with the
   texture's bilinear filter at coordinates that stay on a texel's centre except within one screen pixel of a texel's
   edge (the texel coordinate's derivatives, dFdx / dFdy), every texel the same width on the screen, its edges a
   pixel's blend: sharp, even. 2D draws whose vertices all have their box (letters, sprites under 16 pixels, 2D
   triangles; the box keeps the filter inside the picture), from uploaded textures. IW_SHARP=0: nearest as before. */
static int sharp_2d(void) {
    static int on = -1;
    if (on < 0) {
        on = !(getenv("IW_SHARP") && atoi(getenv("IW_SHARP")) == 0);
        rt_log("GPU: 2D pictures with nearest texels %s", on ? "read sharp (IW_SHARP=0: nearest)" : "read nearest (IW_SHARP=0)");
    }
#ifdef IW_PC_DEBUG
    if (s_twice_off == 4)
        return 0;
#endif
    return on;
}

static void gc_reset(void) {
    memset(&G, 0xFF, sizeof G);   /* nothing known */
    s_curp = NULL;
}
static void gc_cap(GLenum cap, int *known, int on) {
    if (*known != on) { *known = on; if (on) glEnable(cap); else glDisable(cap); }
}
/* uniforms of the program in use, through its cache (one the program does not have is not set) */
static void gc_u1(int k, float x) {
    Prog *P = s_curp;
    if (P->u[k][0] != x) { P->u[k][0] = x; if (P->loc[k] != -1) glUniform1f(P->loc[k], x); }
}
static void gc_u2(int k, float x, float y) {
    Prog *P = s_curp;
    if (P->u[k][0] != x || P->u[k][1] != y) { P->u[k][0] = x; P->u[k][1] = y; if (P->loc[k] != -1) glUniform2f(P->loc[k], x, y); }
}
static void gc_u3(int k, float x, float y, float z) {
    Prog *P = s_curp;
    if (P->u[k][0] != x || P->u[k][1] != y || P->u[k][2] != z) {
        P->u[k][0] = x; P->u[k][1] = y; P->u[k][2] = z;
        if (P->loc[k] != -1) glUniform3f(P->loc[k], x, y, z);
    }
}
static void gc_u4(int k, float x, float y, float z, float w) {
    Prog *P = s_curp;
    if (P->u[k][0] != x || P->u[k][1] != y || P->u[k][2] != z || P->u[k][3] != w) {
        P->u[k][0] = x; P->u[k][1] = y; P->u[k][2] = z; P->u[k][3] = w;
        if (P->loc[k] != -1) glUniform4f(P->loc[k], x, y, z, w);
    }
}
/* the alpha test's uniforms: ATST / AREF for the general program, the interval for the variants (k_fs_var) */
static void gc_atest(int atst, int aref) {
    gc_u1(U_ATST, (float)atst);
    gc_u1(U_AREF, (float)aref);
    float lo = -1.0f, hi = 1000.0f, sg = 1.0f, r = (float)aref;
    switch (atst & 7) {
    case 0: sg = -1.0f; break;                       /* never */
    case 1: break;                                   /* always */
    case 2: hi = r; break;                           /* less: x < aref */
    case 3: hi = r + 1.0f; break;                    /* lequal */
    case 4: lo = r; hi = r + 1.0f; break;            /* equal */
    case 5: lo = r; break;                           /* gequal */
    case 6: lo = r + 1.0f; break;                    /* greater */
    default: lo = r; hi = r + 1.0f; sg = -1.0f;      /* notequal: outside [aref, aref + 1) */
    }
    gc_u3(U_ATV, lo, hi, sg);
}
static void gc_tex(GLuint t) {
    if (G.tex != t) { G.tex = t; glBindTexture(GL_TEXTURE_2D, t); }
}
static void gc_masks(GLboolean r, GLboolean g, GLboolean b, GLboolean a, GLboolean z) {
    int c = r | g << 1 | b << 2 | a << 3;
    if (G.cmask != c) { G.cmask = c; glColorMask(r, g, b, a); }
    if (G.dmask != (int)z) { G.dmask = z; glDepthMask(z); }
}

/* the GS blend equation ((A - B) * C >> 7) + D as GL blending: the equation and the colour factors */
static void blend_factors(const DState *d, GLenum *peq, GLenum *psf, GLenum *pdf) {
    GLenum x, omx;
    switch (d->bc) {
    case 0: x = GL_SRC_ALPHA; omx = GL_ONE_MINUS_SRC_ALPHA; break;
    case 1: x = GL_DST_ALPHA; omx = GL_ONE_MINUS_DST_ALPHA; break;
    default: x = GL_SRC_ALPHA; omx = GL_ONE_MINUS_SRC_ALPHA; break;   /* FIX: the shader writes it as the source alpha */
    }
    int a = d->ba, b = d->bb, dd = d->bd;   /* 0 Cs, 1 Cd, 2 zero */
    GLenum eq = GL_FUNC_ADD, sf = GL_ONE, df = GL_ZERO;
    if (a == b) {
        sf = dd == 0 ? GL_ONE : GL_ZERO;
        df = dd == 1 ? GL_ONE : GL_ZERO;
    } else if (a == 0 && b == 1) {
        if (dd == 1) { sf = x; df = omx; }
        else if (dd == 2) { eq = GL_FUNC_SUBTRACT; sf = x; df = x; }
        else { sf = x; df = omx; }
    } else if (a == 0 && b == 2) {
        sf = x;
        df = dd == 1 ? GL_ONE : GL_ZERO;
        if (dd == 0) { sf = GL_ONE; df = GL_ZERO; }
    } else if (a == 1 && b == 0) {
        if (dd == 0) { sf = omx; df = x; }
        else if (dd == 2) { eq = GL_FUNC_REVERSE_SUBTRACT; sf = x; df = x; }
        else { sf = GL_ZERO; df = GL_ONE; }
    } else if (a == 1 && b == 2) {
        df = x;
        sf = dd == 0 ? GL_ONE : GL_ZERO;
        if (dd == 1) { sf = GL_ZERO; df = GL_ONE; }
    } else if (a == 2 && b == 0) {
        if (dd == 1) { eq = GL_FUNC_REVERSE_SUBTRACT; sf = x; df = GL_ONE; }
        else { sf = GL_ZERO; df = GL_ZERO; }
    } else if (a == 2 && b == 1) {
        if (dd == 1) { sf = GL_ZERO; df = omx; }
        else if (dd == 0) { eq = GL_FUNC_SUBTRACT; sf = GL_ONE; df = x; }
        else { sf = GL_ZERO; df = GL_ZERO; }
    }
    *peq = eq; *psf = sf; *pdf = df;
}

/* The destination alpha test (TEST.DATE: a pixel drawn only where the frame's alpha is under 0x80, or with DATM at or
   over it). GL ES has none; it is done by blending where the blend allows: with the frame's alpha 0 or 1.0 (GS 0 or
   0x80, the shader's alpha out is the GS's over 0x80), "drawn" is a factor P = 1 - Ad (or Ad) on what the draw adds,
   and (1 - P) of the frame kept: result = P * (sf * Cs) + (df' ) * Cd with df' = 1 (df was 1) or 1 - P (df was 0),
   sf * Cs worked out by the shader (PV_PREMUL) when sf is the source's alpha. The fights' cel shading needs it: each
   body part is drawn white-ish (its texture modulated), then again with Cd - Cs * As from a ramp of skin, cloth...
   colours, DATE / DATM 0: the face's texture has alpha 0x80 only in the eyes, so the eyes stay white. Without it
   they were skin coloured.
   The shadows (build 167): the stage's ground drawn again with the shadow map (target 150) projected on it,
   Cs * As + Cd * (1 - As), TEST.DATE DATM 1 (TEST 5c00d): drawn only where the frame's alpha is 0x80 (the ground
   writes it), and the shadow's own alpha (under 0x80) written where drawn, so that a pixel is darkened once however
   many pieces of the ground cover it. Without the test, ground pieces over others (the ground under its paths and
   patches) were darkened again. Two passes (date3 in the draw loop): the frame's alpha first made P * As (alpha
   only, P = Ad or 1 - Ad as above), then the colour blended by it, Cs * Ad' + Cd * (1 - Ad'). The alpha left is P *
   As, which is the GS's As where drawn and 0 where not (it was under 0x80 there: the same for later tests). Only when
   the frame's alpha is written (FBMSK) and the pass has no AFAIL. IW_DATE=1: the shadows' test left undone.
   0: not done, 1: done, 2: done with the colour times alpha in the shader, 3: two passes. IW_DATE=0: never. */
static int date_mode(const DState *d) {
    if (!d->date)
        return 0;
    static int on = -1;
    if (on < 0) on = getenv("IW_DATE") ? atoi(getenv("IW_DATE")) : 2;
    if (!on)
        return 0;
    if (!d->abe)
        return 1;
    if (d->bc == 1)
        return 0;
    GLenum eq, sf, df;
    blend_factors(d, &eq, &sf, &df);
    extern volatile uint32_t g_ab_mask2;
    if (eq == GL_FUNC_ADD && sf == GL_SRC_ALPHA && df == GL_ONE_MINUS_SRC_ALPHA)   /* (IW_AB=date3: by turns not) */
        return on >= 2 && !d->mask_a && !(d->ate && d->atst != 1 && d->afail != 0) && !(g_ab_mask2 & (1u << 20))  ? 3 : 0;
    if (!(df == GL_ONE || (df == GL_ZERO && eq == GL_FUNC_ADD)))
        return 0;
    if (sf == GL_ONE)
        return 1;
    if (sf == GL_SRC_ALPHA)
        return 2;
    return 0;
}

static void gc_blendf(GLenum eq, GLenum eqa, GLenum sf, GLenum df, GLenum sa, GLenum da) {
    if (G.beq != eq || G.beqa != eqa) { G.beq = eq; G.beqa = eqa; glBlendEquationSeparate(eq, eqa); }
    if (G.bsf != sf || G.bdf != df || G.bsa != sa || G.bda != da) {
        G.bsf = sf; G.bdf = df; G.bsa = sa; G.bda = da;
        glBlendFuncSeparate(sf, df, sa, da);
    }
}

/* the GS blend as GL blending (with the destination alpha test where date_mode does it), through the cache */
static void gc_blend(const DState *d) {
    int dm = date_mode(d);
    if (!d->abe && !dm) {
        gc_cap(GL_BLEND, &G.blend_on, 0);
        return;
    }
    gc_cap(GL_BLEND, &G.blend_on, 1);
    GLenum eq = GL_FUNC_ADD, sf = GL_ONE, df = GL_ZERO;
    if (d->abe)
        blend_factors(d, &eq, &sf, &df);
    GLenum sa = d->bc == 2 && d->abe ? GL_ZERO : GL_ONE, da = d->bc == 2 && d->abe ? GL_ONE : GL_ZERO;   /* alpha: the source's, or kept with FIX */
    GLenum eqa = eq;
    if (dm == 3) {   /* (the colour pass: the alpha pass before it made the frame's alpha P * As) */
        sf = GL_DST_ALPHA; df = GL_ONE_MINUS_DST_ALPHA; sa = GL_ZERO; da = GL_ONE; eqa = eq = GL_FUNC_ADD;
    } else if (dm) {
        GLenum P = d->date == 1 ? GL_ONE_MINUS_DST_ALPHA : GL_DST_ALPHA, nP = d->date == 1 ? GL_DST_ALPHA : GL_ONE_MINUS_DST_ALPHA;
        sf = P;
        df = df == GL_ONE ? GL_ONE : nP;
        if (sa == GL_ONE) { sa = P; da = nP; }   /* (the alpha written where drawn, kept where not) */
        eqa = GL_FUNC_ADD;
    }
    gc_blendf(eq, eqa, sf, df, sa, da);
}

/* the perf report's render line (render thread) */
volatile uint64_t g_rt_draw_us, g_rt_present_us, g_rt_opx_us;
volatile uint32_t g_rt_switches, g_rt_tgtsamples, g_rt_uploads, g_rt_copies, g_rt_fills, g_rt_nodepth, g_rt_deflicker, g_rt_date2;
volatile uint32_t g_rt_zclears;   /* (zclear_draw's depth clears) */

/* The game's last step for every picture: the frame copied to the displayed buffer in 64-pixel strips, each strip
   drawn twice: as it is, then blended at half strength one line lower (alpha 64, t a texel on): the PS2's
   deflicker filter for an interlaced television, a vertical blur of a line. At the Vita's resolution on its
   progressive screen it only softens the picture (and is one more full-screen pass): the second strip left out
   (IW_DEFLICKER=1 keeps it). Recognised as a draw from a target texture over exactly the vertices of the draw before
   it (same target and texture, that one not blended), blended, its texture rows less than 0.004 away (a line of the 1024-row frame buffer: 0.001). */
static int deflicker_kept(void) {
    static int keep = -1;
    if (keep < 0) {
        keep = getenv("IW_DEFLICKER") ? atoi(getenv("IW_DEFLICKER")) != 0 : 0;
        rt_log("GPU: the game's deflicker pass %s", keep ? "kept (IW_DEFLICKER=1)" : "left out (sharper; IW_DEFLICKER=1 keeps it)");
    }
    return keep;
}
static int deflicker_pass(const List *L, uint32_t i) {
    if (deflicker_kept() || i == 0)
        return 0;
    const Op *o = &L->op[i], *p = &L->op[i - 1];
    if (o->kind != OP_DRAW || p->kind != OP_DRAW || o->hv || p->hv || o->indexed || p->indexed || o->count != 6 || p->count != 6)
        return 0;
    const DState *d = &L->st[o->state], *pd = &L->st[p->state];
    if (d->tex > -2 || d->tex == TEX_MOVIE || d->tex != pd->tex || d->fbp != pd->fbp || !d->abe || pd->abe)
        return 0;
    const V *a = &L->v[o->first], *b = &L->v[p->first];
    float dt = 0.0f;
    for (int k = 0; k < 6; k++) {
        if (a[k].x != b[k].x || a[k].y != b[k].y || a[k].s != b[k].s || a[k].a >= 128)
            return 0;
        float e = a[k].t - b[k].t;
        if (e < 0) e = -e;
        if (e > dt) dt = e;
    }
    return dt > 0.0f && dt < 0.004f;   /* (a texel of a 512 or 1024 high texture: 0.002 or 0.001) */
}
/* Sprites drawn from a render target (the game's frame copy 070 -> 000 every picture, its effects' passes): the GS
   samples a pixel's texture at the pixel's top left corner, the GL at its centre, half a pixel on. At the PS2's
   resolution that is the same pixel; drawn 1.875 times bigger it is a GS half pixel off: the copy's strips (s at
   x + 0.5, the GS's own exact copy) read a screen pixel to the right with 6% of the next (host IW_TGT_DUMP: the shown
   picture one pixel left of the frame, the column at the right edge doubled, a hair softer). On an axis drawn 1:1
   with the texels at the corners + 0.5 (the GS's exact copy) s or t is taken back half a texel: an exact copy here
   too (host: the shown picture the frame pixel for pixel). Before the list is drawn (the
   deflicker pass is recognised against the copy it repeats: both moved alike). IW_TGT_HALF=0: not. */
volatile uint32_t g_rt_tgthalf;
static void tgt_half(List *L) {
    static int on = -1;
    if (on < 0) {
        on = !(getenv("IW_TGT_HALF") && atoi(getenv("IW_TGT_HALF")) == 0);
        rt_log("GPU: sprites from render targets %s", on ? "read at the GS's pixel corners (IW_TGT_HALF=0: at the centres)" : "read at the pixels' centres (IW_TGT_HALF=0)");
    }
    if (!on || (s_rsx == 1.0f && s_rsy == 1.0f))
        return;
    for (uint32_t i = 0; i < L->nop; i++) {
        const Op *o = &L->op[i];
        if (o->kind != OP_DRAW || o->hv || o->indexed || o->count != 6 || o->prim != (uint8_t)GL_TRIANGLES)
            continue;
        const DState *d = &L->st[o->state];
        if (d->tex > -2 || d->tex == TEX_MOVIE)
            continue;
        V *v = &L->v[o->first];
        float x0 = v[0].x, x1 = v[0].x, y0 = v[0].y, y1 = v[0].y, sa = v[0].s, sb = v[0].s, ta = v[0].t, tb = v[0].t;
        int ok = 1;
        if (v[0].pad[1] != 6)   /* (a GS sprite: GsGpu_Draw's mark) */
            continue;
        for (int k = 0; k < 6; k++) {
            if (v[k].q != 1.0f || v[k].pad[0] != 0 || v[k].pad[2] != 0) { ok = 0; break; }   /* (a box, or moved already) */
            if (v[k].x < x0) { x0 = v[k].x; sa = v[k].s; }
            if (v[k].x > x1) { x1 = v[k].x; sb = v[k].s; }
            if (v[k].y < y0) { y0 = v[k].y; ta = v[k].t; }
            if (v[k].y > y1) { y1 = v[k].y; tb = v[k].t; }
        }
        if (!ok || x1 - x0 < 1.0f || y1 - y0 < 1.0f)
            continue;
        /* (a sprite: s follows x and t follows y alone) */
        for (int k = 0; k < 6 && ok; k++) {
            float es = sa + (sb - sa) * (v[k].x - x0) / (x1 - x0) - v[k].s, et = ta + (tb - ta) * (v[k].y - y0) / (y1 - y0) - v[k].t;
            ok = fabsf(es) <= 1e-5f && fabsf(et) <= 1e-5f;
        }
        if (!ok)
            continue;
        /* (in the source's texels: only an axis drawn 1:1 whose texels sit at the pixels' corners + 0.5, the GS's
           exact copy, moves; one at + 0 is a blend of two texels on the GS, read whole here: sharper, left so) */
        const RTgt *src = rtarget((uint32_t)(-2 - d->tex), 0, 0);
        if (!src)
            continue;
        const float tsx = d->tsu * (float)src->w, tsy = d->tsv * (float)src->h;
        const float kx = (sb - sa) * tsx / (x1 - x0), ky = (tb - ta) * tsy / (y1 - y0);
        const float ox = sa * tsx - x0, oy = (ta * d->tsv + d->tov) * (float)src->h - y0;
        const float ds = fabsf(kx - 1.0f) < 0.01f && fabsf(ox - 0.5f) < 0.1f ? 0.5f / tsx : 0.0f;
        const float dt = fabsf(ky - 1.0f) < 0.01f && fabsf(oy - 0.5f) < 0.1f ? 0.5f / tsy : 0.0f;
        if (ds == 0.0f && dt == 0.0f)
            continue;
        for (int k = 0; k < 6; k++) {
            v[k].s -= ds;
            v[k].t -= dt;
            v[k].pad[2] = 1;
        }
        g_rt_tgthalf++;
    }
}
/* A target's scene, planned as it begins (the draws into it until the next target, other ops skipped):
   - none tests or writes depth (2D: the final copy, the start screen's layers): its depth neither loaded nor stored;
   - the scene covers only the rows its draws' scissors reach, rounded up to 32 (vglFramebufferValidRegion: the tiles
     below neither drawn, loaded nor stored, their memory as it was), this scene's, not the most any scene reached
     (build 167: a fight's frame 448 rows, not the 480 the title screen once reached);
   - its first draw that touches depth clears it (sprites over the whole region, depth written, ZTST ALWAYS, no
     alpha test: a fight's first draw): the depth not loaded (960 x 544 x 4 bytes a fight picture), still stored.
   IW_SCENE_PLAN=0: the region the most ever reached and depth loaded whenever used, as before. IW_DEPTH_KEEP=1:
   depth always loaded and stored. */
volatile uint32_t g_rt_nodepth_load;
/* (IW_SCREEN_GRID's per-picture notes, plat_vita.c: since the last picture shown, the lists drawn, the target scenes
   begun (and of those, the frame 070's with its depth loaded), the open scenes ended for the arena, the draws left
   out as changing nothing, the depth clears) */
volatile uint32_t g_pic_lists, g_pic_scenes, g_pic_zload70, g_pic_flush, g_pic_noop, g_pic_zclr;
static void scene_plan(const List *L, uint32_t i, RTgt *t) {
    static int plan = -1, zkeep = -1;
    if (plan < 0) {
        plan = !(getenv("IW_SCENE_PLAN") && atoi(getenv("IW_SCENE_PLAN")) == 0);
        zkeep = getenv("IW_DEPTH_KEEP") != NULL;
    }
    uint32_t fbp = L->st[L->op[i].state].fbp, rows = 0, cover = 0;
    int zuse = 0, zload = 1, first = 1;
    for (uint32_t j = i; j < L->nop; j++) {
        const Op *oj = &L->op[j];
        if (oj->kind != OP_DRAW)
            continue;
        const DState *dj = &L->st[oj->state];
        if (dj->fbp != fbp)
            break;
        uint32_t r = (uint32_t)dj->sy1 + 1;
        if (r > rows) rows = r;
        if (dj->ztst == 1 && dj->zmsk)
            continue;
        zuse = 1;
        if (!first)
            continue;
        first = 0;
        /* (a depth clear: sprites, depth written everywhere they cover) */
        if (!oj->hv && !oj->indexed && oj->prim == (uint8_t)GL_TRIANGLES && oj->count && !(oj->count % 6) && dj->ztst == 1 && !dj->zmsk &&
            !(dj->ate && dj->atst != 1) && !dj->date) {
            float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
            for (uint32_t k = 0; k < oj->count; k++) {
                const V *v = &L->v[oj->first + k];
                if (v->x < x0) x0 = v->x; if (v->x > x1) x1 = v->x; if (v->y < y0) y0 = v->y; if (v->y > y1) y1 = v->y;
            }
            if (x0 <= 0.0f && x1 >= (float)t->w && y0 <= 0.0f && y1 > 0.0f && dj->sx0 == 0 && dj->sy0 == 0 && dj->sx1 + 1 >= t->w)
                cover = (uint32_t)(y1 < (float)dj->sy1 + 1.0f ? y1 : (float)dj->sy1 + 1.0f);
        }
    }
    rows = (rows + 31) & ~31u;
    if (rows > TGT_H) rows = TGT_H;
    if (plan && rows) {
        if (cover >= rows) zload = 0;
        if (t->vrows != rows) {
#ifdef IW_PC_DEBUG
            static int pl = -1;   /* (IW_PLAN_LOG=1: a target's scenes' region as it changes) */
            if (pl < 0) pl = getenv("IW_PLAN_LOG") != NULL;
            if (pl)
                rt_log("plan: list %u step %u target %03x rows %u (was %u)", s_rframe, g_task_steps, fbp, rows, t->vrows);
#endif
            t->vrows = rows;
            int ph = rsy((int)rows);
            ph = ph > t->ph ? t->ph : ph;
#ifdef PLATFORM_VITA
            vglFramebufferValidRegion(t->fbo, t->pw, ph);
#else
            (void)ph;
#endif
        }
    }
    if (!zuse) g_rt_nodepth++;
    else if (!zload) g_rt_nodepth_load++;
    g_pic_scenes++;
    if (fbp == 0x070 && zuse && zload) g_pic_zload70++;
#ifdef IW_PC_DEBUG
    {   /* (IW_ZPLAN_LOG=lo-hi: each scene's depth plan in those lists: target, first op, depth used / loaded, cover) */
        static int zl = -1, zlo, zhi;
        if (zl < 0) { zl = 0; const char *e = getenv("IW_ZPLAN_LOG"); if (e) zl = sscanf(e, "%d-%d", &zlo, &zhi) == 2; }
        if (zl && (int)s_rframe >= zlo && (int)s_rframe <= zhi)
            rt_log("zplan: list %u op %u target %03x rows %u: depth %s%s (cover %u)", s_rframe, i, fbp, rows, zuse ? "used" : "unused",
                   zuse ? (zload ? ", loaded" : ", not loaded") : "", cover);
    }
#endif
    int dl = (zuse && zload) || zkeep, ds = zuse || zkeep;
#ifdef PLATFORM_VITA
    vglFramebufferDepthMode(t->fbo, dl, ds);
#else
    (void)dl; (void)ds;
#endif
}

static GLuint s_rawbo;
static void vertex_format(int hv) {
    if (hv >= 3) {   /* (native: quadwords 1, 3 and 2 of each raw vertex) */
        glBindBuffer(GL_ARRAY_BUFFER, hv == 3 ? s_arenabo : s_rawbo);
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 48, (void *)0);
        glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 48, (void *)32);
        glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, 48, (void *)16);
        glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, 48, (void *)0);    /* (not read) */
        glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, 48, (void *)0);    /* (not read) */
    } else if (hv) {
        glBindBuffer(GL_ARRAY_BUFFER, s_arena && hv == 1 ? s_arenabo : s_hvbo);
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(HV), (void *)0);
        glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(HV), (void *)16);
        glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(HV), (void *)28);
        glVertexAttribPointer(3, 1, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(HV), (void *)32);
        glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, sizeof(HV), (void *)0);   /* (not read: no box) */
    } else {
        glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(V), (void *)0);
        glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(V), (void *)12);
        glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(V), (void *)24);
        glVertexAttribPointer(3, 2, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(V), (void *)28);
        glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, sizeof(V), (void *)32);
    }
}

/* The GPU's time, scene by scene, for one list now and then (IW_GPU_PROF lists apart, 600 by default; 0 none):
   vitagl-iw.patch's vglProfileScenes waits for the GPU at the end of each scene of that list and its picture's
   showing. IW_GPU_PROF_OPS (lists apart, a multiple of IW_GPU_PROF; none by default): a list of at most 80 draws drawn a scene per draw,
   each draw's time logged with what it is (the scenes' own loads and stores included: compare them).
   IW_GPU_PROF_CHUNKS=n (build 167; none by default): a profiled list of more draws cut into about n scenes of
   equal draws, each logged with what its draws are (3D / blended / alpha-tested / textured from a target, their
   vertices): where in a fight's picture the GPU's time goes (each cut adds a store and a load of the target: the
   smallest chunk's time is about that). */
#ifdef PLATFORM_VITA
void vglProfileScenes(GLboolean on);
int vglProfileRead(GLuint *fbs, uint32_t *us, int max);
extern uint32_t vgl_scene_count;
#endif
static GLuint s_shown_fbo_id(void);
static int s_prof_on, s_prof_ops;
static uint32_t s_prof_list;
static int s_prof_op_at[128], s_prof_nops;
static const List *s_prof_L;
static uint32_t s_prof_chunk, s_prof_cdraws, s_prof_cfirst, s_prof_lastfbp;
static struct { uint32_t first, last, draws, hv, blend, ate, tgt, verts; } s_prof_c[64];
static int s_prof_nc;
static void prof_presented(void);
static void prof_list_begin(const List *L) {
#ifdef PLATFORM_VITA
    static int every = -1, ops_every = -1;
    if (every < 0) {
        every = getenv("IW_GPU_PROF") ? atoi(getenv("IW_GPU_PROF")) : 600;
        ops_every = getenv("IW_GPU_PROF_OPS") ? atoi(getenv("IW_GPU_PROF_OPS")) : 0;
    }
    if (s_prof_on)   /* (the profiled list was not shown: what it had, now; the scenes of one list only) */
        prof_presented();
    if (every <= 0 || (s_rframe + 1) % (unsigned)every != 0)
        return;
    uint32_t draws = 0;
    for (uint32_t i = 0; i < L->nop; i++)
        draws += L->op[i].kind == OP_DRAW;
    s_prof_ops = ops_every > 0 && (s_rframe + 1) % (unsigned)ops_every == 0 && draws <= 80;
    s_prof_nops = 0;
    {
        static int chunks = -1;
        if (chunks < 0) chunks = getenv("IW_GPU_PROF_CHUNKS") ? atoi(getenv("IW_GPU_PROF_CHUNKS")) : 0;
        if (chunks > 60) chunks = 60;
        s_prof_chunk = chunks > 1 && draws > 80 ? (draws + (uint32_t)chunks - 1) / (uint32_t)chunks : 0;
        s_prof_cdraws = 0;
        s_prof_nc = 0;
        s_prof_cfirst = 0;
        memset(s_prof_c, 0, sizeof s_prof_c);
        s_prof_L = L;
    }
    s_prof_on = 1;
    s_prof_list = s_rframe + 1;
    vglProfileScenes(GL_TRUE);
#else
    (void)L;
#endif
}
static void prof_op_done(uint32_t i) {
#ifdef PLATFORM_VITA
    if (s_prof_chunk && s_prof_on && s_rframe == s_prof_list && s_prof_nc < 64) {   /* (IW_GPU_PROF_CHUNKS) */
        const Op *o = &s_prof_L->op[i];
        const DState *d = &s_prof_L->st[o->state];
        if (s_prof_c[s_prof_nc].draws && d->fbp != s_prof_lastfbp) {   /* (another target: its own scene, its own chunk) */
            s_prof_nc++;
            s_prof_cdraws = 0;
            if (s_prof_nc >= 64)
                return;
        }
        s_prof_lastfbp = d->fbp;
        typeof(s_prof_c[0]) *c = &s_prof_c[s_prof_nc];
        if (!c->draws) c->first = i;
        c->last = i;
        c->draws++;
        c->hv += o->hv != 0;
        c->blend += d->abe;
        c->ate += d->ate && d->atst != 1;
        c->tgt += d->tex <= -2 && d->tex != TEX_MOVIE;
        c->verts += o->indexed ? o->icount : o->count;
        if (++s_prof_cdraws % s_prof_chunk == 0) {
            glFlush();
            s_prof_nc++;
        }
        return;
    }
    if (!s_prof_ops || !s_prof_on || s_rframe != s_prof_list)   /* (build 56: the flag outlived its list, a scene
                                                                    per draw for 240 lists: 1 picture a second) */
        return;
    glFlush();   /* (vitaGL: the scene ends here; the next draw starts another) */
    if (s_prof_nops < 128)
        s_prof_op_at[s_prof_nops++] = (int)i;
#else
    (void)i;
#endif
}
static void prof_presented(void) {
#ifdef PLATFORM_VITA
    if (!s_prof_on)
        return;
    GLuint fbs[128];
    uint32_t us[128];
    int n = vglProfileRead(fbs, us, 128);
    vglProfileScenes(GL_FALSE);
    s_prof_on = 0;
    int ops = s_prof_ops;
    s_prof_ops = 0;
    if (s_prof_chunk && s_prof_nc < 64 && s_prof_c[s_prof_nc].draws) s_prof_nc++;   /* (the last, part of a chunk) */
    char line[600];
    int o = snprintf(line, sizeof line, "gpu: list %u, %d scenes:", s_prof_list, n);
    uint32_t total = 0;
    int opk = 0;
    for (int k = 0; k < n; k++) {
        const char *what = "?";
        char nm[16];
        if (fbs[k] == 0) what = "screen";
        else if (fbs[k] == s_shown_fbo_id()) what = "picture";
        else {
            for (int t = 0; t < TARGETS; t++)
                if (s_rt[t].used && s_rt[t].fbo == fbs[k]) { snprintf(nm, sizeof nm, "%03x", s_rt[t].fbp); what = nm; }
        }
        total += us[k];
        if (ops && opk < s_prof_nops && fbs[k] != 0 && fbs[k] != s_shown_fbo_id()) {
            rt_log("gpu op: list %u op %d (target %s): %.2f ms", s_prof_list, s_prof_op_at[opk], what, us[k] / 1000.0);
            opk++;
        }
        if (s_prof_chunk && opk < 64 && s_prof_c[opk].draws && fbs[k] != 0 && fbs[k] != s_shown_fbo_id()) {
            typeof(s_prof_c[0]) *c = &s_prof_c[opk];
            rt_log("gpu chunk: list %u ops %u-%u (target %s): %.2f ms, %u draws (%u 3D, %u blended, %u alpha-tested, %u from a target), %u vertices",
                   s_prof_list, c->first, c->last, what, us[k] / 1000.0, c->draws, c->hv, c->blend, c->ate, c->tgt, c->verts);
            opk++;
        }
        if (o < (int)sizeof line - 40)
            o += snprintf(line + o, sizeof line - o, " %s %.2f", what, us[k] / 1000.0);
    }
    rt_log("%s ms; %.2f ms in all", line, total / 1000.0);
#endif
}

/* ---- A draw whose blending leaves the target as it was: the start screen fades its layers in and out, and a
   layer at alpha 0 (blended by its alpha) was still drawn over the whole screen, six of its twenty-odd layers at
   times. Left out when nothing else could tell: no alpha test; its alpha (which the GPU writes into the target) read
   by nothing after it in the list (no blend by the destination's alpha on that target, no draw from it with the
   texture's alpha); no depth written. IW_NOOP_DRAWS=0: drawn. ---- */
volatile uint32_t g_rt_noop;
/* Shadow maps drawn first (build 167): a fight's picture is drawn into its frame (070) in three pieces, each of the
   two players' shadow maps (target 150: a clear, then the player's silhouette) drawn in between and read by that
   player's shadow on the ground right after. On the Vita each change of target ends a scene: the frame's colour and
   depth (2.2 MB each at the screen's size) stored and loaded back twice a picture, its scenes 11-17 + 5-7 + 7-15 ms of
   the GPU's 36-52 a picture in r152a's samples. Here a target's runs of draws that start with a clear of what they
   draw (a draw covering their scissor, no blend, no alpha test, all channels and depth written when they use
   depth) and read no target are drawn at the list's start, each but the last into a target of its own (a renamed
   copy: fbp 0x10000 | fbp << 4 | k), and the draws that read the target between one run and the next read that
   run's copy: the frame drawn in one scene, the same pixels. Not when another op (an upload, a copy) lies in between,
   when something reads the target before its first run, or for the frame shown. IW_HOIST=0: not; IW_AB=hoist: not
   by turns. */
static int s_hoist = -1;
volatile uint32_t g_rt_hoisted;
static int hoist_clear_ok(const List *L, uint32_t a, uint32_t b) {   /* (op a clears what ops a..b-1 draw) */
    const Op *o = &L->op[a];
    const DState *d = &L->st[o->state];
    if (o->hv || o->indexed || o->prim != (uint8_t)GL_TRIANGLES || !o->count || d->abe || d->date ||
        (d->ate && d->atst != 1) || d->mask_r || d->mask_g || d->mask_b || d->mask_a || d->ztst == 0)
        return 0;
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
    for (uint32_t k = 0; k < o->count; k++) {
        const V *v = &L->v[o->first + k];
        if (v->x < x0) x0 = v->x; if (v->x > x1) x1 = v->x; if (v->y < y0) y0 = v->y; if (v->y > y1) y1 = v->y;
    }
    if (o->count % 6 || x0 > (float)d->sx0 || x1 < (float)d->sx1 + 1.0f || y0 > (float)d->sy0 || y1 < (float)d->sy1 + 1.0f)
        return 0;
    for (uint32_t i = a + 1; i < b; i++) {
        const DState *e = &L->st[L->op[i].state];
        if (e->sx0 < d->sx0 || e->sx1 > d->sx1 || e->sy0 < d->sy0 || e->sy1 > d->sy1)
            return 0;
        if (!(e->ztst == 1 && e->zmsk) && d->zmsk)   /* (depth used, the clear does not write it) */
            return 0;
    }
    return 1;
}
static uint32_t hoist_state(List *L, uint32_t si, uint32_t fbp, int tex) {
    GROW(L->st, L->nst, L->cap_st, DState);
    DState *n = &L->st[L->nst];
    *n = L->st[si];
    if (fbp != ~0u) n->fbp = fbp;
    if (tex != 0) n->tex = tex;
    return L->nst++;
}
/* (build 227) why a list keeps a side target's runs in the middle of its frame (each change of target a scene on the
   Vita: the frame's colour and depth stored and loaded again). r224a / r226a / r226e: fights with auras, sampled lists
   of 9 scenes (070 150 070 150 ...), 31 ms of the GPU against 15-19 hoisted. Every 300th such list (the first 8 too):
   the runs, each with its first op and whether it clears, what it reads. IW_HOIST_WHY=0: not. */
static int s_hoist_why = -1;
static uint32_t s_hoist_why_n;
static int hoist_why_now(void) {
    if (s_hoist_why < 0)
        s_hoist_why = !(getenv("IW_HOIST_WHY") && atoi(getenv("IW_HOIST_WHY")) == 0);
    if (!s_hoist_why)
        return 0;
    uint32_t n = s_hoist_why_n++;
    return n < 8 || n % 300 == 0;
}
static void hoist_why(const List *L, uint32_t at) {
    if (!hoist_why_now())
        return;
    const Op *o = &L->op[at];
    rt_log("hoist: list %u not reordered: op %u of %u is %s (%ux%u at %u,%u)", s_rframe, at, L->nop,
           o->kind == OP_UPLOAD ? "an upload" : o->kind == OP_COPY_TO_TARGET ? "a copy into a target" : o->kind == OP_FREE ? "a texture freed" : o->kind == OP_SNAPSHOT ? "a snapshot" : "another op",
           o->w, o->h, o->x, o->y);
}
static int hoist_clear_ok(const List *L, uint32_t a, uint32_t b);
static void hoist_why_runs(const List *L, uint32_t nr, const uint32_t *rs, const uint32_t *re, const uint32_t *rf, const uint8_t *take, uint32_t main_fbp) {
    if (!hoist_why_now())
        return;
    char b[1000];
    int o = snprintf(b, sizeof b, "hoist: list %u, %u runs (the frame %03x):", s_rframe, nr, main_fbp);
    for (uint32_t r = 0; r < nr && o < (int)sizeof b - 120; r++) {
        const Op *f = &L->op[rs[r]];
        const DState *d = &L->st[f->state];
        int reads = 0;
        uint32_t rd = 0;
        for (uint32_t i = rs[r]; i < re[r]; i++)
            if (L->st[L->op[i].state].tex <= -2) { reads++; rd = (uint32_t)(-2 - L->st[L->op[i].state].tex); }
        o += snprintf(b + o, sizeof b - (size_t)o, " [%03x %u op%s%s, first: hv%u prim %u n %u%s abe %u date %u ate %u/%u mask %u%u%u%u z %u/%u, %s",
                      rf[r], re[r] - rs[r], re[r] - rs[r] == 1 ? "" : "s", take[r] ? " taken" : "", f->hv, f->prim, f->indexed ? f->icount : f->count,
                      f->indexed ? "i" : "", d->abe, d->date, d->ate, d->atst, d->mask_r, d->mask_g, d->mask_b, d->mask_a, d->ztst, d->zmsk,
                      rf[r] == main_fbp ? "-" : hoist_clear_ok(L, rs[r], re[r]) ? "clears" : "no clear");
        if (reads)
            o += snprintf(b + o, sizeof b - (size_t)o, ", %d read%s a target (%03x)", reads, reads == 1 ? "s" : "", rd);
        o += snprintf(b + o, sizeof b - (size_t)o, "]");
    }
    rt_log("%s", b);
}
#ifdef IW_PC_DEBUG
static int s_hoist_partial;   /* (the last hoist_segments: a target taken in part; IW_TWICE=n,hoistp) */
#endif
static int hoist_segments(List *L, int apply) {
    extern volatile uint32_t g_ab_mask2;
    if (s_hoist < 0) {
        s_hoist = !(getenv("IW_HOIST") && atoi(getenv("IW_HOIST")) == 0);
        rt_log("GPU: shadow maps and other cleared targets drawn at a list's start %s", s_hoist ? "(IW_HOIST=0: where the game draws them)" : "off (IW_HOIST=0)");
    }
    if (!s_hoist || (g_ab_mask2 & (1u << 21)) || L->nop < 8)
        return 0;
    enum { MAXR = 64 };
    uint32_t rs[MAXR], re[MAXR], rf[MAXR], nr = 0, first_draw = ~0u, cnt_main = 0, main_fbp = ~0u;
    /* runs of draws by target; another op after the first draw: not this list */
    for (uint32_t i = 0; i < L->nop;) {
        if (L->op[i].kind != OP_DRAW) {
            if (first_draw != ~0u) {
                if (apply && L->nop > 100)   /* (a fight's list, not a menu's) */
                    hoist_why(L, i);
                return 0;
            }
            i++;
            continue;
        }
        if (first_draw == ~0u) first_draw = i;
        uint32_t f = L->st[L->op[i].state].fbp, j = i;
        while (j < L->nop && L->op[j].kind == OP_DRAW && L->st[L->op[j].state].fbp == f) j++;
        if (nr == MAXR) {
            if (apply && hoist_why_now())
                rt_log("hoist: list %u not reordered: more than %d runs of draws by target", s_rframe, MAXR);
            return 0;
        }
        rs[nr] = i; re[nr] = j; rf[nr] = f; nr++;
        i = j;
    }
    if (nr < 3)
        return 0;
    /* the frame: the target with the most draws */
    for (uint32_t r = 0; r < nr; r++) {
        uint32_t c = 0;
        for (uint32_t q = 0; q < nr; q++)
            if (rf[q] == rf[r]) c += re[q] - rs[q];
        if (c > cnt_main) { cnt_main = c; main_fbp = rf[r]; }
    }
    uint8_t take[MAXR] = {0};
    int any = 0, untaken_mid = 0;
#ifdef IW_PC_DEBUG
    s_hoist_partial = 0;
#endif
    /* (build 227) a target's runs taken as far as they go from its first: each a cleared one that reads no target; the
       runs after the first that is not (r227's PC fights: the frame copied into 150 and drawn back over itself, a
       screen effect, after the two shadow maps' runs: it reads the frame, so it stays where it is) stay where they
       are, drawing into the target itself; nothing reads the target before its first run. (Before 227 one run of the
       target not such a run left all of them in the frame: 9-10 scenes, r226a / r226e's sampled lists.)
       IW_HOIST_PART=0: only when all of a target's runs are such runs, as before; IW_AB=hoistp (the third mask's bit
       19): that by turns */
    static int hoist_part_on = -1;
    if (hoist_part_on < 0) {
        hoist_part_on = !(getenv("IW_HOIST_PART") && atoi(getenv("IW_HOIST_PART")) == 0);
        rt_log("GPU: a side target's runs drawn at the list's start %s", hoist_part_on ? "as far as they go from its first (IW_HOIST_PART=0: only when all of them can)" :
               "only when all of them can (IW_HOIST_PART=0)");
    }
    extern volatile uint32_t g_ab_mask3;
    int hoist_part = hoist_part_on && !(g_ab_mask3 & (1u << 19));
    for (uint32_t r = 0; r < nr; r++) {
        uint32_t T = rf[r];
        if (T == main_fbp || (L->has_display && T == L->disp_fbp) || T >= 0x200)
            continue;
        int seen = 0;
        for (uint32_t q = 0; q < r && !seen; q++)
            seen = rf[q] == T;
        if (seen)
            continue;   /* (each target judged at its first run) */
        int ok = 1, nt = 0, pre = 1, ntake = 0;
        for (uint32_t q = 0; q < r && ok; q++)   /* (nothing reads T before its first run) */
            for (uint32_t i = rs[q]; i < re[q] && ok; i++)
                if (L->st[L->op[i].state].tex == -2 - (int)T)
                    ok = 0;
        for (uint32_t q = r; q < nr && ok; q++) {
            if (rf[q] != T)
                continue;
            nt++;
            int h = hoist_clear_ok(L, rs[q], re[q]);
            for (uint32_t i = rs[q]; i < re[q] && h; i++)
                if (L->st[L->op[i].state].tex <= -2)
                    h = 0;
            if (pre && h)
                ntake++;
            else
                pre = 0;
        }
        if (ok && ntake < nt && !hoist_part)
            ntake = 0;
        if (!ok || !ntake || (ntake == 1 && r == 0)) {
            untaken_mid |= nt > 1 || r > 0;
            continue;
        }
        untaken_mid |= ntake < nt;
#ifdef IW_PC_DEBUG
        if (ntake < nt)
            s_hoist_partial = 1;
#endif
        for (uint32_t q = r, k = 0; q < nr && k < (uint32_t)ntake; q++)
            if (rf[q] == T) { take[q] = 1; k++; }
        any = 1;
    }
    if (apply && untaken_mid)
        hoist_why_runs(L, nr, rs, re, rf, take, main_fbp);
    if (!any || !apply)
        return any;
    /* the renamed copies: each taken run but the last of its target draws into its own; the reads between it and the
       next run of that target read it */
    uint32_t ost = L->nst;
    for (uint32_t r = 0; r < nr; r++) {
        if (!take[r])
            continue;
        uint32_t T = rf[r], next = nr, k = 0;
        for (uint32_t q = r + 1; q < nr; q++)
            if (rf[q] == T) { next = q; break; }
        if (next == nr)
            continue;   /* (the last: the target itself) */
        if (!take[next] && !hoist_clear_ok(L, rs[next], re[next]))
            continue;   /* (build 227: the last taken before a run left where it is that draws over what it leaves: the
                           target itself, as that run finds it) */
        for (uint32_t q = 0; q < r; q++)
            if (rf[q] == T) k++;
        uint32_t vf = 0x10000u | (T << 4) | (k & 15);
        uint32_t memo_from[16], memo_to[16], nm = 0;
        for (uint32_t i = rs[r]; i < re[r]; i++) {   /* (its draws into the copy) */
            uint32_t si = L->op[i].state, m = 0;
            for (; m < nm && memo_from[m] != si; m++) ;
            if (m == nm) {
                if (nm < 16) { memo_from[nm] = si; memo_to[nm] = hoist_state(L, si, vf, 0); nm++; }
                else { L->op[i].state = hoist_state(L, si, vf, 0); continue; }
            }
            L->op[i].state = memo_to[m];
        }
        nm = 0;
        for (uint32_t q = r + 1; q < next; q++)   /* (the reads of T before its next run: from the copy) */
            for (uint32_t i = rs[q]; i < re[q]; i++) {
                uint32_t si = L->op[i].state;
                if (si >= ost || L->st[si].tex != -2 - (int)T)
                    continue;
                uint32_t m = 0;
                for (; m < nm && memo_from[m] != si; m++) ;
                if (m == nm) {
                    if (nm < 16) { memo_from[nm] = si; memo_to[nm] = hoist_state(L, si, ~0u, -2 - (int)vf); nm++; }
                    else { L->op[i].state = hoist_state(L, si, ~0u, -2 - (int)vf); continue; }
                }
                L->op[i].state = memo_to[m];
            }
    }
    /* the order: what came before the first draw, the taken runs, the rest */
    static Op *tmp;
    static uint32_t tcap;
    if (tcap < L->nop) { tcap = L->nop + 1024; tmp = realloc(tmp, sizeof(Op) * tcap); }
    uint32_t n = 0;
    for (uint32_t i = 0; i < first_draw; i++) tmp[n++] = L->op[i];
    for (uint32_t r = 0; r < nr; r++)
        if (take[r]) { for (uint32_t i = rs[r]; i < re[r]; i++) tmp[n++] = L->op[i]; g_rt_hoisted++; }
    for (uint32_t r = 0; r < nr; r++)
        if (!take[r]) for (uint32_t i = rs[r]; i < re[r]; i++) tmp[n++] = L->op[i];
    memcpy(L->op, tmp, sizeof(Op) * n);
    return 1;
}

/* The shadows' ground drawn again only where the shadow map reaches (build 167): each player's shadow is the stage's
   ground pieces drawn again with the shadow map projected on them (date_mode 3: now two passes), whole pieces, half
   the screen each by their boxes (host: 58 such draws a fight picture, their boxes 28 screens), though the shadow
   is a patch under the player: everything outside the map is cut away by the alpha test, after the GPU has shaded
   it (a discard: no early rejection). A triangle whose three corners all project outside the map on the same side
   (s / q or t / q all under 0 or all over 1, q above 0) can show none of it (the map's edge is clear: its clear's
   alpha, the silhouette inside), so its indices are left out before the list's indices go to the GPU. Shadow draws
   only (DATE, textured from a target, homogeneous, indexed). IW_SHADOW_CULL=0: not; IW_AB=scull: not by turns. */
volatile uint32_t g_rt_scull_in, g_rt_scull_out;
static void shadow_cull(List *L) {
    static int on = -1;
    if (on < 0) on = !(getenv("IW_SHADOW_CULL") && atoi(getenv("IW_SHADOW_CULL")) == 0);
    if (!on || (g_ab_mask2 & (1u << 22)))
        return;
    for (uint32_t i = 0; i < L->nop; i++) {
        Op *o = &L->op[i];
        if (o->kind != OP_DRAW || !o->hv || o->hv >= 3 || !o->indexed || !o->icount)
            continue;
        const DState *d = &L->st[o->state];
        if (!d->date || d->tex > -2 || d->tex == TEX_MOVIE || !d->ate)
            continue;
        const HV *hv = o->hv == 1 && s_arena ? s_arena : L->hv;
        uint32_t *ix = &L->ix[o->ifirst], n = o->icount, w = 0, nv = o->count;
        /* each vertex's place against the map once (from the arena, uncached on the Vita: twelve bytes a vertex):
           1 s / q under 0, 2 over 1, 4 t / q under 0, 8 over 1, 16 q not above 0 */
        static uint8_t *oc;
        static uint32_t occap;
        if (occap < nv) { occap = nv + 256; oc = realloc(oc, occap); }
        for (uint32_t k = 0; k < nv; k++) {
            float st[4];
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
            vst1q_f32(st, vld1q_f32(&hv[o->first + k].s));   /* (one 16-byte read of uncached memory, not three) */
#else
            memcpy(st, &hv[o->first + k].s, 12);
#endif
            if (!(st[2] > 0.0f)) { oc[k] = 16; continue; }
            float u = st[0] / st[2], v = st[1] / st[2];
            oc[k] = (uint8_t)((u < 0.0f) | (u > 1.0f) << 1 | (v < 0.0f) << 2 | (v > 1.0f) << 3);
        }
        for (uint32_t k = 0; k + 3 <= n; k += 3) {
            uint32_t a = ix[k] - o->first, b = ix[k + 1] - o->first, c = ix[k + 2] - o->first;
            if (a < nv && b < nv && c < nv) {
                uint32_t and = oc[a] & oc[b] & oc[c], any = (oc[a] | oc[b] | oc[c]) & 16;
                if ((and & 15) && !any)
                    continue;
            }
            if (w != k) { ix[w] = ix[k]; ix[w + 1] = ix[k + 1]; ix[w + 2] = ix[k + 2]; }
            w += 3;
        }
        g_rt_scull_in += n / 3;
        g_rt_scull_out += (n - w) / 3;
        o->icount = w;
    }
}

/* A depth clear drawn as a sprite (build 193): a quad over the whole scissor's box, one depth at its corners, the depth
   test ALWAYS and written, the colour left as it is (a blend that gives Cd: A = B, or FIX 0, or the colour masked) and
   the alpha too (masked, or FIX: gc_blend keeps it). Its only effect is the depth, so it is glClear's depth clear
   under the same scissor: vitaGL draws that with the fragment program off (the depth only), where the draw ran a
   fragment program and the blend on every pixel. The fights draw one a picture over the whole frame first thing
   (rgba 255 255 255 128, A B C D 2 2 2 1: the "100" quad, 10% of a fight's pixels by IW_VAR_STATS). IW_ZCLEAR=0:
   drawn as before. */
static int zclear_draw(const List *L, uint32_t i, float *zv) {
    static int on = -1;
    if (on < 0)
        on = getenv("IW_ZCLEAR") ? atoi(getenv("IW_ZCLEAR")) : 1;
    const Op *o = &L->op[i];
    if (!on || o->kind != OP_DRAW || o->hv || o->indexed || o->count != 6 || o->prim != (uint8_t)GL_TRIANGLES)
        return 0;
    const DState *d = &L->st[o->state];
    if (d->zmsk || d->ztst != 1 || d->ate || d->date)
        return 0;
    int rgb_kept = d->mask_r && d->mask_g && d->mask_b;
    if (!rgb_kept && d->abe && d->bd == 1)
        rgb_kept = d->ba == d->bb || (d->bc == 2 && d->fix == 0);
    int a_kept = d->mask_a || (d->abe && d->bc == 2);
    if (!rgb_kept || !a_kept)
        return 0;
    const V *v = &L->v[o->first];
    float x0 = v[0].x, x1 = v[0].x, y0 = v[0].y, y1 = v[0].y;
    for (int k = 1; k < 6; k++) {
        if (v[k].z != v[0].z)
            return 0;
        x0 = fminf(x0, v[k].x); x1 = fmaxf(x1, v[k].x); y0 = fminf(y0, v[k].y); y1 = fmaxf(y1, v[k].y);
    }
    /* (the two triangles cover their box: their areas add up to it) */
    float a = 0.0f;
    for (int t = 0; t < 6; t += 3)
        a += 0.5f * fabsf((v[t + 1].x - v[t].x) * (v[t + 2].y - v[t].y) - (v[t + 2].x - v[t].x) * (v[t + 1].y - v[t].y));
    float box = (x1 - x0) * (y1 - y0);
    if (box <= 0.0f || fabsf(a - box) > box * 1e-4f)
        return 0;
    /* (the box over every pixel centre the scissor lets through) */
    if (!(x0 <= (float)d->sx0 + 0.5f && x1 > (float)d->sx1 + 0.5f && y0 <= (float)d->sy0 + 0.5f && y1 > (float)d->sy1 + 0.5f))
        return 0;
    *zv = v[0].z;
    return 1;
}

/* a draw that writes every pixel's alpha of its scissor's box, whatever was there (noop_draw's black_src): unblended
   (or blended with the alpha its own, bc 0 / 1: gc_blend writes the source's), alpha not masked, no tests that leave
   pixels out (alpha test, destination alpha test, depth test other than ALWAYS), one quad over the box */
static int alpha_overwrite(const List *L, uint32_t j) {
    const Op *o = &L->op[j];
    if (o->kind != OP_DRAW || o->hv || o->indexed || o->count != 6 || o->prim != (uint8_t)GL_TRIANGLES)
        return 0;
    const DState *d = &L->st[o->state];
    if (d->mask_a || d->ate || d->date || d->ztst != 1 || (d->abe && d->bc == 2))
        return 0;
    const V *v = &L->v[o->first];
    float x0 = v[0].x, x1 = v[0].x, y0 = v[0].y, y1 = v[0].y;
    for (int k = 1; k < 6; k++) {
        x0 = fminf(x0, v[k].x); x1 = fmaxf(x1, v[k].x); y0 = fminf(y0, v[k].y); y1 = fmaxf(y1, v[k].y);
    }
    float a = 0.0f;
    for (int t = 0; t < 6; t += 3)
        a += 0.5f * fabsf((v[t + 1].x - v[t].x) * (v[t + 2].y - v[t].y) - (v[t + 2].x - v[t].x) * (v[t + 1].y - v[t].y));
    float box = (x1 - x0) * (y1 - y0);
    if (box <= 0.0f || fabsf(a - box) > box * 1e-4f)
        return 0;
    /* (over the whole target: its frame buffer width and the frame's height) */
    return x0 <= 0.5f && y0 <= 0.5f && x1 > (float)target_width(d->fbw) - 0.5f && y1 > (float)TGT_H - 0.5f &&
           x0 <= (float)d->sx0 + 0.5f && x1 > (float)d->sx1 + 0.5f && y0 <= (float)d->sy0 + 0.5f && y1 > (float)d->sy1 + 0.5f;
}

static int noop_draw(const List *L, uint32_t i) {
    static int on = -1;
    if (on < 0)
        on = getenv("IW_NOOP_DRAWS") ? atoi(getenv("IW_NOOP_DRAWS")) : 1;
    const Op *o = &L->op[i];
    if (!on || o->kind != OP_DRAW || o->hv || (on == 2 && (s_rframe & 1)))   /* (2: every other list, to compare) */
        return 0;
    const DState *d = &L->st[o->state];
    if (!d->abe || d->ate || d->bd != 1)
        return 0;
    uint32_t n = o->indexed ? o->icount : o->count;
    /* (build 193) Cs * C + Cd with the source black, untextured and unfogged (A Cs, B 0): the colour kept as well, but
       its alpha is written, so only when a later draw in the list writes the whole target's alpha first (black_src
       below): Dragon Mission's fields draw one over the whole frame each picture (alpha 0x80; ABCD 0 2 0 1) that the
       frame copy does not read (its texture's colour only) and the next clear overwrites */
    int black_src = 0;
    static int black_on = -1;
    if (black_on < 0)
        black_on = getenv("IW_NOOP_BLACK") ? atoi(getenv("IW_NOOP_BLACK")) : 1;
    if (d->ba != d->bb) {   /* (A - B) * C + Cd: C must be 0 */
        if (black_on && d->ba == 0 && d->bb == 2 && d->tex == -1 && !d->fge) {
            black_src = 1;
        } else if (d->bc == 2) {
            if (d->fix != 0)
                return 0;
        } else if (d->bc == 0) {   /* the source's alpha: the vertices' alpha 0, and no texture alpha in it */
            if (d->tex != -1 && d->tfx != 0 && d->tcc)
                return 0;
        } else
            return 0;
    }
    for (uint32_t k = 0; k < n; k++) {
        const V *v = o->indexed ? &L->v[OPIX(L, o)[k]] : &L->v[o->first + k];
        if (black_src ? (v->r | v->g | v->b) != 0 : d->ba != d->bb && d->bc == 0 && v->a != 0)
            return 0;
    }
    int writes_z = !d->zmsk, writes_a = !d->mask_a;
    if (black_src && !writes_a)
        black_src = 0;   /* (nothing written at all: as before) */
    /* one that writes depth is drawn: the game clears depth with such a draw (the whole screen at depth 0, ALWAYS:
       character select's, which lets the wheels drawn after it pass where a sky band had left its depth; stage
       select's, between its layers). Left out, the later draws are tested against the old depth, and a draw in a
       later list cannot be looked at from here (a frame cut in two at a vertical blank: stage select's ring and
       pictures gone for a picture after each change of stage, as the new stage's pictures were decoded). */
    if (writes_z)
        return 0;
    int tgt = -2 - (int)d->fbp;
    for (uint32_t j = i + 1; j < L->nop; j++) {
        const Op *oj = &L->op[j];
        if (oj->kind == OP_COPY_TO_TARGET && (uint32_t)oj->slot == d->fbp)
            return 0;   /* (pixels written into it from memory: keep it simple) */
        if (black_src && oj->kind == OP_SNAPSHOT && (uint32_t)oj->slot == d->fbp)
            return 0;   /* (its picture read back) */
        if (oj->kind != OP_DRAW)
            continue;
        const DState *dj = &L->st[oj->state];
        if (writes_a && dj->tex == tgt && dj->tcc)
            return 0;   /* (its alpha read as a texture's) */
        if (dj->fbp != d->fbp)
            continue;
        if (writes_a && dj->abe && dj->bc == 1)
            return 0;   /* (its alpha read by a blend) */
        if (black_src && dj->date)
            return 0;   /* (by the destination alpha test) */
        if (black_src && alpha_overwrite(L, j))
            return 1;   /* (the whole target's alpha written again before anything read it) */
    }
    return !black_src;
}

#ifdef IW_PC_DEBUG
/* IW_SEG_LOG=n (PC): every n-th list, its runs of draws by target (target, draws, what they read, the first draw's
   area and blend / depth / masks), the other ops between */
static void seg_log(const List *L) {
        {
            char buf[2048];
            int bo = snprintf(buf, sizeof buf, "segs: list %u step %u, %u ops:", s_rframe, g_task_steps, L->nop);
            uint32_t i = 0;
            while (i < L->nop && bo < (int)sizeof buf - 200) {
                const Op *o = &L->op[i];
                if (o->kind != OP_DRAW) {
                    bo += snprintf(buf + bo, sizeof buf - bo, " [%s %d]", o->kind == OP_UPLOAD ? "up" : o->kind == OP_FREE ? "free" : "copy", o->slot);
                    i++;
                    continue;
                }
                const DState *d = &L->st[o->state];
                uint32_t j = i, n = 0, reads = 0;
                int rd[4] = {-1, -1, -1, -1};
                while (j < L->nop && L->op[j].kind == OP_DRAW && L->st[L->op[j].state].fbp == d->fbp) {
                    const DState *dj = &L->st[L->op[j].state];
                    if (dj->tex <= -2 && dj->tex != TEX_MOVIE) {
                        int f = -2 - dj->tex, k = 0;
                        for (; k < 4 && rd[k] != -1 && rd[k] != f; k++) ;
                        if (k < 4) rd[k] = f;
                        reads++;
                    }
                    j++; n++;
                }
                float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
                if (!o->hv)
                    for (uint32_t k = 0; k < o->count; k++) {
                        const V *v = &L->v[o->first + k];
                        if (v->x < x0) x0 = v->x; if (v->x > x1) x1 = v->x; if (v->y < y0) y0 = v->y; if (v->y > y1) y1 = v->y;
                    }
                bo += snprintf(buf + bo, sizeof buf - bo, " %03x x%u", d->fbp, n);
                if (reads) {
                    bo += snprintf(buf + bo, sizeof buf - bo, " r");
                    for (int k = 0; k < 4 && rd[k] != -1; k++) bo += snprintf(buf + bo, sizeof buf - bo, "%s%03x", k ? "," : "", rd[k]);
                }
                if (!o->hv)
                    bo += snprintf(buf + bo, sizeof buf - bo, " (%.0f-%.0f %.0f-%.0f sc %u-%u %u-%u t%d abe%u z%u/%u m%u%u%u%u)", x0, x1, y0, y1,
                                   d->sx0, d->sx1, d->sy0, d->sy1, d->tex, d->abe, d->ztst, d->zmsk, d->mask_r, d->mask_g, d->mask_b, d->mask_a);
                i = j;
            }
            rt_log("%s", buf);
        }
    }
#endif
#ifdef IW_PC_DEBUG
/* IW_TWICE=n,what (PC): every n-th list that has no other op than draws (and, for hoist, one hoist_segments changes)
   drawn twice, first with "what" off, then on (hoist, date3, mip, sharp), the frame and the shown target read back
   after each and compared; IW_TWICE_DIR=dir: the first 12 pairs that differ (in under IW_TWICE_MAXPX pixels, 100000,
   from list IW_TWICE_FROM on) written there (PAM, GL rows bottom up).
   (Such a list clears what it draws, a fight's: the second drawing starts from the same.) */
/* (s_twice_off: the feature IW_TWICE compares, off for its first drawing: 1 hoist, 2 date3, 3 mip, 4 sharp, 5 scull, 6 qw1,
   7 zbias) */
static void draw_list(List *L);
static int s_twice_part;
static int twice_check(List *L) {
    static int every = -1, what;
    static unsigned seen, checked, differ, saved;
    static const char *dir;
    if (every < 0) {
        char w[32] = "";
        every = 0;
        if (getenv("IW_TWICE")) sscanf(getenv("IW_TWICE"), "%d,%31s", &every, w);
        what = !strcmp(w, "hoist") ? 1 : !strcmp(w, "date3") ? 2 : !strcmp(w, "mip") ? 3 : !strcmp(w, "sharp") ? 4 : !strcmp(w, "scull") ? 5 : !strcmp(w, "qw1") ? 6 : !strcmp(w, "zbias") ? 7 : 0;
        if (!strcmp(w, "hoistp")) {   /* (build 227: hoist, on the lists it takes in part only) */
            what = 1;
            s_twice_part = 1;
        }
        if (!what) every = 0;
        dir = getenv("IW_TWICE_DIR");
    }
    if (every <= 0 || (what == 1 && (!hoist_segments(L, 0) || (s_twice_part && !s_hoist_partial))))
        return 0;
    for (uint32_t i = 0; i < L->nop; i++)
        if (L->op[i].kind != OP_DRAW)
            return 0;
    if (seen++ % (unsigned)every)
        return 0;
    uint32_t fbps[2] = {0x070, L->disp_fbp};
    static uint8_t *px[2][2];
    int w = rsx(512), h = rsy(448);
    uint32_t ab0 = g_ab_mask2, bit = what == 1 ? 1u << 21 : what == 2 ? 1u << 20 : what == 3 ? 1u << 19 : what == 5 ? 1u << 22 : what == 6 ? 1u << 24 : 0;
    for (int pass = 0; pass < 2; pass++) {
        s_twice_off = pass == 0 ? what : 0;
        g_ab_mask2 = pass == 0 ? ab0 | bit : ab0;
        draw_list(L);
        for (int k = 0; k < 2; k++) {
            RTgt *t = rtarget(fbps[k], 0, 0);
            if (!px[pass][k]) px[pass][k] = malloc((size_t)rsx(1024) * rsy(1024) * 4);
            memset(px[pass][k], 0, (size_t)w * h * 4);
            if (t) {
                glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
                glReadPixels(0, 0, w < t->pw ? w : t->pw, h < t->ph ? h : t->ph, GL_RGBA, GL_UNSIGNED_BYTE, px[pass][k]);
            }
        }
    }
    s_twice_off = 0;
    checked++;
    for (int k = 0; k < 2; k++) {
        uint32_t nd = 0, maxd = 0, npx = 0;
        for (size_t i = 0; i < (size_t)w * h; i++) {
            int any = 0;
            for (int c = 0; c < 3; c++) {   /* (colour only: the alpha the passes leave may differ on purpose) */
                int d = abs((int)px[0][k][i * 4 + c] - (int)px[1][k][i * 4 + c]);
                if (d) { nd++; any = 1; }
                if ((uint32_t)d > maxd) maxd = (uint32_t)d;
            }
            npx += any;
        }
        if (npx && k == 0) { differ++; seg_log(L); }
        rt_log("twice: list %u, target %03x: %u pixels differ (%u values, largest %u) with %s; %u checked, %u differing", s_rframe, fbps[k], npx, nd,
               maxd, what == 1 ? "hoist" : what == 2 ? "date3" : what == 3 ? "mip" : what == 5 ? "scull" : what == 6 ? "qw1" : what == 7 ? "zbias" : "sharp", checked, differ);
        static int from = -1, maxpx;
        if (from < 0) {
            from = getenv("IW_TWICE_FROM") ? atoi(getenv("IW_TWICE_FROM")) : 0;
            maxpx = getenv("IW_TWICE_MAXPX") ? atoi(getenv("IW_TWICE_MAXPX")) : 100000;
        }
        if (npx && k == 0 && dir && saved < 12 && (int)s_rframe >= from && (int)npx < maxpx) {
            saved++;
            for (int pass = 0; pass < 2; pass++) {
                char fn[512];
                snprintf(fn, sizeof fn, "%s/twice_%05u_%s.pam", dir, s_rframe, pass ? "on" : "off");
                FILE *f = fopen(fn, "wb");
                if (f) {
                    fprintf(f, "P7\nWIDTH %d\nHEIGHT %d\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n", w, h);
                    fwrite(px[pass][k], 4, (size_t)w * h, f);
                    fclose(f);
                }
            }
        }
    }
    return 1;
}
#endif

#ifndef PLATFORM_VITA
static void arena_host_upload(const List *L) {   /* (PC, IW_ARENA_HOST: the arena's bookkeeping tested; GL has no buffer that reads our memory) */
    if (!s_arena)
        return;
    glBindBuffer(GL_ARRAY_BUFFER, s_arenabo);
    for (uint32_t i = 0; i < L->nop; i++)
        if (L->op[i].kind == OP_DRAW && L->op[i].hv == 1 && L->op[i].count)
            glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)(L->op[i].first * sizeof(HV)), (GLsizeiptr)(L->op[i].count * sizeof(HV)),
                            &s_arena[L->op[i].first]);
        else if (L->op[i].kind == OP_DRAW && L->op[i].hv == 3 && L->op[i].count)
            glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)(L->op[i].first * 48u), (GLsizeiptr)(L->op[i].count * 48u),
                            (const uint8_t *)s_arena + L->op[i].first * 48u);
    if (L->nraw_dir)   /* (the arena and the raw ring whole: the PC's GL is quick enough for a test) */
        glBufferSubData(GL_ARRAY_BUFFER, 0, (GLsizeiptr)(ARENA_RECS * sizeof(HV) + (s_raw_v + s_still_v + SKA_COPIES * s_ska_v) * 48u), s_arena);
    if (s_ixr) {   /* (the index ring: each op's) */
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_ixrbo);
        for (uint32_t i = 0; i < L->nop; i++)
            if (L->op[i].kind == OP_DRAW && L->op[i].ixr && L->op[i].icount)
                glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, (GLintptr)(L->op[i].ifirst * 4u), (GLsizeiptr)(L->op[i].icount * 4u), &s_ixr[L->op[i].ifirst]);
    }
}
#endif
#ifdef PLATFORM_VITA
static int s_mip_wait;   /* (mipmaps made by the transfer engine not yet waited for: see the upload op) */
#endif
#ifdef IW_PC_DEBUG
/* IW_VAR_STATS=n (PC, build 191): every n lists, the fragment program variants the draws since used, with their draws,
   vertices and the pixels their triangles cover (GS pixels, clipped to the scissor's box, overdraw counted: what the
   GPU shades for blended and alpha-tested draws, an upper bound for opaque ones). Weights for the variants'
   instruction counts (tools/vita/gxpsweep.py). */
static int s_draw_key;
static uint32_t s_vs_draws[NPV];
static uint64_t s_vs_verts[NPV];
static double s_vs_px[NPV];
static int var_stats_every(void) {
    static int e = -1;
    if (e < 0) e = getenv("IW_VAR_STATS") ? atoi(getenv("IW_VAR_STATS")) : 0;
    return e;
}
static double tri_px(float ax, float ay, float bx, float by, float cx, float cy, const DState *d) {
    double a = 0.5 * fabs((double)(bx - ax) * (cy - ay) - (double)(cx - ax) * (by - ay));
    float x0 = fminf(ax, fminf(bx, cx)), x1 = fmaxf(ax, fmaxf(bx, cx)), y0 = fminf(ay, fminf(by, cy)), y1 = fmaxf(ay, fmaxf(by, cy));
    double bw = x1 - x0, bh = y1 - y0;
    if (bw <= 0 || bh <= 0) return 0;
    double iw = fmin(x1, (float)d->sx1 + 1) - fmax(x0, (float)d->sx0), ih = fmin(y1, (float)d->sy1 + 1) - fmax(y0, (float)d->sy0);
    if (iw <= 0 || ih <= 0) return 0;
    return a * (iw * ih) / (bw * bh);
}
/* (and by variant, blend on / off and target: varstat lines with "fbp") */
typedef struct VsT { uint32_t id, draws; uint64_t verts; double px; } VsT;
static VsT s_vst[2048];
static VsT *vst_slot(uint32_t id) {
    uint32_t h = (id * 0x9E3779B1u) >> 21;
    for (uint32_t k = 0; k < 2048; k++) {
        VsT *t = &s_vst[(h + k) & 2047];
        if (t->id == id + 1) return t;
        if (!t->id) { t->id = id + 1; return t; }
    }
    return NULL;
}
static void var_stat(const List *L, const Op *o, const DState *d) {
    int key = s_draw_key & (NPV - 1);
    uint32_t n = o->indexed ? o->icount : o->count;
    s_vs_draws[key]++;
    s_vs_verts[key] += n;
    VsT *t = vst_slot((uint32_t)key | (uint32_t)(d->abe ? 1 : 0) << 11 | (d->fbp & 0xFFFFFu) << 12);
    if (t) { t->draws++; t->verts += n; }
    if (o->prim != (uint8_t)GL_TRIANGLES) {
        s_vs_px[key] += n;
        if (t) t->px += n;
        return;
    }
    double px = 0;
    float P[3][2];
    for (uint32_t k = 0; k + 2 < n + 0 && k < n; k++) {
        int ok = 1;
        for (int j = 0; j < 3; j++) {
            uint32_t vi = o->indexed ? OPIX(L, o)[k + j] : o->first + k + j;
            if (o->hv) {
                const HV *hv0 = o->hv == 1 && s_arena ? s_arena : L->hv;
                if (!hv0 || o->hv >= 3) return;
                const HV *v = &hv0[vi];
                if (!(v->w > 0.0f)) ok = 0;
                P[j][0] = v->x / v->w - o->xo;
                P[j][1] = v->y / v->w - o->yo;
            } else {
                const V *v = &L->v[vi];
                P[j][0] = v->x;
                P[j][1] = v->y;
            }
        }
        if (ok)
            px += tri_px(P[0][0], P[0][1], P[1][0], P[1][1], P[2][0], P[2][1], d);
        k += 2;
    }
    s_vs_px[key] += px;
    if (t) t->px += px;
}
static void var_stats_dump(void) {
    int every = var_stats_every();
    if (every <= 0 || s_rframe % (unsigned)every)
        return;
    double all = 0;
    for (int k = 0; k < NPV; k++) all += s_vs_px[k];
    rt_log("varstat: list %u, step %u: %.0f GS pixels drawn since the last", s_rframe, g_task_steps, all);
    for (int pass = 0; pass < NPV; pass++) {
        int best = -1;
        for (int k = 0; k < NPV; k++)
            if (s_vs_draws[k] && (best < 0 || s_vs_px[k] > s_vs_px[best])) best = k;
        if (best < 0) break;
        rt_log("varstat: %03x draws %u vertices %llu pixels %.0f (%.1f%%)", best, s_vs_draws[best],
               (unsigned long long)s_vs_verts[best], s_vs_px[best], all > 0 ? 100.0 * s_vs_px[best] / all : 0.0);
        s_vs_draws[best] = 0;
        s_vs_verts[best] = 0;
        s_vs_px[best] = 0;
    }
    for (int pass = 0; pass < 24; pass++) {
        VsT *best = NULL;
        for (int k = 0; k < 2048; k++)
            if (s_vst[k].id && s_vst[k].draws && (!best || s_vst[k].px > best->px)) best = &s_vst[k];
        if (!best) break;
        uint32_t id = best->id - 1;
        rt_log("varstat: fbp %05x %03x blend %u draws %u vertices %llu pixels %.0f (%.1f%%)", id >> 12, id & 2047, (id >> 11) & 1,
               best->draws, (unsigned long long)best->verts, best->px, all > 0 ? 100.0 * best->px / all : 0.0);
        best->draws = 0;
    }
    memset(s_vst, 0, sizeof s_vst);
}
#endif
static void blit_with(GLuint prog, GLuint tex, float x0, float x1, float y0, float y1, float u0, float u1, float v0, float v1);
/* (the render thread) the copy the game's flip would have made into the displayed buffer, made now: one draw over
   the picture's area, the deflicker's average, the alpha its blended draws leave (0x40) */
static struct { int on; uint32_t src, dst, w, h; } s_flip_pend;
static void flip_make(void) {
    RTgt *ts = rtarget(s_flip_pend.src, 0, 0), *td = rtarget(s_flip_pend.dst, 0, 0);
    s_flip_pend.on = 0;
    if (!ts || !td || !s_defl_prog)
        return;
    glBindFramebuffer(GL_FRAMEBUFFER, td->fbo);
    glViewport(0, 0, td->pw, td->ph);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_FALSE);
    glUseProgram(s_defl_prog);
    /* (the deflicker's blended pass is itself left out unless IW_DEFLICKER=1: deflicker_pass; then a plain copy, the
       alpha of the opaque pass, 0x80) */
    int keep = deflicker_kept();
    glUniform1f(glGetUniformLocation(s_defl_prog, "u_dv"), keep ? 1.0f / (float)ts->h : 0.0f);
    glUniform1f(glGetUniformLocation(s_defl_prog, "u_a"), keep ? 0.5f : 1.0f);
    /* (GS rows from the bottom of the target's -1..1, as the draws have them) */
    float x1 = -1.0f + 2.0f * (float)s_flip_pend.w / (float)td->w, y1 = -1.0f + 2.0f * (float)s_flip_pend.h / (float)td->h;
    blit_with(s_defl_prog, ts->tex, -1.0f, x1, -1.0f, y1, 0.0f, (float)s_flip_pend.w / (float)ts->w, 0.0f, (float)s_flip_pend.h / (float)ts->h);
    ts->param = 0;
    s_curp = NULL;   /* (use_prog: bound again at the next draw) */
    g_flips_made++;
}
/* (at a list's start) the last list's flip left out: made now if this list needs the displayed buffer */
static void flip_resolve(const List *L) {
    if (!s_flip_pend.on)
        return;
    int need = !(L->flip_at < L->nop && L->flip_src == s_flip_pend.src && L->disp_fbp == s_flip_pend.dst);
    uint32_t end = L->flip_at < L->nop ? L->flip_at : L->nop;
    for (uint32_t i = 0; i < end && !need; i++) {
        const Op *o = &L->op[i];
        if (o->kind == OP_DRAW)
            need = L->st[o->state].fbp == s_flip_pend.dst || L->st[o->state].tex == -2 - (int)s_flip_pend.dst;
        else if (o->kind == OP_COPY_TO_TARGET || o->kind == OP_SNAPSHOT)
            need = (uint32_t)o->slot == s_flip_pend.dst;
    }
    if (need)
        flip_make();
    s_flip_pend.on = 0;
}
static void draw_list(List *L) {
    s_rframe++;
    flip_resolve(L);   /* (before anything of this list touches GL)*/
#ifdef IW_PC_DEBUG
    var_stats_dump();
#endif
    gc_reset();
    s_area_in = area_every() > 0 && (int)area_clock() >= s_area_vlo && (int)area_clock() <= s_area_vhi;   /* (the clock moves on while
                                                                                                         a long list is drawn) */
    tgt_half(L);
    hoist_segments(L, 1);
    shadow_cull(L);
#ifdef IW_PC_DEBUG   /* (PC debugging: not in the profile's build, so that draw_list has the Vita's shape) */
    {   /* IW_TGT_DUMP=fbp,step[,dir] (PC): that target's pixels as the lists before left them, once, at the first list
           from that logic step on (RGBA as a PAM; GL rows bottom up) */
        static int fbp = -2, at;
        static char dir[256];
        if (fbp == -2) {
            fbp = -1;
            const char *e = getenv("IW_TGT_DUMP");
            if (e) { dir[0] = '.'; dir[1] = 0; sscanf(e, "%x,%d,%255s", (unsigned *)&fbp, &at, dir); }
        }
        int copy_ok = 1;   /* IW_TGT_DUMP_COPY=1 (PC): only at a list that copies the frame (a draw into 000 from 070) */
        if (fbp >= 0 && getenv("IW_TGT_DUMP_COPY") && at > 0) {
            copy_ok = 0;
            for (uint32_t i = 0; i < L->nop && !copy_ok; i++)
                copy_ok = L->op[i].kind == OP_DRAW && L->st[L->op[i].state].fbp == 0 && L->st[L->op[i].state].tex == -2 - 0x70;
        }
        if (fbp >= 0 && (int)g_task_steps >= at && copy_ok) {
            for (int i = 0; i < TARGETS; i++)
                if (s_rt[i].used && s_rt[i].fbp == (uint32_t)fbp) {
                    int w = s_rt[i].pw, h = s_rt[i].ph;
                    uint8_t *px = malloc((size_t)w * h * 4);
                    glBindFramebuffer(GL_FRAMEBUFFER, s_rt[i].fbo);
                    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
                    char fn[400];
                    snprintf(fn, sizeof fn, "%s/tgt_%03x_step%u.pam", dir, fbp, g_task_steps);
                    FILE *f = fopen(fn, "wb");
                    if (f) {
                        fprintf(f, "P7\nWIDTH %d\nHEIGHT %d\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n", w, h);
                        fwrite(px, 4, (size_t)w * h, f);
                        fclose(f);
                    }
                    free(px);
                    rt_log("GPU: target %03x dumped (%dx%d) to %s", fbp, w, h, fn);
                }
            fbp = -1;
            {   /* IW_TGT_DUMP_NEXT=fbp (PC): that target too, at the list after (the frame's copy, for one) */
                static int next = 1;
                if (next && getenv("IW_TGT_DUMP_NEXT")) { fbp = (int)strtoul(getenv("IW_TGT_DUMP_NEXT"), NULL, 16); at = 0; }
                next = 0;
            }
        }
    }
    {   /* IW_TGT_LOG=1 (PC): the targets each list draws into and the targets it draws from, when that changes */
        static int on = -1;
        static char last[256];
        if (on < 0) on = getenv("IW_TGT_LOG") != NULL;
        if (on) {
            uint32_t into[8], from[8], ni = 0, nf = 0, ninto[8] = {0};
            for (uint32_t i = 0; i < L->nop; i++) {
                const Op *o = &L->op[i];
                if (o->kind != OP_DRAW) continue;
                const DState *d = &L->st[o->state];
                uint32_t k = 0;
                for (; k < ni && into[k] != d->fbp; k++) ;
                if (k == ni && ni < 8) into[ni++] = d->fbp;
                if (k < 8) ninto[k]++;
                if (d->tex <= -2) {
                    uint32_t f = (uint32_t)(-2 - d->tex), j = 0;
                    for (; j < nf && from[j] != f; j++) ;
                    if (j == nf && nf < 8) from[nf++] = f;
                }
            }
            char buf[256];
            int o = snprintf(buf, sizeof buf, "into");
            for (uint32_t k = 0; k < ni; k++) o += snprintf(buf + o, sizeof buf - o, " %03x(%u)", into[k], ninto[k] > 99 ? 99 : ninto[k]);
            o += snprintf(buf + o, sizeof buf - o, " from");
            for (uint32_t k = 0; k < nf; k++) o += snprintf(buf + o, sizeof buf - o, " %03x", from[k]);
            /* (the op counts change all the time: compared without them) */
            char key[256];
            int ko = snprintf(key, sizeof key, "i");
            for (uint32_t k = 0; k < ni; k++) ko += snprintf(key + ko, sizeof key - ko, " %03x", into[k]);
            ko += snprintf(key + ko, sizeof key - ko, " f");
            for (uint32_t k = 0; k < nf; k++) ko += snprintf(key + ko, sizeof key - ko, " %03x", from[k]);
            if (strcmp(key, last)) {
                strcpy(last, key);
                rt_log("targets: list %u step %u vb %u: %s", s_rframe, g_task_steps, g_frame_count, buf);
            }
        }
    }
#ifdef IW_PC_DEBUG
    {
        static int every = -1;
        if (every < 0) every = getenv("IW_SEG_LOG") ? atoi(getenv("IW_SEG_LOG")) : 0;
        if (every > 0 && s_rframe % (unsigned)every == 0)
            seg_log(L);
    }
    {   /* IW_FILL_LOG=n (PC, with IW_ARENA=0): every n-th list, the pixels its triangles cover (GS pixels, in screens of
           512 x 448: blended and not, into the frame 070 and elsewhere), and the largest few draws; the lists over
           IW_FILL_MIN screens (6) only */
        static int every = -1;
        static float fmin;
        if (every < 0) {
            every = getenv("IW_FILL_LOG") ? atoi(getenv("IW_FILL_LOG")) : 0;
            fmin = getenv("IW_FILL_MIN") ? (float)atof(getenv("IW_FILL_MIN")) : 6.0f;
        }
        if (every > 0 && s_rframe % (unsigned)every == 0) {
            double tot[4] = {0};   /* 070 blended, 070 not, others blended, others not */
            struct { double a; uint32_t i; } top[6] = {{0, 0}};
            for (uint32_t i = 0; i < L->nop; i++) {
                const Op *o = &L->op[i];
                if (o->kind != OP_DRAW || !o->indexed && o->prim != (uint8_t)GL_TRIANGLES)
                    continue;
                const DState *d = &L->st[o->state];
                double a = 0;
                uint32_t nt = o->indexed ? o->icount / 3 : o->count / 3;
                for (uint32_t t = 0; t < nt; t++) {
                    float px[3], py[3];
                    int bad = 0;
                    for (int k = 0; k < 3; k++) {
                        uint32_t vi = o->indexed ? OPIX(L, o)[3 * t + k] : o->first + 3 * t + k;
                        if (o->hv) {
                            if ((o->hv == 1 && s_arena) || o->hv >= 3) { bad = 1; break; }
                            const HV *v = &L->hv[vi];
                            if (v->w <= 0.0f) { bad = 1; break; }
                            px[k] = v->x / v->w - o->xo;
                            py[k] = v->y / v->w - o->yo;
                        } else {
                            px[k] = L->v[vi].x;
                            py[k] = L->v[vi].y;
                        }
                        px[k] = px[k] < d->sx0 ? d->sx0 : px[k] > d->sx1 + 1 ? d->sx1 + 1 : px[k];
                        py[k] = py[k] < d->sy0 ? d->sy0 : py[k] > d->sy1 + 1 ? d->sy1 + 1 : py[k];
                    }
                    if (!bad)
                        a += fabs((double)(px[1] - px[0]) * (py[2] - py[0]) - (double)(px[2] - px[0]) * (py[1] - py[0])) * 0.5;
                }
                a /= 512.0 * 448.0;
                tot[(d->fbp == 0x070 ? 0 : 2) + (d->abe ? 0 : 1)] += a;
                for (int k = 0; k < 6; k++)
                    if (a > top[k].a) {
                        memmove(&top[k + 1], &top[k], (size_t)(5 - k) * sizeof top[0]);
                        top[k].a = a;
                        top[k].i = i;
                        break;
                    }
            }
            if (tot[0] + tot[1] + tot[2] + tot[3] >= fmin) {
                char b[1500];
                int bo = snprintf(b, sizeof b, "fill: list %u step %u: 070 blended %.1f, not %.1f; others %.1f, %.1f screens; largest:", s_rframe, g_task_steps,
                                  tot[0], tot[1], tot[2], tot[3]);
                for (int k = 0; k < 6 && top[k].a > 0; k++) {
                    const Op *o = &L->op[top[k].i];
                    const DState *d = &L->st[o->state];
                    int tw = d->tex >= 0 ? s_slot_wh[d->tex][0] : 0, th = d->tex >= 0 ? s_slot_wh[d->tex][1] : 0;
                    bo += snprintf(b + bo, sizeof b - bo, " [op %u %.2f: fbp %03x tex %d %dx%d hv %u tris %u abe %u (%u%u%u%u) ate %u z %u/%u]", top[k].i, top[k].a, d->fbp, d->tex,
                                   tw, th, o->hv, o->indexed ? o->icount / 3 : o->count / 3, d->abe, d->ba, d->bb, d->bc, d->bd, d->ate, d->ztst, d->zmsk);
                }
                rt_log("%s", b);
            }
        }
    }
    {   /* IW_TRI_HASH=1 (PC, with IW_ARENA=0): each list's triangles hashed in the order drawn (their vertices and the
           state each is drawn with), whatever draws they come in: two ways of making the lists compared by step */
        static int on = -1;
        if (on < 0) on = getenv("IW_TRI_HASH") != NULL;
        if (on) {
            uint64_t h = 1469598103934665603ull;
            uint32_t ntri = 0;
#define TH(p, sz) do { const uint8_t *q_ = (const uint8_t *)(p); for (size_t z_ = 0; z_ < (sz); z_++) h = (h ^ q_[z_]) * 1099511628211ull; } while (0)
            for (uint32_t i = 0; i < L->nop; i++) {
                const Op *o = &L->op[i];
                if (o->kind != OP_DRAW || (o->hv == 1 && s_arena) || o->hv >= 3)
                    continue;
                const DState *d = &L->st[o->state];
                uint32_t nv = o->indexed ? o->icount : o->count;
                for (uint32_t k = 0; k < nv; k++) {
                    uint32_t vi = o->indexed ? OPIX(L, o)[k] : o->first + k;
                    if (k % 3 == 0) { TH(d, sizeof *d); ntri++; }
                    if (o->hv) { TH(&L->hv[vi], 28); TH(&L->hv[vi].r, 4); }
                    else TH(&L->v[vi], 28);
                }
            }
#undef TH
            rt_log("trihash: step %u list %u: %u triangles, %016llx", g_task_steps, s_rframe, ntri, (unsigned long long)h);
        }
    }
    {   /* IW_SPLIT_LOG=n (PC): every n-th list, why its draws are separate: each pair of draws one after the other,
           by what differs between them (the state's fields, the uniforms, the vertices not following on) */
        static int every = -1;
        if (every < 0) every = getenv("IW_SPLIT_LOG") ? atoi(getenv("IW_SPLIT_LOG")) : 0;
        if (every > 0 && s_rframe % (unsigned)every == 0) {
            uint32_t ndraw = 0, nhv = 0, why[8] = {0}, fld[16] = {0}, abab = 0;
            static const char *const fn[16] = {"fb", "tex", "tsuv", "tfx/tcc", "filter/wrap", "atest", "blend", "ztest", "zmsk", "iip", "date", "fog", "mask", "scissor", "", ""};
            const Op *p = NULL, *pp = NULL;
            for (uint32_t i = 0; i < L->nop; i++) {
                const Op *o = &L->op[i];
                if (o->kind != OP_DRAW) { p = pp = NULL; continue; }
                ndraw++;
                nhv += o->hv != 0;
                if (p) {
                    const DState *a = &L->st[p->state], *b = &L->st[o->state];
                    int sd = memcmp(a, b, sizeof *a) != 0;
                    if (sd) {
                        why[0]++;
                        fld[0] += a->fbp != b->fbp || a->fbw != b->fbw;
                        fld[1] += a->tex != b->tex;
                        fld[2] += a->tsu != b->tsu || a->tsv != b->tsv || a->tov != b->tov;
                        fld[3] += a->tfx != b->tfx || a->tcc != b->tcc;
                        fld[4] += a->linear != b->linear || a->wrap_s != b->wrap_s || a->wrap_t != b->wrap_t;
                        fld[5] += a->ate != b->ate || a->atst != b->atst || a->aref != b->aref || a->afail != b->afail;
                        fld[6] += a->abe != b->abe || a->ba != b->ba || a->bb != b->bb || a->bc != b->bc || a->bd != b->bd || a->fix != b->fix;
                        fld[7] += a->zte != b->zte || a->ztst != b->ztst;
                        fld[8] += a->zmsk != b->zmsk;
                        fld[9] += a->iip != b->iip;
                        fld[10] += a->date != b->date;
                        fld[11] += a->fge != b->fge || a->fog_r != b->fog_r || a->fog_g != b->fog_g || a->fog_b != b->fog_b;
                        fld[12] += a->mask_r != b->mask_r || a->mask_g != b->mask_g || a->mask_b != b->mask_b || a->mask_a != b->mask_a;
                        fld[13] += a->sx0 != b->sx0 || a->sx1 != b->sx1 || a->sy0 != b->sy0 || a->sy1 != b->sy1;
                        if (pp && !memcmp(&L->st[pp->state], b, sizeof *b)) abab++;   /* (back to the state two draws ago) */
                    } else if (p->hv != o->hv || p->prim != o->prim || p->indexed != o->indexed)
                        why[1]++;
                    else if (o->hv && (p->xo != o->xo || p->yo != o->yo || p->zs != o->zs))
                        why[2]++;
                    else if (o->hv && (p->cull != o->cull || p->stu != o->stu))
                        why[3]++;
                    else if (o->hv && p->first + p->count != o->first)
                        why[4]++;
                    else
                        why[5]++;
                }
                pp = p;
                p = o;
            }
            char buf[1024];
            int bo = snprintf(buf, sizeof buf, "split: list %u: %u draws (%u homogeneous); apart by the state %u (back to the one two before %u: ", s_rframe, ndraw, nhv, why[0], abab);
            for (int k = 0; k < 14; k++) if (fld[k]) bo += snprintf(buf + bo, sizeof buf - bo, "%s %u ", fn[k], fld[k]);
            snprintf(buf + bo, sizeof buf - bo, "), the kind %u, offsets / depth scale %u, cull / stu %u, vertices not following %u, nothing %u",
                     why[1], why[2], why[3], why[4], why[5]);
            rt_log("%s", buf);
        }
    }
#endif
#endif
    /* every vertex of the frame, once */
    glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(L->nv * sizeof(V)), L->v, GL_STREAM_DRAW);
    if (L->nix) {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_ibo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(L->nix * sizeof(uint32_t)), L->ix, GL_STREAM_DRAW);
    }
    if (L->nhv) {
        glBindBuffer(GL_ARRAY_BUFFER, s_hvbo);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(L->nhv * sizeof(HV)), L->hv, GL_STREAM_DRAW);
    }
    if (L->nraw) {
        glBindBuffer(GL_ARRAY_BUFFER, s_rawbo);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(L->nraw * 48u), L->raw, GL_STREAM_DRAW);
    }
#ifndef PLATFORM_VITA
    arena_host_upload(L);
#endif
    s_ebo_cur = 0;   /* (bound again at the first indexed draw) */
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnableVertexAttribArray(2);
    glEnableVertexAttribArray(3);
    glEnableVertexAttribArray(4);
    int cur_fmt = -1;   /* the vertex arrays set up for: 0 the general vertices, 1 the homogeneous ones */
#define VERTEX_FORMAT(f) do { if (cur_fmt != (f)) { cur_fmt = (f); vertex_format(f); } } while (0)
    glActiveTexture(GL_TEXTURE0);
    RTgt *cur = NULL;
    uint32_t cur_state = ~0u;
    int cur_box = -1, cur_nk = 0, nat_bad = 0;
    int ate_eff = 0, atst_eff = 0, two_pass = 0, date3 = 0, sharp = 0;
    GLboolean d3m[4] = {0};   /* (date3: the colour pass's masks, RGB and depth) */
    uint32_t nop_end = L->flip_at < L->nop ? L->flip_at : L->nop;   /* (the game's flip left out: flip_detect) */
    L->flip_left = nop_end < L->nop;
    if (L->flip_left) {
        s_flip_pend.on = 1;
        s_flip_pend.src = L->flip_src;
        s_flip_pend.dst = L->disp_fbp;
        s_flip_pend.w = L->disp_w;
        s_flip_pend.h = L->disp_h;
        g_flips_elided++;
    }
    for (uint32_t i = 0; i < nop_end; i++) {
        Op *o = &L->op[i];
#ifdef PLATFORM_VITA
        if (__builtin_expect(s_mip_wait, 0) && o->kind != OP_UPLOAD && o->kind != OP_FREE) {
            sceGxmTransferFinish();
            s_mip_wait = 0;
        }
#endif
        if (o->kind == OP_UPLOAD) {
            uint64_t tx0 = rt_now_us();
            g_rt_uploads++;
            if (!s_slot_tex[o->slot]) {
                GLuint t;
                glGenTextures(1, &t);
                s_slot_tex[o->slot] = (GLint)t;
                s_slot_param[o->slot] = 0;
            }
            gc_tex((GLuint)s_slot_tex[o->slot]);
            glGetError();
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)o->w, (GLsizei)o->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, o->pixels);
            {   /* (build 259: a texture the GPU's memory had no room for, logged: the planet scene's black screen and
                   crash, players' reports) */
                GLenum ge = glGetError();
                static unsigned n_err;
                if (ge != GL_NO_ERROR && n_err++ < 20) {
                    char mi[160];
                    GsGpu_MemInfo(mi, (int)sizeof mi);
                    rt_log("GPU: texture %ux%u (slot %d) not made: GL error %x%s", o->w, o->h, o->slot, ge, mi);
                }
            }
            s_slot_wh[o->slot][0] = (uint16_t)o->w;
            s_slot_wh[o->slot][1] = (uint16_t)o->h;
            s_slot_mip[o->slot] = 0;
            if (o->hv && mip_3d()) {
                glGenerateMipmap(GL_TEXTURE_2D);
#ifdef PLATFORM_VITA
                /* (vitaGL makes the levels with the GPU's transfer engine, sceGxmTransferDownscale, given no sync object:
                   nothing orders those transfers before the scene that reads them, so a texture uploaded and drawn in
                   the same picture could be read from levels still being written, garbage for a picture where its
                   smaller levels show (the far ground as a stage loads, a texture uploaded again in a fight). The
                   transfers are waited for before the next op that is not an upload (s_mip_wait): once for a run of
                   uploads, tens of them as a stage loads.) */
                s_mip_wait = 1;
#endif
                s_slot_mip[o->slot] = 1;
                g_rt_mips++;
            }
#ifdef IW_PC_DEBUG
            if (area_every() > 0 && s_area_vhi && s_area_in) {
                uint32_t a0 = 0, hh = 2166136261u;
                for (uint32_t k = 0; k < o->w * o->h; k++) { a0 += (o->pixels[k] >> 24) == 0; hh = (hh ^ o->pixels[k]) * 16777619u; }
                rt_log("area: list %u op %u: upload slot %d %ux%u tbp %04x psm %02x cbp %04x, %u pixels alpha 0, hash %08x",
                       s_rframe, i, o->slot, o->w, o->h, o->x & 0xffff, o->x >> 16, o->y, a0, hh);
            }
#endif
            cur_state = ~0u;
            g_rt_opx_us += rt_now_us() - tx0;
            continue;
        }
        if (o->kind == OP_FREE) {
            if (s_slot_tex[o->slot]) {
                GLuint t = (GLuint)s_slot_tex[o->slot];
                if (G.tex == t) G.tex = ~0u;
                glDeleteTextures(1, &t);
                s_slot_tex[o->slot] = 0;
                s_slot_param[o->slot] = 0;
            }
            continue;
        }
        if (o->kind == OP_SNAPSHOT) {   /* (GsGpu_ReadBack) the target's picture, rows 0 to the read's end, copied */
            uint64_t tx0 = rt_now_us();
            RTgt *src = rtarget((uint32_t)o->slot, 0, 0);
            if (src && s_copy_prog) {
                int rows = rsy((int)(o->y + o->h));
                if (rows > src->ph) rows = src->ph;
                if (!s_snap_tex || s_snap_w != src->pw || s_snap_h < rows) {
                    if (s_snap_fbo) glDeleteFramebuffers(1, &s_snap_fbo);
                    if (s_snap_tex) glDeleteTextures(1, &s_snap_tex);
                    s_snap_w = src->pw;
                    s_snap_h = rows;
                    glGenTextures(1, &s_snap_tex);
                    glBindTexture(GL_TEXTURE_2D, s_snap_tex);
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, s_snap_w, s_snap_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
                    glGenFramebuffers(1, &s_snap_fbo);
                    glBindFramebuffer(GL_FRAMEBUFFER, s_snap_fbo);
                    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_snap_tex, 0);
                    rt_log("GPU: a copy for read back pictures, %dx%d", s_snap_w, s_snap_h);
                }
                glBindFramebuffer(GL_FRAMEBUFFER, s_snap_fbo);
                glViewport(0, 0, s_snap_w, s_snap_h);
                glDisable(GL_SCISSOR_TEST);
                copy_quad(src->tex, -1.0f, 1.0f, -1.0f, -1.0f + 2.0f * (float)rows / (float)s_snap_h, 0.0f, 1.0f, 0.0f,
                          (float)rows / (float)src->ph);
                s_snap_rows = rows;
                src->param = 0;   /* (its filter changed: set again at its next read) */
                g_rt_snaps++;
            }
            gc_reset();
            cur = NULL;
            cur_fmt = -1;
            cur_state = ~0u;
            g_rt_opx_us += rt_now_us() - tx0;
            continue;
        }
        if (o->kind == OP_COPY_TO_TARGET) {
            uint64_t tx0 = rt_now_us();
            g_rt_copies++;
            RTgt *t = rtarget((uint32_t)o->slot, (uint32_t)(s_tgt[target_find((uint32_t)o->slot) >= 0 ? target_find((uint32_t)o->slot) : 0].fbw), 1);
            gc_reset();   /* (a new target sets state of its own) */
            cur_fmt = -1;
            if (o->count == 2) {   /* the read back picture written in again (GsGpu_Transfer): GsGpu_ReadBack's copy */
                target_region(t, (int)(o->y + o->h) - 1);
#ifdef PLATFORM_VITA
                vglFramebufferDepthMode(t->fbo, GL_FALSE, GL_FALSE);   /* (its depth neither read nor written: kept as it is) */
#endif
                glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
                glViewport(0, 0, t->pw, t->ph);
                int x0 = rsx((int)o->x), y0 = rsy((int)o->y), x1 = rsx((int)(o->x + o->w)), y1 = rsy((int)(o->y + o->h));
                if (x1 > t->pw) x1 = t->pw;
                if (y1 > t->ph) y1 = t->ph;
                if (x1 > x0 && y1 > y0 && s_snap_tex && s_snap_w == t->pw) {
                    glEnable(GL_SCISSOR_TEST);
                    glScissor(x0, y0, x1 - x0, y1 - y0);
                    copy_quad(s_snap_tex, -1.0f, 1.0f, -1.0f, -1.0f + 2.0f * (float)s_snap_h / (float)t->ph, 0.0f, 1.0f, 0.0f, 1.0f);
                }
                gc_reset();
                cur = NULL;
                cur_fmt = -1;
                cur_state = ~0u;
                g_rt_opx_us += rt_now_us() - tx0;
                continue;
            }
            if (o->count == 1) {   /* a fill (GsGpu_Transfer): the target cleared to that colour in the rectangle */
                g_rt_fills++;
                target_region(t, (int)(o->y + o->h) - 1);
#ifdef PLATFORM_VITA
                vglFramebufferDepthMode(t->fbo, GL_FALSE, GL_FALSE);   /* (its depth neither read nor written: kept as it is) */
#endif
                glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
                glViewport(0, 0, t->pw, t->ph);
                int x0 = rsx((int)o->x), y0 = rsy((int)o->y), x1 = rsx((int)(o->x + o->w)), y1 = rsy((int)(o->y + o->h));
                if (x1 > t->pw) x1 = t->pw;
                if (y1 > t->ph) y1 = t->ph;
                if (x1 > x0 && y1 > y0) {
                    uint32_t c = o->first;
                    float a = (float)(c >> 24) / 128.0f;   /* (the GS's 0x80 is 1.0 here) */
                    glEnable(GL_SCISSOR_TEST);
                    glScissor(x0, y0, x1 - x0, y1 - y0);
                    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                    glClearColor((float)(c & 255) / 255.0f, (float)(c >> 8 & 255) / 255.0f, (float)(c >> 16 & 255) / 255.0f, a > 1.0f ? 1.0f : a);
                    glClear(GL_COLOR_BUFFER_BIT);
                }
                gc_reset();
                cur = NULL;   /* (the next draw binds its target again, a scene of its own) */
                cur_state = ~0u;
                g_rt_opx_us += rt_now_us() - tx0;
                continue;
            }
            gc_tex(t->tex);
            if (s_rsx == 1.0f && s_rsy == 1.0f) {
                glTexSubImage2D(GL_TEXTURE_2D, 0, (GLint)o->x, (GLint)o->y, (GLsizei)o->w, (GLsizei)o->h, GL_RGBA,
                                GL_UNSIGNED_BYTE, o->pixels);
            } else {   /* (the pixels at the target's scale, each repeated: nearest) */
                int x0 = rsx((int)o->x), y0 = rsy((int)o->y), x1 = rsx((int)(o->x + o->w)), y1 = rsy((int)(o->y + o->h));
                if (x1 > t->pw) x1 = t->pw;
                if (y1 > t->ph) y1 = t->ph;
                int sw = x1 - x0, sh = y1 - y0;
                uint32_t *px = sw > 0 && sh > 0 ? malloc((size_t)sw * sh * 4) : NULL;
                if (px) {
                    for (int yy = 0; yy < sh; yy++) {
                        int sy = (int)((float)(yy + y0) / s_rsy) - (int)o->y;
                        sy = sy < 0 ? 0 : sy >= (int)o->h ? (int)o->h - 1 : sy;
                        for (int xx = 0; xx < sw; xx++) {
                            int sx = (int)((float)(xx + x0) / s_rsx) - (int)o->x;
                            sx = sx < 0 ? 0 : sx >= (int)o->w ? (int)o->w - 1 : sx;
                            px[yy * sw + xx] = o->pixels[sy * (int)o->w + sx];
                        }
                    }
                    glTexSubImage2D(GL_TEXTURE_2D, 0, x0, y0, sw, sh, GL_RGBA, GL_UNSIGNED_BYTE, px);
                    free(px);
                }
            }
            cur_state = ~0u;
            g_rt_opx_us += rt_now_us() - tx0;
            continue;
        }
        const DState *d = &L->st[o->state];
#ifdef IW_PC_DEBUG
        {   /* IW_SKIP_TEX=a,b,... (PC, finding what draws something): draws from those texture slots not drawn */
            static int skip[16], nskip = -1;
            if (nskip < 0) {
                nskip = 0;
                const char *e = getenv("IW_SKIP_TEX");
                while (e && *e && nskip < 16) { skip[nskip++] = (int)strtol(e, (char **)&e, 10); while (*e == ',') e++; }
            }
            int sk = 0;
            for (int k = 0; k < nskip; k++) sk |= d->tex == skip[k];
            if (sk) continue;
        }
#endif
        if (deflicker_pass(L, i)) {
            g_rt_deflicker++;
            continue;
        }
        if (noop_draw(L, i)) {
            g_rt_noop++;
            g_pic_noop++;
            continue;
        }
        float zclear_v = 0.0f;
        int zclear = zclear_draw(L, i, &zclear_v);
        {   /* the draw's vertices with and without their box (the fragment program variant, below) */
            int bm = PV_BOX2;
            if (o->hv >= 3) {   /* (native: GsGpu_NV looked at its q's) */
                if (d->tex != -1 && hv_qw1_on() && !hv_mip_sampled(d) && o->q1)
                    bm = PV_BOX3, g_rt_qw1++;
            } else if (o->hv && d->tex != -1 && hv_qw1_on() && !hv_mip_sampled(d)) {
                /* A homogeneous draw whose q times w is 1 at every vertex (the VU programs' ST * Q with Q = 1 / W: most
                   of them): its interpolated q is 1 everywhere, so the coordinates need no division, and the fragment
                   program reads the texture with them as they come (PV_BOX3: a read the GPU starts before the program
                   runs, not one it computes, as the 2D draws' since build 6x). Not with the mipmaps' LOD bias (that read
                   is the shader's own). IW_HV_QW1=0: not. */
                const HV *hv0 = o->hv == 1 && s_arena ? s_arena : L->hv;
                uint32_t k = 0;
                if (hv0)
                    for (; k < o->count; k++) {
                        const HV *v = &hv0[o->first + k];
                        float z = o->stu ? v->q : v->q * v->w;
                        if (!(z > 0.99998f && z < 1.00002f))
                            break;
                    }
                if (hv0 && k == o->count)
                    bm = PV_BOX3, g_rt_qw1++;
            }
            if (!o->hv && d->tex != -1) {
                uint32_t n = o->indexed ? o->icount : o->count, with = 0, q1 = 0;
                for (uint32_t k = 0; k < n; k++) {
                    const V *v = o->indexed ? &L->v[OPIX(L, o)[k]] : &L->v[o->first + k];
                    with += v->pad[0] != 0;
                    q1 += v->q == 1.0f;
                }
                bm = with == n ? PV_BOX1 : with == 0 ? (q1 == n ? PV_BOX3 : PV_BOX2) : 0;
            }
            if (bm != cur_box) {
                cur_box = bm;
                cur_state = ~0u;   /* (another program: the state set again) */
            }
            int nk = o->hv >= 3 ? o->nk : 0;
            if (nk != cur_nk) {
                cur_nk = nk;
                cur_state = ~0u;
            }
        }
        if (o->state != cur_state) {
            cur_state = o->state;
            RTgt *t = rtarget(d->fbp, d->fbw, 1);
            if (t != cur)
                scene_plan(L, i, t);
            target_region(t, d->sy1);
            if (t != cur) {
                if (!cur || t->fbo != cur->fbo) {
                    gc_reset();   /* (a new target may have been made: rtarget sets state of its own) */
                    cur_fmt = -1;
                }
                cur = t;
                g_rt_switches++;
                glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
                glViewport(0, 0, t->pw, t->ph);
            }
            /* the fragment program for this state (the alpha test as worked out below: on unless it always passes,
               or never passes with AFAIL writing) */
            {
                int key = 0;
                if (d->tex != -1)
                    key = PV_TEX | (d->tfx & 3) * PV_TFX | (d->tcc ? PV_TCC : 0);
                if (d->fge)
                    key |= PV_FOG;
                if (d->ate && d->atst != 1 && !(d->afail != 0 && d->atst == 0))
                    key |= PV_ATE;
                if (key & PV_TEX)
                    key |= cur_box;
                if (d->abe && d->bc == 2)
                    key |= PV_FIX;
                if (date_mode(d) == 2)
                    key |= PV_PREMUL;
                sharp = 0;
                if ((key & PV_BOX3) == PV_BOX1 && d->tex >= 0 && !d->linear && sharp_2d() && prog_for(key | PV_SHARP) == &s_var[key | PV_SHARP]) {
                    key |= PV_SHARP;
                    sharp = 1;
                }
                if (cur_nk) {
                    Prog *np = prog_for_nat(cur_nk, key);
                    nat_bad = np == NULL;
                    use_prog(np ? np : prog_for(key));
                } else {
                    nat_bad = 0;
                    use_prog(prog_for(key));
                }
#ifdef IW_PC_DEBUG
                s_draw_key = key;
#endif
            }
            /* positions are in target pixels: -1..1 in the vertex shader */
            gc_u2(U_XY, 2.0f / (float)target_width(d->fbw), 2.0f / (float)TGT_H);
            gc_cap(GL_SCISSOR_TEST, &G.scissor_on, 1);
            {
                GLint sx0 = rsx(d->sx0), sy0 = rsy(d->sy0);
                GLint sc[4] = {sx0, sy0, d->sx1 >= d->sx0 ? rsx(d->sx1 + 1) - sx0 : 0, d->sy1 >= d->sy0 ? rsy(d->sy1 + 1) - sy0 : 0};
                if (memcmp(sc, G.sc, sizeof sc)) { memcpy(G.sc, sc, sizeof sc); glScissor(sc[0], sc[1], sc[2], sc[3]); }
            }
            gc_blend(d);
            {
                GLenum f = 0;
                int on = 1;
                if (d->ztst == 0) f = GL_NEVER;
                else if (d->ztst == 1 && d->zmsk) on = 0;
                else f = d->ztst == 1 ? GL_ALWAYS : d->ztst == 2 ? GL_GEQUAL : GL_GREATER;
                gc_cap(GL_DEPTH_TEST, &G.depth_on, on);
                if (on && G.dfunc != f) { G.dfunc = f; glDepthFunc(f); }
            }
            /* the alpha test with TEST.AFAIL: what a failing pixel still writes (frame buffer only, depth only, RGB
               only). "Never" with AFAIL is a plain draw with fewer writes (the HUD draws that way); a real test with
               AFAIL takes a second pass with the opposite test and the failing pixels' writes. */
            ate_eff = d->ate && d->atst != 1;
            atst_eff = d->atst;
            two_pass = 0;
            {
                GLboolean r = !d->mask_r, g = !d->mask_g, b = !d->mask_b, a = !d->mask_a, z = !d->zmsk;
                if (ate_eff && d->afail != 0) {
                    if (d->atst == 0) {
                        ate_eff = 0;
                        if (d->afail == 1) z = GL_FALSE;
                        else if (d->afail == 2) r = g = b = a = GL_FALSE;
                        else { a = GL_FALSE; z = GL_FALSE; }
                    } else {
                        two_pass = d->afail;
                    }
                }
                date3 = !two_pass && date_mode(d) == 3;
                if (date3) {
                    d3m[0] = r; d3m[1] = g; d3m[2] = b; d3m[3] = z;
                    a = GL_FALSE;
                }
                gc_masks(r, g, b, a, z);
            }
            if (d->tex == -1) {
                gc_u1(U_TEXTURED, 0.0f);
                gc_tex(s_white);
            } else {
                GLuint tex;
                float su = 1, sv = 1, ov = 0;
                uint32_t *param = NULL, want;
                if (d->tex >= 0) {
                    tex = (GLuint)s_slot_tex[d->tex];
                    param = &s_slot_param[d->tex];
                    want = 1u << 31 | (d->linear | sharp) | (uint32_t)d->wrap_s << 1 | (uint32_t)d->wrap_t << 3;
                    if (o->hv && hv_mip_sampled(d))
                        want |= 1u << 6;   /* (mip_3d: read from its mipmaps; IW_AB=mip: by turns not) */
                    if (sharp)
                        gc_u2(U_TSZ, (float)s_slot_wh[d->tex][0], (float)s_slot_wh[d->tex][1]);
                } else if (d->tex == TEX_MOVIE) {
                    tex = movie_gl_texture();
                    if (!tex)
                        tex = s_black;
                    want = 0;
                    su = d->tsu;
                    sv = d->tsv;
                    float k = movie_keep();
                    if (k < 1.0f) {
                        /* the middle k of the picture's height across the game's whole sprite */
#ifdef PLATFORM_VITA
                        float vh = (float)g_movie_ph / (float)movie_pot((uint32_t)g_movie_ph);
#else
                        float vh = 1.0f;
#endif
                        sv *= k;
                        ov = vh * (1.0f - k) * 0.5f;
                    }
                } else {
                    g_rt_tgtsamples++;
#ifdef IW_PC_DEBUG
                    {   /* (PC: a draw that reads the target it draws into; the GL leaves that undefined) */
                        static unsigned nself;
                        extern volatile uint32_t g_task_steps;
                        if ((uint32_t)(-2 - d->tex) == d->fbp && (nself++ < 40 || nself % 1000 == 0))
                            rt_log("GPU: a draw reads its own target %03x (%u so far; step %u, op %u, %u vertices, abe %u %u%u%u%u fix %02x)",
                                   d->fbp, nself, g_task_steps, i, o->count, d->abe, d->ba, d->bb, d->bc, d->bd, d->fix);
                    }
#endif
                    RTgt *src = rtarget((uint32_t)(-2 - d->tex), 0, 0);
                    tex = src ? src->tex : s_white;
                    param = src ? &src->param : NULL;
                    want = 1u << 31 | d->linear | 1u << 5;
                    su = d->tsu;
                    sv = d->tsv;
                    ov = d->tov;
                }
                gc_tex(tex);
                if (d->tex == TEX_MOVIE) {
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                } else if (!param || *param != want) {
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, want & 64 ? (mip_3d() == 2 ? GL_LINEAR_MIPMAP_NEAREST : GL_LINEAR_MIPMAP_LINEAR) :
                                    want & 1 ? GL_LINEAR : GL_NEAREST);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, want & 1 ? GL_LINEAR : GL_NEAREST);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, d->tex >= 0 ? wrap_mode(d->wrap_s) : GL_CLAMP_TO_EDGE);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, d->tex >= 0 ? wrap_mode(d->wrap_t) : GL_CLAMP_TO_EDGE);
                    if (param) *param = want;
                }
                gc_u1(U_TEXTURED, 1.0f);
                gc_u3(U_TSCALE, su, sv, ov);
            }
            gc_u1(U_TFX, (float)d->tfx);
            gc_u1(U_TCC, (float)d->tcc);
            gc_u1(U_ATE, (float)ate_eff);
            gc_atest(atst_eff, d->aref);
            gc_u1(U_FIX, (d->abe && d->bc == 2) ? (float)d->fix / 128.0f : -1.0f);
            gc_u4(U_FOG, (float)d->fog_r / 255.0f, (float)d->fog_g / 255.0f, (float)d->fog_b / 255.0f, (float)d->fge);
            {   /* the vertex colour's factors for the texture function (k_fs's comment) */
                const float k = 255.0f / 128.0f;
                if (d->tex == -1) gc_u4(U_CMUL, 1.0f, 1.0f, 1.0f, k);
                else if ((d->tfx & 3) == 0) gc_u4(U_CMUL, k, k, k, d->tcc ? k * k : k);
                else if ((d->tfx & 3) == 1) gc_u4(U_CMUL, 1.0f, 1.0f, 1.0f, k);
                else gc_u4(U_CMUL, k, k, k, 1.0f);
            }
        }
        GLenum mode = o->prim == (uint8_t)GL_TRIANGLES ? GL_TRIANGLES : o->prim == (uint8_t)GL_LINES ? GL_LINES : GL_POINTS;
        VERTEX_FORMAT(o->hv);
        if (o->hv) {
            float zsc, zof;
            zofs(o, d, &zsc, &zof);
            gc_u4(U_OFS, o->xo, o->yo, zsc, zof);
        } else if (s_zdirect)
            gc_u4(U_OFS, 0.0f, 0.0f, 1.0f, 0.0f);
        else
            gc_u4(U_OFS, 0.0f, 0.0f, 2.0f, 1.0f);
        gc_u1(U_HV, o->hv ? (o->stu ? 2.0f : 1.0f) : 0.0f);
        gc_cap(GL_CULL_FACE, &G.cull_on, o->hv && o->cull);
        if (o->hv >= 3) {   /* (native: the op's constants) */
#ifdef IW_PC_DEBUG
            static int nv_skip = -1;   /* (IW_NV_SKIP=1, PC: native draws left out, to see that they are drawn) */
            if (nv_skip < 0) nv_skip = getenv("IW_NV_SKIP") != NULL;
            if (nv_skip) continue;
#endif
            if (nat_bad)
                continue;
            const NvHead *nu = &L->nu[o->nat];
            {   /* (build 214, IW_NV_UNIF=1: a test of the fighters' flicker on the Vita: every native draw's constants
                   sent again, so that vitaGL takes a fresh uniform buffer for each, none left to an earlier one) */
                static int unif = -1;
                if (unif < 0) {
                    unif = getenv("IW_NV_UNIF") && atoi(getenv("IW_NV_UNIF")) != 0;
                    if (unif)
                        rt_log("GPU: native draws' constants sent at every draw (IW_NV_UNIF)");
                }
                if (unif)
                    memset(s_curp->u[U_M0], 0xFF, sizeof s_curp->u[U_M0]);
            }
            gc_u4(U_M0, nu->m[0][0], nu->m[0][1], nu->m[0][2], nu->m[0][3]);
            gc_u4(U_M1, nu->m[1][0], nu->m[1][1], nu->m[1][2], nu->m[1][3]);
            gc_u4(U_M2, nu->m[2][0], nu->m[2][1], nu->m[2][2], nu->m[2][3]);
            gc_u4(U_M3, nu->m[3][0], nu->m[3][1], nu->m[3][2], nu->m[3][3]);
            if (o->nk == NV_STAGE || o->nk == NV_STAGEF || o->nk == NV_STAGEU)
                gc_u4(U_NC, nu->c[0], nu->c[1], nu->c[2], nu->c[3]);
            else
                gc_u4(U_NC, (float)((int32_t)nu->c[0] & 0xFF) / 255.0f, (float)((int32_t)nu->c[1] & 0xFF) / 255.0f,
                      (float)((int32_t)nu->c[2] & 0xFF) / 255.0f, (float)((int32_t)nu->c[3] & 0xFF) / 255.0f);
            if (o->nk == NV_CEL)
                gc_u4(U_L0, nu->l[0][0], nu->l[1][0], nu->l[2][0], nu->l[3][0]);
            else if (o->nk == NV_STAGEF)
                gc_u4(U_L0, nu->l[0][0], nu->l[0][1], nu->l[0][2], nu->l[0][3]);
            else if (o->nk == NV_PROJ) {   /* (build 228: VF5-8, the s t q matrix's columns) */
                gc_u4(U_L0, nu->l[0][0], nu->l[0][1], nu->l[0][2], nu->l[0][3]);
                gc_u4(U_L1, nu->l[1][0], nu->l[1][1], nu->l[1][2], nu->l[1][3]);
                gc_u4(U_L2, nu->l[2][0], nu->l[2][1], nu->l[2][2], nu->l[2][3]);
                gc_u4(U_L3, nu->l[3][0], nu->l[3][1], nu->l[3][2], nu->l[3][3]);
            }
            if (o->nk == NV_CEL || o->nk == NV_OUTLINE || o->nk == NV_STAGEU)
                gc_u2(U_NK, nu->k[0], nu->k[1]);
            gc_u1(U_NFOG, (float)((nu->fog >> 4) & 0xFFu) / 255.0f);
            g_rt_nat_draws++;
        }
#define DRAW_OP() (o->indexed ? (ebo_for(o), glDrawElements(o->prim == (uint8_t)GL_TRIANGLE_STRIP ? GL_TRIANGLE_STRIP : GL_TRIANGLES, (GLsizei)o->icount, GL_UNSIGNED_INT, (const void *)(uintptr_t)(o->ifirst * 4u))) \
                              : glDrawArrays(mode, (GLint)o->first, (GLsizei)o->count))
        if (date3) {   /* (date_mode's two passes: the frame's alpha made P * As, then the colour blended by it) */
            gc_masks(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE, GL_FALSE);
            gc_blendf(GL_FUNC_ADD, GL_FUNC_ADD, GL_ZERO, GL_ONE, d->date == 1 ? GL_ONE_MINUS_DST_ALPHA : GL_DST_ALPHA, GL_ZERO);
            DRAW_OP();
            g_rt_date2++;
            gc_masks(d3m[0], d3m[1], d3m[2], GL_FALSE, d3m[3]);
            gc_blend(d);
        }
        if (zclear) {   /* (zclear_draw: the scissor, the depth mask and the target as the draw has them) */
            glClearDepthf(zclear_value(zclear_v));
            glClear(GL_DEPTH_BUFFER_BIT);
            g_rt_zclears++;
            g_pic_zclr++;
        } else {
            DRAW_OP();
        }
        prof_op_done(i);
#ifdef IW_PC_DEBUG
        if (var_stats_every() > 0 && !zclear)
            var_stat(L, o, d);
#endif
        {   /* IW_GPU_AREA=n: every n-th list, each draw's target, texture, vertex count and the area it covers */
            int every = area_every(), vlo = s_area_vlo, vhi = s_area_vhi;
            if (every > 0 && s_rframe % (unsigned)every == 0 && o->hv && vhi &&
                s_area_in)
                rt_log("area: list %u op %u: hv%u fbp %03x tex %d count %u icount %u%s abe %u (%u%u%u%u) z %u/%u ate %u/%u/%u/%u tcc %u tfx %u cull %u zs %.6f",
                       s_rframe, i, o->hv, d->fbp, d->tex, o->count, o->icount, o->indexed ? " indexed" : "", d->abe, d->ba, d->bb, d->bc,
                       d->bd, d->ztst, d->zmsk, d->ate, d->atst, d->aref, d->afail, d->tcc, d->tfx, o->cull, o->zs);
            if (every > 0 && s_rframe % (unsigned)every == 0 && o->hv && o->hv < 3 && vhi && s_area_in && !s_arena && o->count) {   /* (its vertices on the screen, GS pixels; the alpha) */
                float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f, s0 = 1e9f, s1 = -1e9f, t0 = 1e9f, t1 = -1e9f;
                unsigned a0 = 255, a1 = 0;
                for (uint32_t k = 0; k < o->count; k++) {
                    const HV *v = &L->hv[o->first + k];
                    float w = v->w != 0.0f ? v->w : 1.0f, x = v->x / w - o->xo, y = v->y / w - o->yo;
                    float sv = o->stu ? v->s : v->s / (v->q != 0.0f ? v->q : 1.0f), tv = o->stu ? v->t : v->t / (v->q != 0.0f ? v->q : 1.0f);
                    if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y;
                    if (sv < s0) s0 = sv; if (sv > s1) s1 = sv; if (tv < t0) t0 = tv; if (tv > t1) t1 = tv;
                    if (v->a < a0) a0 = v->a; if (v->a > a1) a1 = v->a;
                }
                rt_log("area: list %u op %u: hv x %.1f-%.1f y %.1f-%.1f st %.3f-%.3f %.3f-%.3f alpha %u-%u mask %u%u%u%u fge %u linear %u date %u",
                       s_rframe, i, x0, x1, y0, y1, s0, s1, t0, t1, a0, a1, d->mask_r, d->mask_g, d->mask_b, d->mask_a, d->fge, d->linear, d->date);
            }
            if (every > 0 && s_rframe % (unsigned)every == 0 && !o->hv &&
                (!vhi || s_area_in)) {
                static unsigned said = ~0u;
                if (said != s_rframe) {
                    said = s_rframe;
                    rt_log("area: list %u at vb %u step %u, %u ops", s_rframe, g_frame_count, g_task_steps, L->nop);
                }
                float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f, z0 = 1e30f, z1 = -1e30f;
                uint32_t n = o->indexed ? o->icount : o->count, a1 = 0;
                for (uint32_t k = 0; k < n; k++) {
                    const V *v = o->indexed ? &L->v[OPIX(L, o)[k]] : &L->v[o->first + k];
                    if (v->x < x0) x0 = v->x;
                    if (v->x > x1) x1 = v->x;
                    if (v->y < y0) y0 = v->y;
                    if (v->y > y1) y1 = v->y;
                    if (v->z < z0) z0 = v->z;
                    if (v->z > z1) z1 = v->z;
                    if (v->a > a1) a1 = v->a;
                }
                rt_log("area: list %u op %u: z %.6f-%.6f, alpha up to %u", s_rframe, i, z0, z1, a1);
                const V *v0 = o->indexed ? &L->v[OPIX(L, o)[0]] : &L->v[o->first];
                rt_log("area: list %u op %u: fbp %03x fbw %u tex %d prim %u %u vertices%s, x %.2f-%.2f y %.2f-%.2f (%.0f px) abe %u (%u%u%u%u) tfx %u tcc %u ate %u/%u/%u/%u z %u/%u mask %u%u%u%u fge %u st0 %.4f %.4f %.4f rgba %u %u %u %u linear %u wrap %u%u date %u sharp %u",
                       s_rframe, i, d->fbp, d->fbw, d->tex, o->prim, n, v0->pad[1] == 6 ? " (sprites)" : "", x0, x1, y0, y1, (x1 - x0) * (y1 - y0), d->abe,
                       d->ba, d->bb, d->bc, d->bd, d->tfx, d->tcc, d->ate, d->atst, d->aref, d->afail, d->ztst, d->zmsk,
                       d->mask_r, d->mask_g, d->mask_b, d->mask_a, d->fge, v0->s, v0->t, v0->q, v0->r, v0->g, v0->b, v0->a, d->linear, d->wrap_s, d->wrap_t, d->date, sharp);
                if (getenv("IW_GPU_AREA_V") && (atoi(getenv("IW_GPU_AREA_V")) <= 1 || atoi(getenv("IW_GPU_AREA_V")) == d->tex))   /* (=n > 1: only texture slot n's) */
                    for (uint32_t k = 0; k < n && k < 96; k++) {
                        const V *v = o->indexed ? &L->v[OPIX(L, o)[k]] : &L->v[o->first + k];
                        rt_log("  v%u: %.3f %.3f  st %.5f %.5f q %.3f box%s %.5f %.5f %.5f %.5f", k, v->x, v->y, v->s, v->t, v->q,
                               v->pad[0] ? "" : "(off)", v->box[0], v->box[1], v->box[2], v->box[3]);
                    }
            }
        }
        if (two_pass) {
            /* the pixels that failed: the opposite test, the writes AFAIL allows */
            static const uint8_t inv[8] = {1, 0, 5, 6, 7, 2, 3, 4};
            gc_atest(inv[d->atst & 7], d->aref);
            if (two_pass == 1) gc_masks(!d->mask_r, !d->mask_g, !d->mask_b, !d->mask_a, GL_FALSE);
            else if (two_pass == 2) gc_masks(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE, !d->zmsk);
            else gc_masks(!d->mask_r, !d->mask_g, !d->mask_b, GL_FALSE, GL_FALSE);
            DRAW_OP();
            cur_state = ~0u;   /* the next draw sets its state again */
        }
    }
}

/* The frame buffer on screen: across the screen (16:9, wide.c) or 4:3 in the middle of it, upside down (GS row 0 is at the bottom of the
   target). The picture of the last list that completed one is kept (s_shown) and shown again after lists that did
   not: the display is swapped after every list (vitaGL frees a frame's buffers at the swap). */
static void boot_draw(void);
static void boot_gone(void);
static GLuint s_shown_tex, s_shown_fbo;
static GLuint s_shown_fbo_id(void) { return s_shown_fbo; }
static int s_shown_ok;
static int s_shown_tw, s_shown_th;          /* its texture's size (GL pixels) */
static float s_shown_u = 1.0f, s_shown_v = 448.0f / 512.0f;   /* the part of it the picture takes */

static void blit_with(GLuint prog, GLuint tex, float x0, float x1, float y0, float y1, float u0, float u1, float v0, float v1) {
    float q[] = {x0, y0, u0, v0, x1, y0, u1, v0, x0, y1, u0, v1, x1, y1, u1, v1};
    glUseProgram(prog);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glDisableVertexAttribArray(2);
    glDisableVertexAttribArray(3);
    glDisableVertexAttribArray(4);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, q);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, q + 2);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}
static void blit(GLuint tex, float x0, float x1, float y0, float y1, float u0, float u1, float v0, float v1) {
    blit_with(s_blit_prog, tex, x0, x1, y0, y1, u0, u1, v0, v1);
}

volatile uint32_t g_present_frame;   /* the list frame of the picture being shown (plat_gl_present's screen log) */
/* ---- the pace of a decimated fight's pictures (IW_PACE=1, or IW_AB=pace every other period). The decimation draws
   one step in two to five (20 a second), whenever the draw thread is ready: each picture went up at the first
   refresh after the render thread had it, 33 to 83 ms after the last, while the steps between them were 1 to 6
   apart, so the fight's motion went in jerks. Each picture carries its step's time on the game's clock
   (tasks.c, in the frame's display registers 0xF8); its swap waits until that time plus a delay kept just above
   how late the pictures come (learnt as they come), at the refresh before which it is due: the pictures go up as
   far apart as their steps. ---- */
uint64_t g_pace_d_us;                       /* the delay (the perf report) */
volatile uint32_t g_pace_n, g_pace_late, g_pace_waited_us, g_pace_judder_n, g_pace_judder_sum;
volatile uint64_t g_pace_r_sum;             /* (how late the pictures were ready, after their steps' times: the report) */
volatile uint32_t g_pace_r_max, g_pace_r_min = ~0u;
static uint64_t s_pace_prev_nom, s_pace_prev_swap;
volatile uint64_t g_pace_nominal_next;   /* (the Vita: the picture being swapped's step time, for plat_gl_present) */
static void pace_before_swap(uint64_t nominal) {
    static int on = -1, dmax, decay;
    if (on < 0) {
        on = getenv("IW_PACE") ? atoi(getenv("IW_PACE")) != 0 : 0;
        /* IW_PACE_MAX_MS (120): the delay at most (a picture later than that goes up at once, out of step);
           IW_PACE_DECAY_US (300): the delay lessened by this at each picture on time */
        dmax = (getenv("IW_PACE_MAX_MS") ? atoi(getenv("IW_PACE_MAX_MS")) : 120) * 1000;
        decay = getenv("IW_PACE_DECAY_US") ? atoi(getenv("IW_PACE_DECAY_US")) : 300;
    }
#ifdef PLATFORM_VITA
    /* (the Vita: the swap is not held; the display's own thread holds the picture, plat_vita.c's pace_display_cb, so
       the render thread goes on with the next list: holding the swap held the GS thread too, which waits for the
       render thread to take its list, r115h) */
    g_pace_nominal_next = nominal;
    return;
#endif
    extern volatile uint32_t g_ab_mask;
    int pace = on ^ ((g_ab_mask & 524288u) != 0);   /* (IW_AB=pace) */
    uint64_t now = rt_now_us();
    const uint64_t P = 16683;
    if (!nominal || now < nominal || now - nominal > 500000) {
        s_pace_prev_nom = 0;
        return;
    }
    uint32_t r = (uint32_t)(now - nominal);   /* (how late it is ready) */
    g_pace_r_sum += r;
    if (r > g_pace_r_max) g_pace_r_max = r;
    if (r < g_pace_r_min) g_pace_r_min = r;
    uint64_t swap_at = now;
    if (pace) {
        /* the delay: the most any recent picture needed (a late one raises it to its own), lessened a little at each
           picture on time; at most dmax */
        if (!s_pace_prev_nom || !g_pace_d_us || g_pace_d_us > (uint64_t)dmax)
            g_pace_d_us = r < (uint32_t)dmax ? r : (uint64_t)dmax;
        if (r > g_pace_d_us) {
            g_pace_late++;
            g_pace_d_us = r < (uint32_t)dmax ? r : (uint64_t)dmax;
        } else {
            uint64_t target = nominal + g_pace_d_us;
#ifdef PLATFORM_VITA
            /* (the swap a few ms before the refresh it is due at, so that the GPU's last scene is done by then: the
               display takes the picture at the refresh after its rendering ends) */
            extern volatile uint64_t g_plat_vblank_us;
            uint64_t vb = g_plat_vblank_us, release = target;
            if (vb && vb <= target && target - vb < 1000000) {
                uint64_t k = (target - vb + P / 2) / P;   /* (the nearest refresh) */
                release = vb + k * P;
                release = release > 3000 ? release - 3000 : release;
            }
#else
            uint64_t release = target;
#endif
            if (now + 300 < release) {
                uint64_t w0 = now;
                while (now + 300 < release) {
                    uint64_t left = release - now;
                    plat_sleep_us(left > 2000 ? (uint32_t)(left - 1000) : 200);
                    now = rt_now_us();
                }
                g_pace_waited_us += (uint32_t)(now - w0);
                tr_ev('p', 0, (uint32_t)(now - w0));
            }
            if (g_pace_d_us > (uint64_t)decay + 8000)
                g_pace_d_us -= (uint64_t)decay;
        }
        swap_at = now;
    }
    /* (how far apart the swaps go against how far apart their steps are, in refreshes: 0 for an even pace) */
    if (s_pace_prev_nom && nominal > s_pace_prev_nom) {
        int64_t ds = (int64_t)((nominal - s_pace_prev_nom + P / 2) / P), dw = (int64_t)((swap_at - s_pace_prev_swap + P / 2) / P);
        int64_t j = dw > ds ? dw - ds : ds - dw;
        g_pace_judder_sum += (uint32_t)j;
        g_pace_judder_n++;
    }
    s_pace_prev_nom = nominal;
    s_pace_prev_swap = swap_at;
    g_pace_n++;
}
/* ---- (build 232, ux.c; build 237 the border) the menus in 4:3 (menus=border / black: everything but a fight, a Dragon
   Mission field and the full-screen films): the picture in the middle at its 4:3 width (the projection 4:3 too:
   wide.c), the sides black, or a border as the Tenkaichi 3 ports have it (bars.c: z3xox's gold from the PC
   Tenkaichi3Decomp, or the player's own trim.png / fill.png): the trim along each edge of the picture, the panel over
   the rest, mirrored on the right. Both are made for the screen's pixels (bars.c) and drawn texel for texel, on whole
   pixels: the sides are the pixels the picture's draw does not cover (their centres outside it). (Build 232's border,
   the picture blurred and dimmed at the sides, four passes of the GPU's a picture, is gone.) ---- */
extern volatile int g_ux_menu43;   /* (ux.c, the game thread, each step) 0 the whole width, 1 a border, 2 black bars */
extern int bars_make(int scr_h, int side_w, uint8_t **trim, int *tw, uint8_t **fill, int *fw);
static GLuint s_bar_tex[2];
static int s_bar_tw, s_bar_fw, s_bar_side, s_bar_h, s_bar_state;   /* state: 0 not made, 1 ready, -1 none (black) */
volatile uint32_t g_ux_borders;
static void bar_upload(int k, const uint8_t *px, int w, int h) {
    if (!s_bar_tex[k])
        glGenTextures(1, &s_bar_tex[k]);
    glBindTexture(GL_TEXTURE_2D, s_bar_tex[k]);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}
/* the sides of the screen outside the 4:3 picture (half-width dw in the screen's -1..1), the screen bound after */
static void border_draw(float dw) {
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, s_screen_w, s_screen_h);
    int L = (int)floorf((1.0f - dw) * 0.5f * (float)s_screen_w + 0.5f), R = s_screen_w - L;   /* sides: x < L, x >= R */
    if (L <= 0)
        return;
    if (s_bar_state == 0 || s_bar_side != L || s_bar_h != s_screen_h) {
        uint8_t *trim, *fill;
        int tw, fw;
        s_bar_state = -1;
        if (bars_make(s_screen_h, L, &trim, &tw, &fill, &fw)) {
            bar_upload(0, trim, tw, s_screen_h);
            if (fill)
                bar_upload(1, fill, fw, s_screen_h);
            free(trim);
            free(fill);
            s_bar_tw = tw;
            s_bar_fw = fw;
            s_bar_state = 1;
        }
        s_bar_side = L;
        s_bar_h = s_screen_h;
    }
    if (s_bar_state < 0) {
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        return;
    }
    float px = 2.0f / (float)s_screen_w;
#define BX(x) ((float)(x) * px - 1.0f)
    blit_with(s_blit_prog, s_bar_tex[0], BX(L - s_bar_tw), BX(L), 1, -1, 0, 1, 0, 1);   /* the trim, as it is */
    blit_with(s_blit_prog, s_bar_tex[0], BX(R), BX(R + s_bar_tw), 1, -1, 1, 0, 0, 1);   /* mirrored */
    if (s_bar_fw > 0) {
        blit_with(s_blit_prog, s_bar_tex[1], BX(0), BX(s_bar_fw), 1, -1, 0, 1, 0, 1);
        blit_with(s_blit_prog, s_bar_tex[1], BX(s_screen_w - s_bar_fw), BX(s_screen_w), 1, -1, 1, 0, 0, 1);
    }
#undef BX
    g_ux_borders++;
}
/* (build 232, ux.c) the port's settings screen over the picture: its picture (made by the game thread when something on
   it changes) put into a texture when new, drawn in the middle of the screen pixel for pixel, blended by its alpha */
static GLuint s_ov_tex;
static uint32_t s_ov_tver;
extern const uint32_t *ux_overlay_pixels(int *w, int *h, uint32_t *ver);
static void overlay_draw(void) {
    int w, h;
    uint32_t ver;
    const uint32_t *px = ux_overlay_pixels(&w, &h, &ver);
    if (!px || !s_copy_prog)
        return;
    if (!s_ov_tex) {
        glGenTextures(1, &s_ov_tex);
        s_ov_tver = ver - 1u;
    }
    glBindTexture(GL_TEXTURE_2D, s_ov_tex);
    if (ver != s_ov_tver) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        s_ov_tver = ver;
    }
    float x1 = (float)w / (float)s_screen_w, y1 = (float)h / (float)s_screen_h;
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    blit_with(s_copy_prog, s_ov_tex, -x1, x1, y1, -y1, 0, 1, 0, 1);
    glDisable(GL_BLEND);
}
/* (build 243, ux.c) the Vita Settings page over the Options' panel: its picture, laid out in the stretched menus' pixels
   (960 x 544), drawn where those pixels are on the screen (the picture's half-width dw: the whole width, or 4:3 in the
   middle), blended by its alpha */
static GLuint s_vp_tex;
static uint32_t s_vp_tver;
extern const uint32_t *ux_page_pixels(int *w, int *h, uint32_t *ver, int *ox, int *oy);
static void page_draw(float dw) {
    int w, h, ox, oy;
    uint32_t ver;
    const uint32_t *px = ux_page_pixels(&w, &h, &ver, &ox, &oy);
    if (!px || !s_copy_prog)
        return;
    if (!s_vp_tex) {
        glGenTextures(1, &s_vp_tex);
        s_vp_tver = ver - 1u;
    }
    glBindTexture(GL_TEXTURE_2D, s_vp_tex);
    if (ver != s_vp_tver) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        s_vp_tver = ver;
    }
    float x0 = ((float)ox / 480.0f - 1.0f) * dw, x1 = ((float)(ox + w) / 480.0f - 1.0f) * dw;
    float y0 = 1.0f - (float)oy / 272.0f, y1 = 1.0f - (float)(oy + h) / 272.0f;
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    blit_with(s_copy_prog, s_vp_tex, x0, x1, y0, y1, 0, 1, 0, 1);
    glDisable(GL_BLEND);
}
static uint64_t s_present_nominal;
static void present(List *L) {
    g_present_frame = L->frame;
    s_present_nominal = L->present && L->has_display ? L->nominal_us : 0;
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    if (!s_shown_tex) {
        res_init();
        s_shown_tw = rsx(640);
        s_shown_th = rsy(512);
        glGenTextures(1, &s_shown_tex);
        glBindTexture(GL_TEXTURE_2D, s_shown_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, s_shown_tw, s_shown_th, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glGenFramebuffers(1, &s_shown_fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, s_shown_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_shown_tex, 0);
    }
    RTgt *t = L->has_display && L->present ? rtarget(L->disp_fbp, 0, 0) : NULL;
    /* (tasks.c: Cross or START at the start, the steps to the title fast: the screen black meanwhile) */
    extern volatile int g_start_fast;
    int black = g_start_fast == 2;
    if (black)
        t = NULL;
    static int direct = -1;   /* IW_SHOWN_COPY=1: the picture copied into s_shown first, as before build 66 */
    if (direct < 0)
        direct = !(getenv("IW_SHOWN_COPY") && atoi(getenv("IW_SHOWN_COPY")) != 0);
    if (direct) {
        /* the picture straight from its target to the screen (a full-screen copy a picture less: 1.75 ms of the
           GPU's); a list without a new picture (at least every few lists) shows the last one's target again */
        static uint32_t last_fbp = ~0u;
        static float lu0, lu1, lv0, lv1;
        if (t) {
            last_fbp = L->disp_fbp;
            lu0 = (float)L->disp_dbx / (float)t->w;
            lu1 = (float)(L->disp_dbx + L->disp_w) / (float)t->w;
            lv0 = (float)L->disp_dby / (float)t->h;
            lv1 = (float)(L->disp_dby + L->disp_h) / (float)t->h;
        } else if (last_fbp != ~0u && !black)
            t = rtarget(last_fbp, 0, 0);
        int menu43 = g_ux_menu43 && !movie_gl_fullscreen() ? g_ux_menu43 : 0;
        int full = iw_wide() && !(movie_gl_fullscreen() && movie_43()) && !menu43;
        RTgt *tf = t && L->present && L->has_display && L->flip_left ? rtarget(L->flip_src, 0, 0) : NULL;
        if (t && menu43 == 1) {   /* (the menus in 4:3 with the border at the sides: nothing to clear) */
            border_draw((float)s_screen_h * 4.0f / 3.0f / (float)s_screen_w);
        } else {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, s_screen_w, s_screen_h);
        /* (build 207: not cleared when the picture covers it all, a full-screen pass of the GPU's less a picture;
           IW_SCREEN_CLEAR=1: always) */
        static int sclr = -1;
        if (sclr < 0) sclr = getenv("IW_SCREEN_CLEAR") && atoi(getenv("IW_SCREEN_CLEAR")) != 0;
        if (!t || !full || sclr) {
            glClearColor(0, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
        }
        }
        if (tf) {   /* (build 209: the game's flip left out: its source shown, the deflicker here) */
            float dw = full ? 1.0f : (float)s_screen_h * 4.0f / 3.0f / (float)s_screen_w;
            GLuint pg = s_grade_prog ? s_grade_prog : s_blit_prog;   /* (the deflicker left out, as its pass is by default) */
            if (deflicker_kept()) {
                pg = s_grade_prog ? s_defl_grade_prog : s_defl_prog;
                glUseProgram(pg);
                glUniform1f(glGetUniformLocation(pg, "u_dv"), 1.0f / (float)tf->h);
                if (!s_grade_prog)
                    glUniform1f(glGetUniformLocation(pg, "u_a"), 1.0f);
            }
            blit_with(pg, tf->tex, -dw, dw, 1, -1, 0.0f, (float)L->disp_w / (float)tf->w, 0.0f, (float)L->disp_h / (float)tf->h);
            tf->param = 0;
            t->param = 0;
            boot_gone();
        } else if (t) {
            float dw = full ? 1.0f : (float)s_screen_h * 4.0f / 3.0f / (float)s_screen_w;
            /* (the target is the same way up as s_shown was: its first row at the bottom of the screen's -1..1) */
            blit_with(s_grade_prog ? s_grade_prog : s_blit_prog, t->tex, -dw, dw, 1, -1, lu0, lu1, lv0, lv1);
            t->param = 0;
            boot_gone();
        } else {
            boot_draw();
        }
        if (t)
            page_draw(full ? 1.0f : (float)s_screen_h * 4.0f / 3.0f / (float)s_screen_w);
        overlay_draw();
        pace_before_swap(s_present_nominal);
        plat_gl_present(s_screen_w, s_screen_h);
        return;
    }
    if (t) {
        /* the new picture into s_shown, the same way up as the target, pixel for pixel (its size at the targets'
           scale: nothing filtered until it goes on the screen) */
        glBindFramebuffer(GL_FRAMEBUFFER, s_shown_fbo);
        glViewport(0, 0, s_shown_tw, s_shown_th);
        float u0 = (float)L->disp_dbx / (float)t->w, u1 = (float)(L->disp_dbx + L->disp_w) / (float)t->w;
        float v0 = (float)L->disp_dby / (float)t->h, v1 = (float)(L->disp_dby + L->disp_h) / (float)t->h;
        int pw = rsx((int)L->disp_w), ph = rsy((int)L->disp_h);
        if (pw > s_shown_tw) pw = s_shown_tw;
        if (ph > s_shown_th) ph = s_shown_th;
        s_shown_u = (float)pw / (float)s_shown_tw;
        s_shown_v = (float)ph / (float)s_shown_th;
        blit(t->tex, -1, s_shown_u * 2.0f - 1.0f, -1, s_shown_v * 2.0f - 1.0f, u0, u1, v0, v1);
        t->param = 0;   /* (blit set its filtering: draw_list sets its own again) */
        s_shown_ok = 1;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, s_screen_w, s_screen_h);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    if (s_shown_ok && !black) {
        /* 16:9 (wide.c): the whole width (the full-screen movies too: movie_keep), or 4:3 in the middle */
        int full = iw_wide() && !(movie_gl_fullscreen() && movie_43()) && !(g_ux_menu43 && !movie_gl_fullscreen());
        float dw = full ? 1.0f : (float)s_screen_h * 4.0f / 3.0f / (float)s_screen_w;   /* half-width in NDC */
        if (g_ux_menu43 == 1 && !full && !movie_gl_fullscreen())
            border_draw(dw);
        blit_with(s_grade_prog ? s_grade_prog : s_blit_prog, s_shown_tex, -dw, dw, 1, -1, 0, s_shown_u, 0, s_shown_v);
        boot_gone();
        page_draw(dw);
    } else {
        boot_draw();
    }
    overlay_draw();
    pace_before_swap(s_present_nominal);
    plat_gl_present(s_screen_w, s_screen_h);
}

/* (the Vita) the boot picture (plat_vita.c) is shown from the start, before vitaGL's own logo; once the GL has the
   screen it is not drawn again (build 168: it came back for a moment between vitaGL's logo and the game's first
   picture, a flicker; as the Tenkaichi 3 port has it, the screen stays dark until the game's first picture).
   IW_BOOT_GL=1: drawn again by the GL until that picture, as before. */
static GLuint s_boot_tex;
static int s_boot_gone;
static void boot_gone(void);
extern const uint32_t *plat_boot_image(void);
static void boot_draw(void) {
#ifdef PLATFORM_VITA
    static int again = -1;
    if (again < 0) again = getenv("IW_BOOT_GL") && atoi(getenv("IW_BOOT_GL")) != 0;
    if (!again) {
        boot_gone();   /* (its memory let go) */
        return;
    }
    if (s_boot_gone || !s_blit_prog)
        return;
    if (!s_boot_tex) {
        const uint32_t *px = plat_boot_image();
        if (!px) {
            s_boot_gone = 1;
            return;
        }
        glGenTextures(1, &s_boot_tex);
        glBindTexture(GL_TEXTURE_2D, s_boot_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 960, 544, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    }
    blit_with(s_blit_prog, s_boot_tex, -1, 1, 1, -1, 0, 1, 0, 1);
#endif
}
extern void plat_boot_done(void);
static void boot_gone(void) {
#ifdef PLATFORM_VITA
    if (s_boot_gone)
        return;
    s_boot_gone = 1;
    if (s_boot_tex) {
        glDeleteTextures(1, &s_boot_tex);
        s_boot_tex = 0;
    }
    plat_boot_done();
#endif
}

#ifndef IW_PLAY
/* The shader sweep (build 191; tests only, env.txt IW_SHADER_SWEEP=1, or a folder): the programs listed in
   <folder>/list.txt ("NAME KIND" lines, KIND 0 a draw program, 1 a blit; NAME.vs and NAME.fs beside it) compiled one
   by one with this build's vitaGL and the shader compiler, each program's binary (vitaGL's program binary: the vertex
   and the fragment GXP) written to NAME.bin, then the process ends (IW_SHADER_SWEEP_EXIT=0: the game goes on). For
   measuring what the GPU runs, without the Vita: in Vita3K with the user's libshacccg.suprx (tools/vita/gxpsweep.py
   writes the sources and reads the GXPs' instruction and register counts). Any source text can be tried that way
   with no build of its own. Folder default: ux0:data/iw/sweep (PC: sweep). */
void *plat_file_open(const char *path);
long plat_file_pread(void *f, void *buf, size_t n, uint64_t off);
void plat_file_close(void *f);
static char *sweep_read(const char *path) {
    void *f = plat_file_open(path);
    if (!f)
        return NULL;
    char *buf = malloc(65537);
    long n = buf ? plat_file_pread(f, buf, 65536, 0) : -1;
    plat_file_close(f);
    if (n < 0) {
        free(buf);
        return NULL;
    }
    buf[n] = 0;
    return buf;
}
/* (each GXP in a program binary: what its header says the GPU runs; the fields as Vita3K's SceGxmProgram has them) */
static void sweep_gxp_log(const char *name, const uint8_t *b, int len) {
    char line[400];
    int k = snprintf(line, sizeof line, "sweep: %s", name);
    int which = 0;
    for (int p = 0; p + 72 <= len && which < 2; p++) {
        if (b[p] != 'G' || b[p + 1] != 'X' || b[p + 2] != 'P' || b[p + 3] != 0)
            continue;
        uint32_t f[18];
        memcpy(f, b + p, sizeof f);
        uint16_t pa = (uint16_t)(f[12] & 0xFFFF), sa = (uint16_t)(f[12] >> 16);
        uint32_t nd = 0, dep = 0;
        for (int w = 7; w <= 8; w++)
            for (int t = 0; t < 8; t++) {
                nd += (f[w] >> (4 * t)) & 1;
                dep += (f[w] >> (4 * t + 1)) & 1;
            }
        k += snprintf(line + k, sizeof line - k, " %s: %u instructions, %u temps, %u PA, %u SA, %u secondary, %u direct reads, %u dependent reads;",
                      which ? "fragment" : "vertex", f[15], f[13], pa, sa, f[17], nd, dep);
        which++;
        p += 71;
    }
    rt_log("%s", line);
}
extern void plat_log_flush(void);
static void shader_sweep(void) {
    const char *e = getenv("IW_SHADER_SWEEP");
    if (!e || !*e || !strcmp(e, "0"))
        return;
    char dir[200], path[260];
#ifdef PLATFORM_VITA
    /* (1: ux0:data/iw/sweep, as Vita3K's harness lays it out, else app0:sweep, the sources packed with a test build:
       the counts are in the log either way, the binaries written only where the folder can take them) */
    snprintf(dir, sizeof dir, "%s", strcmp(e, "1") ? e : "ux0:data/iw/sweep");
    snprintf(path, sizeof path, "%s/list.txt", dir);
    if (!strcmp(e, "1")) {
        void *f = plat_file_open(path);
        if (f) plat_file_close(f);
        else snprintf(dir, sizeof dir, "app0:sweep");
    }
#else
    snprintf(dir, sizeof dir, "%s", strcmp(e, "1") ? e : "sweep");
#endif
    snprintf(path, sizeof path, "%s/list.txt", dir);
    char *list = sweep_read(path);
    rt_log("sweep: %s %s", path, list ? "read" : "not found");
    int n = 0, bad = 0;
    for (char *l = list; l && *l;) {
        char *nl = strchr(l, '\n');
        if (nl)
            *nl = 0;
        char name[96];
        int kind = 0;
        if (sscanf(l, "%95s %d", name, &kind) >= 1 && name[0] != '#') {
            snprintf(path, sizeof path, "%s/%s.vs", dir, name);
            char *vs = sweep_read(path);
            snprintf(path, sizeof path, "%s/%s.fs", dir, name);
            char *fs = sweep_read(path);
            uint64_t t0 = rt_now_us();
            GLuint p = vs && fs ? program_compile(vs, fs, kind) : 0;
            unsigned ms = (unsigned)((rt_now_us() - t0) / 1000);
            int saved = 0;
#ifdef PLATFORM_VITA
            if (p) {
                GLint len = 0;
                glGetProgramiv(p, GL_PROGRAM_BINARY_LENGTH, &len);
                void *buf = len > 64 && len < (1 << 20) ? malloc((size_t)len + 4096) : NULL;
                GLsizei got = 0;
                GLenum fmt = 0;
                if (buf)
                    glGetProgramBinary(p, len + 4096, &got, &fmt, buf);
                if (got > 64)
                    sweep_gxp_log(name, (const uint8_t *)buf, got);
                snprintf(path, sizeof path, "%s/%s.bin", dir, name);
                SceUID fd = got > 64 && !strncmp(dir, "ux0:", 4) ? sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666) : -1;
                if (fd >= 0) {
                    saved = sceIoWrite(fd, buf, (SceSize)got) == got;
                    sceIoClose(fd);
                }
                free(buf);
            }
#endif
            rt_log("sweep: %s %s in %u ms%s", name, !vs || !fs ? "(sources missing)" : p ? "compiled" : "DOES NOT BUILD", ms,
                   saved ? ", saved" : "");
            n++;
            bad += !p;
            if (p)
                glDeleteProgram(p);
            free(vs);
            free(fs);
        }
        l = nl ? nl + 1 : NULL;
    }
    free(list);
    rt_log("sweep: done, %d programs, %d did not build", n, bad);
    if (!(getenv("IW_SHADER_SWEEP_EXIT") && atoi(getenv("IW_SHADER_SWEEP_EXIT")) == 0)) {
        plat_log_flush();
#ifdef PLATFORM_VITA
        sceKernelDelayThread(500000);
        sceKernelExitProcess(0);
#else
        exit(0);
#endif
    }
}
#endif

/* vertex positions to clip space, per draw, with the size of its target (on the render thread) */
extern volatile uint8_t g_render_where;   /* (plat_*.c: a freeze's diagnosis) */
static void render_thread(void *arg) {
    (void)arg;
    s_init_stage = "starting the GL";
    if (plat_gl_init() != 0) {
        rt_log("GPU: no GL context");
        return;
    }
    plat_gl_screen(&s_screen_w, &s_screen_h);
    rt_log("GPU: %s / %s", (const char *)glGetString(GL_VERSION), (const char *)glGetString(GL_RENDERER));
    zmap_init();
#ifndef IW_PLAY
    shader_sweep();
#endif
    prog_setup(&s_uber, program(vs_for(-1), k_fs, 0));
    s_blit_prog = program(k_blit_vs, k_blit_fs, 1);
    s_copy_prog = program(k_blit_vs, k_copy_fs, 1);
    if (s_copy_prog) {
        glUseProgram(s_copy_prog);
        glUniform1i(glGetUniformLocation(s_copy_prog, "u_tex"), 0);
    }
    int no_shaders = !s_uber.p || !s_blit_prog;
    if (no_shaders)
        rt_log("GPU: no shaders: the game runs on without a picture (the log still measures it)");
    if (!no_shaders) {   /* (vitaGL crashes looking up uniforms in program 0) */
    glUseProgram(s_blit_prog);
    glUniform1i(glGetUniformLocation(s_blit_prog, "u_tex"), 0);
    for (int k = 0; k < 2; k++) {   /* (the boot picture while the programs below are built: both screen buffers) */
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, s_screen_w, s_screen_h);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        boot_draw();
        if (!s_boot_tex) break;
        plat_gl_present(s_screen_w, s_screen_h);
    }
    {   /* the colour grade (k_grade_fs): IW_SATURATION, IW_CONTRAST, IW_BRIGHTNESS, IW_BLACK, IW_GAMMA; IW_GRADE=0 none.
           Set beside the BT3 port's screens (its captures on the Vita against this port's, fights and menus: CIELAB
           lightness spread, darkest and brightest few percent, chroma): this port's fights the flatter, their
           shadows lifted (the stages' haze), the colours as strong already; so a little more colour, the black
           point down, nothing brighter (build 55's 1.3 saturation and 0.95 gamma: too much) */
        const char *e = getenv("IW_GRADE");
        if (!e || atoi(e) != 0) {
            float g[5] = {1.12f, 1.03f, 0.0f, 0.05f, 1.0f};
            const char *n[5] = {"IW_SATURATION", "IW_CONTRAST", "IW_BRIGHTNESS", "IW_BLACK", "IW_GAMMA"};
            for (int k = 0; k < 5; k++)
                if (getenv(n[k])) g[k] = (float)atof(getenv(n[k]));
            /* ((c - 0.5) * contrast + 0.5 + brightness - black) / (1 - black) */
            float sc = g[1] / (1.0f - g[3]), of = (0.5f - 0.5f * g[1] + g[2] - g[3]) / (1.0f - g[3]);
            int lin = g[4] > 0.999f && g[4] < 1.001f;
            s_grade_prog = program(k_blit_vs, lin ? k_grade_lin_fs : k_grade_fs, 1);
            if (s_grade_prog) {
                glUseProgram(s_grade_prog);
                glUniform1i(glGetUniformLocation(s_grade_prog, "u_tex"), 0);
                if (lin) {
                    /* c' = sc * (sat * c + (1 - sat) * dot(c, w)) + of, a row a channel */
                    static const float w[3] = {0.299f, 0.587f, 0.114f};
                    static const char *rn[3] = {"u_r0", "u_r1", "u_r2"};
                    for (int i = 0; i < 3; i++) {
                        float r[3];
                        for (int j = 0; j < 3; j++) r[j] = sc * ((i == j ? g[0] : 0.0f) + (1.0f - g[0]) * w[j]);
                        glUniform4f(glGetUniformLocation(s_grade_prog, rn[i]), r[0], r[1], r[2], of);
                    }
                    /* (build 209: the grade with the game's flip's deflicker, for the screen's pass when the flip was left out) */
                    s_defl_grade_prog = program(k_blit_vs, k_defl_grade_fs, 1);
                    if (s_defl_grade_prog) {
                        glUseProgram(s_defl_grade_prog);
                        glUniform1i(glGetUniformLocation(s_defl_grade_prog, "u_tex"), 0);
                        for (int i = 0; i < 3; i++) {
                            float r[3];
                            for (int j = 0; j < 3; j++) r[j] = sc * ((i == j ? g[0] : 0.0f) + (1.0f - g[0]) * w[j]);
                            glUniform4f(glGetUniformLocation(s_defl_grade_prog, rn[i]), r[0], r[1], r[2], of);
                        }
                    }
                } else {
                    glUniform4f(glGetUniformLocation(s_grade_prog, "u_grade"), g[0], sc, of, g[4]);
                }
            }
            rt_log("GPU: colour grade: saturation %.2f, contrast %.2f, brightness %+.2f, black point %.2f, gamma %.2f%s", g[0], g[1],
                   g[2], g[3], g[4], s_grade_prog ? "" : " (the program did not build: none)");
        }
    }
    {   /* (build 209) IW_FLIP_ELIDE (on by default; =0 off; IW_AB=flip: by turns): the game's flip left out (flip_detect) */
        s_defl_prog = program(k_blit_vs, k_defl_fs, 1);
        if (s_defl_prog) {
            glUseProgram(s_defl_prog);
            glUniform1i(glGetUniformLocation(s_defl_prog, "u_tex"), 0);
        }
        const char *e = getenv("IW_FLIP_ELIDE"), *sc = getenv("IW_SHOWN_COPY");
        s_flip_want = !(e && atoi(e) == 0);
        s_flip_ok = s_defl_prog && (!s_grade_prog || s_defl_grade_prog) && !(sc && atoi(sc) != 0);
        rt_log("GPU: the game's flip %s", !s_flip_ok ? "drawn (its left-out form not available: the programs, a gamma grade or IW_SHOWN_COPY)" :
               s_flip_want ? "left out, 070 shown itself (IW_FLIP_ELIDE=0: drawn)" : "drawn (IW_FLIP_ELIDE=0)");
    }
    /* the variants most draws use, made now rather than at their first draw (each takes the shader compiler a while) */
    static const uint16_t common[] = {0, PV_TEX | PV_TCC, PV_TEX | PV_TCC | PV_ATE, PV_TEX | 1 * PV_TFX, PV_TEX,
                                      PV_TEX | PV_TCC | PV_FOG, PV_TEX | PV_TCC | PV_FOG | PV_ATE, PV_ATE};
    for (unsigned i = 0; i < sizeof common / sizeof common[0]; i++) {
        if (!(common[i] & PV_TEX)) {
            prog_for(common[i]);
            continue;
        }
        /* (textured: the 2D and the 3D ones; the one for draws with both, when one comes) */
        prog_for(common[i] | PV_BOX1);
        if (sharp_2d() && !(common[i] & PV_FOG)) prog_for(common[i] | PV_BOX1 | PV_SHARP);
        prog_for(common[i] | PV_BOX2);
        prog_for(common[i] | PV_BOX3);
    }
    /* and the others a game's run was seen to use (host and Vita logs, build 167: fights, menus, the stage intros),
       made now as well: on the Vita each one missing from the memory card took the compiler half a second or more at
       its first draw, a stall in the middle of a fight (r167c: 0cb, 591 ms) */
    static const uint16_t seen[] = {0x009, 0x010, 0x019, 0x0cb, 0x100, 0x249, 0x259, 0x289, 0x2c9};
    for (unsigned i = 0; i < sizeof seen / sizeof seen[0]; i++)
        prog_for(seen[i]);
    /* (build 207) the native draws' programs: each kind with the fragment programs a fight's draws of it were seen to
       use, their fog variants too */
    if (!(getenv("IW_NATIVE") && atoi(getenv("IW_NATIVE")) == 0)) {
        static const uint16_t nat_seen[][2] = {{1, 0x000}, {1, 0x089}, {1, 0x0c9}, {1, 0x099}, {1, 0x0d9}, {2, 0x2c9}, {2, 0x2d9},
                                               {2, 0x0c9}, {3, 0x089}, {3, 0x0c9}, {3, 0x0e9}, {3, 0x099}, {3, 0x0d9}, {3, 0x0f9},
                                               {4, 0x000}, {5, 0x000}, {5, 0x010}};
        for (unsigned i = 0; i < sizeof nat_seen / sizeof nat_seen[0]; i++)
            prog_for_nat(nat_seen[i][0], nat_seen[i][1]);
    }
    }
    glGenBuffers(1, &s_vbo);
    glGenBuffers(1, &s_ibo);
    glGenBuffers(1, &s_hvbo);
    glGenBuffers(1, &s_rawbo);
#ifdef PLATFORM_VITA
    {   /* the CPU's writes into each kind of GPU memory, measured once (the arena's choice): 512 KB, 64 bytes a step */
        static const struct { int kind; const char *name; } kinds[] = {{VGL_MEM_RAM, "main uncached"}, {VGL_MEM_VRAM, "CDRAM"}};
        char line[256];
        int k = snprintf(line, sizeof line, "GPU: the CPU writes");
        for (unsigned t = 0; t < sizeof kinds / sizeof kinds[0]; t++) {
            uint8_t *m = (uint8_t *)vglAlloc(512 << 10, kinds[t].kind);
            if (!m)
                continue;
            uint64_t t0 = rt_now_us();
            float32x4_t v = vdupq_n_f32(1.0f);
            for (int rep = 0; rep < 4; rep++)
                for (uint32_t o = 0; o < (512u << 10); o += 64) {
                    vst1q_f32((float *)(m + o), v);
                    vst1q_f32((float *)(m + o + 16), v);
                    vst1q_f32((float *)(m + o + 32), v);
                    vst1q_f32((float *)(m + o + 48), v);
                }
            uint64_t dt = rt_now_us() - t0;
            k += snprintf(line + k, sizeof line - k, " %s %.0f MB/s", kinds[t].name, 2.0 / ((double)dt / 1e6 + 1e-9));
            vglFree(m);
        }
        rt_log("%s", line);
    }
    {   /* the GPU arena (arena_reserve): GPU memory the homogeneous vertices are written to and drawn from */
        const char *e = getenv("IW_ARENA");
        if (!(e && atoi(e) == 0)) {
            HV *a = NULL;
            /* IW_ARENA_CACHED=1 (a test): memory the CPU caches (USER_RW, mapped for the GPU), instead of vitaGL's
               uncached RAM, where the GS thread writes a fight's 1.9 MB of vertices a picture at ~130 MB/s. No write-back
               is done (the user side has none): right only if the GPU's reads see the CPU's caches, as vitaGL's own
               cached mode (vglUseCachedMem) assumes. */
            {
                /* (cached by default from build 108 (r102b: the GS thread 6 points less busy, a fight's pictures ~10%
                   more often) to 201; uncached again since build 202 (r199g / r199h: the GS thread's 1.9 MB of vertices
                   a picture went through the 2 MB L2 the four cores share and pushed the draw thread's VIF data out of
                   it: the fight's pictures 24.5 -> 26.5 a second, the draw thread 45 -> 39 ms a picture, its vertex
                   loops ~18% quicker a vertex; the GS thread, which only writes them, a few points busier). 256 K
                   records when cached, room for the draw thread's stack) */
                const char *ek = getenv("IW_ARENA_KREC"), *ec0 = getenv("IW_ARENA_CACHED");
                raw_ring_size();
                still_size();
                ska_size();
                uint32_t k = ek ? (uint32_t)atoi(ek) : (ec0 && atoi(ec0) != 0) || s_raw_v ? 256u : 0u;
                while (k & (k - 1)) k &= k - 1;
                if (k >= 64 && k <= 1024)
                    s_arena_recs = k << 10;
            }
            uint32_t asz = ARENA_RECS * (uint32_t)sizeof(HV) + (s_raw_v + s_still_v + SKA_COPIES * s_ska_v) * 48u;
            const char *ec = getenv("IW_ARENA_CACHED");
            if (ec && atoi(ec) != 0) {   /* (IW_ARENA_CACHED=1: cached memory, as builds 108-201) */
                uint32_t sz = (asz + 0xFFFFFu) & ~0xFFFFFu;
                SceUID blk = sceKernelAllocMemBlock("iw_arena", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, sz, NULL);
                void *base = NULL;
                int mr = -1;
                if (blk >= 0 && sceKernelGetMemBlockBase(blk, &base) >= 0)
                    mr = sceGxmMapMemory(base, sz, SCE_GXM_MEMORY_ATTRIB_READ);
                if (mr >= 0)
                    a = (HV *)base;
                else if (blk >= 0)
                    sceKernelFreeMemBlock(blk);
                rt_log("GPU: vertex arena in cached memory (IW_ARENA_CACHED): %s (block %08x, map %08x)", a ? "yes" : "no",
                       (unsigned)blk, (unsigned)mr);
            }
            /* IW_ARENA_VRAM=1 (a test): in the GPU's own memory (CDRAM) instead of main memory, both uncached for the CPU:
               the GS thread's writes go another way, the GPU's reads its fastest */
            if (!a && getenv("IW_ARENA_VRAM") && atoi(getenv("IW_ARENA_VRAM")) != 0) {
                a = (HV *)vglAlloc(asz, VGL_MEM_VRAM);
                rt_log("GPU: vertex arena in the GPU's memory (IW_ARENA_VRAM): %s", a ? "yes" : "no (main memory)");
            }
            if (!a)
                a = (HV *)vglAlloc(asz, VGL_MEM_RAM);
            if (!a && s_ska_v) {   /* (no room with the skinned strips' arena: without it) */
                s_ska_v = 0;
                a = (HV *)vglAlloc(ARENA_RECS * sizeof(HV) + (s_raw_v + s_still_v) * 48u, VGL_MEM_RAM);
            }
            if (!a && s_still_v) {   /* (no room with the still region: the ring without it) */
                s_still_v = 0;
                a = (HV *)vglAlloc(ARENA_RECS * sizeof(HV) + s_raw_v * 48u, VGL_MEM_RAM);
            }
            if (!a && s_raw_v) {   /* (no room with the ring: the arena alone, as before) */
                s_raw_v = s_still_v = s_ska_v = 0;
                a = (HV *)vglAlloc(ARENA_RECS * sizeof(HV), VGL_MEM_RAM);
            }
            s_raw0 = ARENA_RECS * (uint32_t)sizeof(HV) / 48u;
            s_still0 = s_raw0 + s_raw_v;
            s_ska0 = s_still0 + s_still_v;
            if (a) {
                glGenBuffers(1, &s_arenabo);
                glBindBuffer(GL_ARRAY_BUFFER, s_arenabo);
                vglBufferData(GL_ARRAY_BUFFER, a);   /* (the buffer object reads it where it is: no copy) */
                glBindBuffer(GL_ARRAY_BUFFER, 0);
                __atomic_store_n(&s_arena, a, __ATOMIC_RELEASE);
            }
            if (!a)
                s_raw_v = s_still_v = s_ska_v = 0;
            rt_log("GPU: vertex arena %s (%u KB of GPU memory: the fast path's vertices drawn where the GS thread writes them; IW_ARENA=0 copies; "
                   "the native strips' raw ring %u K vertices, %u KB; their still region %u K vertices, %u KB)",
                   a ? "on" : "not allocated: copies", (unsigned)(ARENA_RECS * sizeof(HV) >> 10), (unsigned)(s_raw_v >> 10), (unsigned)(s_raw_v * 48u >> 10),
                   (unsigned)(s_still_v >> 10), (unsigned)(s_still_v * 48u >> 10));
            rt_log("GPU: the skinned strips' arena %u K vertices a copy, %u copies (IW_NV_SKA_KV; IW_NV_SKA=0: none)", (unsigned)(s_ska_v >> 10), SKA_COPIES);
            if (a && ixr_size()) {   /* the native draws' index ring (ixr_reserve) */
                uint32_t *r = (uint32_t *)vglAlloc(s_ixr_n * 4u, VGL_MEM_RAM);
                if (r) {
                    glGenBuffers(1, &s_ixrbo);
                    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_ixrbo);
                    vglBufferData(GL_ELEMENT_ARRAY_BUFFER, r);   /* (read where it is: no copy) */
                    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
                    __atomic_store_n(&s_ixr, r, __ATOMIC_RELEASE);
                }
                rt_log("GPU: the native draws' index ring %s (%u K indices, %u KB; IW_IXR=0: in the list, copied)", r ? "on" : "not allocated",
                       (unsigned)(s_ixr_n >> 10), (unsigned)(s_ixr_n * 4u >> 10));
            }
        }
    }
#else
    if (getenv("IW_ARENA_HOST")) {
        if (getenv("IW_ARENA_HOST_RECS")) {   /* (a power of two) */
            uint32_t r = (uint32_t)atoi(getenv("IW_ARENA_HOST_RECS"));
            while (r & (r - 1)) r &= r - 1;
            if (r >= 4096) s_arena_recs = r;
        }
        raw_ring_size();
        still_size();
        ska_size();
        if (s_raw_v && !getenv("IW_ARENA_HOST_RECS"))
            s_arena_recs = 1u << 18;   /* (as the Vita's with the raw ring) */
        uint32_t asz = ARENA_RECS * (uint32_t)sizeof(HV) + (s_raw_v + s_still_v + SKA_COPIES * s_ska_v) * 48u;
        s_raw0 = ARENA_RECS * (uint32_t)sizeof(HV) / 48u;
        s_still0 = s_raw0 + s_raw_v;
        s_ska0 = s_still0 + s_still_v;
        HV *a = NULL;
        if (getenv("IW_ARENA_AT")) {   /* (the ARM model, build 208: at a known place, which tools/prof/armbench.sh UNC=1 has its
                                          cache plugin take as the Vita's uncached memory) */
            void *want = (void *)(uintptr_t)strtoul(getenv("IW_ARENA_AT"), NULL, 16);
            void *got = mmap(want, asz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);   /* (a hint: not over anything) */
            if (got != MAP_FAILED && got != want) {
                munmap(got, asz);
                got = MAP_FAILED;
            }
            a = got == MAP_FAILED ? NULL : (HV *)got;
            rt_log("GPU: the arena at %p (IW_ARENA_AT, %u KB)%s", got, asz >> 10, a ? "" : ": not mapped");
        }
        if (!a)
            a = (HV *)calloc(1, asz);
        if (ixr_size()) {   /* (the index ring: after the arena at IW_ARENA_AT, uncached in the ARM model as on the Vita) */
            uint32_t *r = NULL;
            if (getenv("IW_ARENA_AT")) {
                void *want = (void *)(uintptr_t)(strtoul(getenv("IW_ARENA_AT"), NULL, 16) + ((asz + 0xFFFFu) & ~0xFFFFu));
                void *got = mmap(want, s_ixr_n * 4u, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (got != MAP_FAILED && got != want) {
                    munmap(got, s_ixr_n * 4u);
                    got = MAP_FAILED;
                }
                r = got == MAP_FAILED ? NULL : (uint32_t *)got;
            }
            if (!r)
                r = (uint32_t *)calloc(s_ixr_n, 4);
            glGenBuffers(1, &s_ixrbo);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_ixrbo);
            glBufferData(GL_ELEMENT_ARRAY_BUFFER, s_ixr_n * 4u, NULL, GL_STREAM_DRAW);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
            __atomic_store_n(&s_ixr, r, __ATOMIC_RELEASE);
            rt_log("GPU: the native draws' index ring at %p (%u K indices)", (void *)r, (unsigned)(s_ixr_n >> 10));
        }
        glGenBuffers(1, &s_arenabo);
        glBindBuffer(GL_ARRAY_BUFFER, s_arenabo);
        glBufferData(GL_ARRAY_BUFFER, asz, NULL, GL_STREAM_DRAW);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        __atomic_store_n(&s_arena, a, __ATOMIC_RELEASE);
        rt_log("GPU: vertex arena on (PC test: IW_ARENA_HOST; the native strips' raw ring %u K vertices, their still region %u K)", (unsigned)(s_raw_v >> 10),
               (unsigned)(s_still_v >> 10));
    }
#endif
    glFrontFace(GL_CCW);   /* (GS and window coordinates the same way up: the outlines' facing test culls clockwise) */
    glCullFace(GL_BACK);
    uint32_t white = 0xFFFFFFFFu;
    glGenTextures(1, &s_white);
    glBindTexture(GL_TEXTURE_2D, s_white);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &white);
    uint32_t black = 0xFF000000u;
    glGenTextures(1, &s_black);
    glBindTexture(GL_TEXTURE_2D, s_black);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &black);
    s_init_stage = "ready";
#ifdef PLATFORM_VITA
    {   /* (vitagl-iw.patch, after manumastro's for the BT3 port: a draw's GXM state calls that set what is set already
           left out; IW_GXM_CACHE=0: every one made) */
        extern int vgl_iw_gxm_cache;
        vgl_iw_gxm_cache = !(getenv("IW_GXM_CACHE") && atoi(getenv("IW_GXM_CACHE")) == 0);
        rt_log("GPU: GXM state calls that change nothing %s", vgl_iw_gxm_cache ? "left out (IW_GXM_CACHE=0: made)" : "made (IW_GXM_CACHE=0)");
    }
#endif
    rt_log("GPU: render thread ready");
    plat_mutex_lock(s_mx);
    s_ready = 1;
    plat_cond_broadcast(s_cv);
    for (;;) {
        while (s_qn == 0) {
            plat_cond_timedwait_us(s_cv, s_mx, s_arena && (s_fq_r != s_fq_w || s_arena_flush) ? 2000 : 100000);
            if (s_arena_flush) {   /* (the GS thread waits for arena space the open scene holds: ended now) */
                s_arena_flush = 0;
                g_pic_flush++;
                plat_mutex_unlock(s_mx);
#ifdef PLATFORM_VITA
                vglEndOpenScene();   /* (vitagl-iw.patch: glFlush would begin another at once, on the display after a swap) */
#else
                host_scene_end();
#endif
                arena_fence_refresh();
                plat_mutex_lock(s_mx);
            } else if (s_arena)
                arena_poll();
        }
        int idx = s_q[s_qh];
        s_busy = 1;
        plat_mutex_unlock(s_mx);
        List *L = &s_lists[idx];
        g_render_where = 1;
        uint64_t t0 = rt_now_us();
        tr_ev('L', (uint8_t)(L->present && L->has_display), 0);
        static int null_gpu = -1;
        if (null_gpu < 0)
            null_gpu = getenv("IW_GPU_NULL") != NULL || no_shaders;   /* host tests: the CPU side alone (nothing is drawn) */
        movie_render_begin();
        prof_list_begin(L);
        if (!null_gpu) {
#ifdef IW_PC_DEBUG
            if (twice_check(L))
                ;
            else
#endif
            draw_list(L);
        }
        g_rt_draw_us += rt_now_us() - t0;
        g_pic_lists++;
#ifdef IW_PC_DEBUG
        {   /* IW_OPS_DUMP=n (PC): the draws of the first list from the game's n-th step on, each with its depth test and the box its vertices cover */
            static long od = -2;
            if (od == -2) od = getenv("IW_OPS_DUMP") ? atol(getenv("IW_OPS_DUMP")) : -1;
            extern volatile uint32_t g_task_steps;
            static int odn = -1;
            if (odn < 0) odn = getenv("IW_OPS_DUMP_N") ? atoi(getenv("IW_OPS_DUMP_N")) : 1;
            static int odmin = -1;
            if (odmin < 0) odmin = getenv("IW_OPS_DUMP_MIN") ? atoi(getenv("IW_OPS_DUMP_MIN")) : 0;
            if (od >= 0 && (long)g_task_steps >= od && L->nop >= (uint32_t)odmin) {   /* (the game's step: the first list from it on with IW_OPS_DUMP_MIN draws or more; IW_OPS_DUMP_N lists) */
                if (--odn <= 0) od = -1;
                rt_log("ops: list %u, step %u", s_rframe, g_task_steps);
                for (uint32_t i = 0; i < L->nop; i++) {
                    const Op *o = &L->op[i];
                    if (o->kind != OP_DRAW) { rt_log("ops %u: kind %u slot %d %ux%u", i, o->kind, o->slot, o->w, o->h); continue; }
                    const DState *d = &L->st[o->state];
                    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f, z0 = 1e9f, z1 = -1e9f;
                    uint32_t n = o->indexed ? o->icount : o->count;
                    for (uint32_t k = 0; k < n; k++) {
                        uint32_t vi = o->indexed ? OPIX(L, o)[k] : o->first + k;
                        float x, y, z;
                        if (!o->hv) { if (vi >= L->nv) break; x = L->v[vi].x; y = L->v[vi].y; z = L->v[vi].z; }
                        else if (o->hv <= 2) { const HV *hb = o->hv == 1 && s_arena ? s_arena : L->hv;
                            if (hb == L->hv && vi >= L->nhv) break; const HV *h = &hb[vi]; float w = h->w != 0.0f ? h->w : 1.0f;
                            x = h->x / w - o->xo; y = h->y / w - o->yo; z = h->z / w * o->zs * 0.5f; }
                        else break;
                        if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y; if (z < z0) z0 = z; if (z > z1) z1 = z;
                    }
                    rt_log("ops %u: fbp %03x hv %u ix %u n %u tex %d abe %u z %u/%u/%u ate %u/%u box %.0f-%.0f,%.0f-%.0f z %.7f-%.7f nk %u cull %u date %u fge %u tfx %u nat %u zs %.4g",
                           i, d->fbp, o->hv, o->indexed, n, d->tex, d->abe, d->zte, d->ztst, d->zmsk, d->ate, d->atst, x0, x1, y0, y1, z0, z1,
                           o->hv >= 3 ? o->nk : 0, o->cull, d->date, d->fge, d->tfx, o->hv >= 3 ? o->nat : 0, o->zs);
                    if (d->tex <= -2 && !o->hv && !o->indexed && getenv("IW_OPS_DUMP_V")) {
                        rt_log("   tfx %u tcc %u ts %.6f %.6f %.6f mask %u%u%u%u fge %u date %u ate %u", d->tfx, d->tcc, d->tsu, d->tsv, d->tov,
                               d->mask_r, d->mask_g, d->mask_b, d->mask_a, d->fge, d->date, d->ate);
                        for (uint32_t k = 0; k < o->count && k < 6; k++) {
                            const V *v = &L->v[o->first + k];
                            rt_log("   v %.3f %.3f s %.6f t %.6f q %.3f rgba %u %u %u %u pad %u", v->x, v->y, v->s, v->t, v->q, v->r, v->g, v->b, v->a, v->pad[0]);
                        }
                    }
                }
            }
        }
#endif
        if (getenv("IW_GPU_DEBUG") && s_rframe % 100 == 1) {
            uint32_t draws = 0, verts = 0, ups = 0;
            for (uint32_t i = 0; i < L->nop; i++) {
                if (L->op[i].kind == OP_DRAW) { draws++; verts += L->op[i].count; } else ups++;
            }
            RTgt *t = rtarget(L->disp_fbp, 0, 0);
            uint32_t px[4] = {0};
            if (t) {
                glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
                glReadPixels(256, 256, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, px);
            }
            rt_log("GPU debug: frame %u: %u draws, %u vertices, %u uploads, %u states; display fbp %03x (%ux%u at %u,%u) %s; pixel(256,256) %08x; glError %x",
                   s_rframe, draws, verts, ups, L->nst, L->disp_fbp, L->disp_w, L->disp_h, L->disp_dbx, L->disp_dby,
                   t ? "found" : "missing", px[0], glGetError());
            for (uint32_t i = 0; i < L->nst && i < (getenv("IW_GPU_DEBUG_N") ? (uint32_t)atoi(getenv("IW_GPU_DEBUG_N")) : 6u); i++) {
                DState *d = &L->st[i];
                rt_log("  state %u: fbp %03x fbw %u tex %d tfx %u tcc %u ate %u/%u/%u abe %u (%u%u%u%u fix %u) z %u/%u/%u scissor %u-%u,%u-%u mask %u%u%u%u",
                       i, d->fbp, d->fbw, d->tex, d->tfx, d->tcc, d->ate, d->atst, d->aref, d->abe, d->ba, d->bb, d->bc, d->bd, d->fix,
                       d->zte, d->ztst, d->zmsk, d->sx0, d->sx1, d->sy0, d->sy1, d->mask_r, d->mask_g, d->mask_b, d->mask_a);
            }
            for (uint32_t i = 0; i < L->nv && i < 6; i++)
                rt_log("  v%u: %.3f %.3f z %.5f st %.3f %.3f %.3f rgba %u %u %u %u", i, L->v[i].x, L->v[i].y, L->v[i].z,
                       L->v[i].s, L->v[i].t, L->v[i].q, L->v[i].r, L->v[i].g, L->v[i].b, L->v[i].a);
        }
        g_perf_lists++;
        {
            extern volatile uint32_t g_perf_draws, g_perf_verts, g_perf_states;
            uint32_t dr = 0;
            for (uint32_t i = 0; i < L->nop; i++)
                dr += L->op[i].kind == OP_DRAW;
            g_perf_draws += dr;
            g_perf_verts += L->nv + L->nhv + L->narena;
            g_perf_states += L->nst;
        }
        if (L->present && L->has_display)
            g_perf_pictures++;
        g_render_where = 2;
        movie_render_end(L->frame);
        arena_fence(L);
#ifndef PLATFORM_VITA
        if (null_gpu)
            host_scene_end();   /* (IW_GPU_NULL: nothing drawn, the GPU model's scene ends with the list: the arena and the
                                   raw ring freed as they would be, not only when a thread waits for them) */
#endif
        /* the list goes back to the game side before the picture is shown: GL has taken everything it needs (vitaGL
           copies vertices and pixels when called), and showing waits for the display's vertical blank, which the
           next frame's GS work need not wait for */
        List shown = *L;
        for (uint32_t i = 0; i < L->nop; i++)
            free(L->op[i].pixels);
        L->nv = L->nst = L->nop = L->nix = L->nhv = L->narena = L->nraw = L->nnu = L->nraw_dir = 0;
        L->arena_off = 0;
        L->ixr_off = 0;
        plat_mutex_lock(s_mx);
        s_qh = (s_qh + 1) % NLISTS;
        s_qn--;
        s_busy = 0;
        plat_cond_broadcast(s_cv);
        plat_mutex_unlock(s_mx);
        /* The display is swapped only for a list with a new picture (and at least every few lists, for vitaGL's
           per-frame memory): the swap waits for the display's vertical blank, and a game slower than the display
           makes several lists per picture (one per PS2 vertical blank); waiting a refresh for each of those held
           every stage behind it, down to the game's thread, for most of each refresh (the game nearly stopped) */
        static int unswapped;
        if (!no_shaders && ((shown.present && shown.has_display) || ++unswapped >= 6)) {
            uint64_t p0 = rt_now_us();
            g_render_where = 3;
            present(&shown);
#ifndef PLATFORM_VITA
            host_scene_end();
#endif
            g_rt_present_us += rt_now_us() - p0;
            unswapped = 0;
            prof_presented();
        }
#ifndef PLATFORM_VITA
        else if (no_shaders && shown.present && shown.has_display)
            pace_before_swap(shown.nominal_us);   /* (host tests without GL: the pace alone) */
        if (no_shaders)
            host_scene_end();   /* (nothing shown: the GPU model's scene ends with each list, or the arena and the raw ring
                                   would be freed only when a thread waits for them) */
#endif
        tr_ev('l', 0, 0);
        tr_ev('l', 0, 0);
        g_perf_render_us += rt_now_us() - t0;
        g_render_where = 0;
        plat_mutex_lock(s_mx);
    }
}

int GsGpu_Init(void) {
    s_mx = plat_mutex_create();
    s_cv = plat_cond_create();
    plat_thread_create("render", render_thread, NULL, 2048, 0);   /* (the shader compiler wants a deep stack) */
    plat_mutex_lock(s_mx);
    for (int n = 1; !s_ready; n++) {
        plat_cond_timedwait_us(s_cv, s_mx, 100000);
        if (n % 50 == 0)
            rt_log("GPU: still waiting for the render thread (%d s): %s", n / 10, (const char *)s_init_stage);
    }
    plat_mutex_unlock(s_mx);
    return 1;
}

/* ---- (build 209) The game's flip left out (IW_FLIP_ELIDE, on by default; IW_AB=flip by turns): a fight's list ends with the
   game's copy of its picture (070) into the displayed buffer (000), each 64-pixel column twice, the second blended at
   half from a row lower (the PS2's deflicker, itself left out since build 185: deflicker_pass): 16 draws covering the
   screen, the GPU's whole "000" scene (1.5-2 ms of its ~15 a picture on the Vita, r203a). The GS thread finds it at
   the list's end (flip_detect: those draws exactly, nothing else drawing into the displayed buffer); the render
   thread leaves the draws out and shows 070 itself (with the deflicker's average in the screen's pass when
   IW_DEFLICKER=1 keeps it), and makes the copy after all (flip_resolve: one draw) only
   when the next list needs the displayed buffer: reads it, draws into it before its own flip, or has no flip of its
   own (a picture shown again comes from it). 070 still holds the picture then: the next list has drawn nothing yet. */
static int flip_on(void) {
    extern volatile uint32_t g_ab_mask3;
    return s_flip_ok && (s_flip_want ^ ((g_ab_mask3 & 8u) != 0));
}
static void flip_detect_(List *L);
static int s_flip_why;
static void flip_detect(List *L) {
    flip_detect_(L);
#ifdef IW_PC_DEBUG
    static int n;
    if (getenv("IW_FLIP_LOG") && n++ < 40)
        rt_log("flip: list %u: present %d display %d nop %u -> flip_at %d src %03x why %d disp %ux%u at %u,%u fbw %u", s_frame, L->present, L->has_display, L->nop,
               (int)L->flip_at, L->flip_src, s_flip_why, L->disp_w, L->disp_h, L->disp_dbx, L->disp_dby, L->disp_fbw);
#endif
}
static void flip_detect_(List *L) {
    L->flip_at = ~0u;
    s_flip_why = 1;
    if (!flip_on() || !L->present || !L->has_display || L->nop < 2)
        { s_flip_why = 2; return; }
    uint32_t dst = L->disp_fbp, src = ~0u, wsum[2] = {0, 0}, nd = 0;
    int32_t i = (int32_t)L->nop - 1;
    for (; i >= 0; i--) {
        const Op *o = &L->op[i];
        if (o->kind != OP_DRAW)
            break;
        const DState *d = &L->st[o->state];
        if (d->fbp != dst)
            break;
        if (o->hv || o->indexed || o->count != 6 || d->tex > -2 || d->ate || d->date || d->fge || d->tfx != 1 || d->tcc ||
            d->mask_r || d->mask_g || d->mask_b || d->mask_a)
            { s_flip_why = 3; return; }
        uint32_t f = (uint32_t)(-2 - d->tex);
        if (f == dst || (src != ~0u && f != src))
            { s_flip_why = 4; return; }
        src = f;
        int b = d->abe ? 1 : 0;
        if (b && !(d->ba == 0 && d->bb == 1 && d->bc == 0 && d->bd == 1))
            { s_flip_why = 5; return; }
        float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
        for (uint32_t k = 0; k < 6; k++) {
            const V *v = &L->v[o->first + k];
            float ts = v->x / 1024.0f, tt = v->y / 1024.0f + (b ? 1.0f / 1024.0f : 0.0f);
            /* (s and t at the pixel's corner or half a texel on: the copy is exact either way here, tgt_half) */
            if (v->a != (b ? 64 : 128) || fabsf(v->s - ts - 0.25f / 1024.0f) > 0.3f / 1024.0f || fabsf(v->t - tt - 0.25f / 1024.0f) > 0.3f / 1024.0f ||
                v->q != 1.0f) {
                s_flip_why = 6;
#ifdef IW_PC_DEBUG
                static int nn;
                if (getenv("IW_FLIP_LOG") && nn++ < 6)
                    rt_log("flip: op %d abe %d v %u: x %.4f y %.4f s %.6f t %.6f q %.4f a %u (want s %.6f t %.6f a %u)", i, b, k, v->x, v->y, v->s, v->t, v->q, v->a, ts, tt, b ? 64 : 128);
#endif
                return;
            }
            if (v->x < x0) x0 = v->x;
            if (v->x > x1) x1 = v->x;
            if (v->y < y0) y0 = v->y;
            if (v->y > y1) y1 = v->y;
        }
        if (x0 < 0.0f || y0 != 0.0f || y1 != (float)L->disp_h || x1 > (float)L->disp_w)
            { s_flip_why = 7; return; }
        wsum[b] += (uint32_t)(x1 - x0);
        nd++;
    }
    uint32_t first = (uint32_t)(i + 1);
    if (nd < 2 || wsum[0] != L->disp_w || wsum[1] != L->disp_w || L->disp_dbx || L->disp_dby)
        { s_flip_why = 8; return; }
    for (uint32_t j = 0; j < first; j++) {   /* (nothing else writing the displayed buffer in the list) */
        const Op *o = &L->op[j];
        if ((o->kind == OP_DRAW && L->st[o->state].fbp == dst) || ((o->kind == OP_COPY_TO_TARGET || o->kind == OP_SNAPSHOT) && (uint32_t)o->slot == dst))
            { s_flip_why = 9; return; }
    }
    L->flip_at = first;
    L->flip_src = src;
}

static uint32_t s_last_disp_fbp = ~0u;
volatile uint64_t g_gs_wait_render_us;   /* the GS thread waiting for the render thread to take the last list */

/* the end of a frame on the game thread: hand the list over (waiting for the previous one to be drawn) */
void GsGpu_FrameEnd(void) {
#ifndef PLATFORM_VITA
    {   /* (PC, IW_TGEN_LOG=1: how often the targets' generation moves, and why) */
        static int on = -1;
        static uint32_t g0, n;
        if (on < 0) on = getenv("IW_TGEN_LOG") != NULL;
        if (on && ++n % 120 == 0) {
            rt_log("targets: generation +%u in 120 lists (wider %u, new %u, taller %u); state table misses: %u over another state, %u empty",
                   s_tgt_gen - g0, g_tgen_why[0], g_tgen_why[1], g_tgen_why[2], g_sc_conflict, g_sc_cold);
            g_sc_conflict = g_sc_cold = 0;
            memset(g_tgen_why, 0, sizeof g_tgen_why);
            g0 = s_tgt_gen;
        }
    }
#endif
    if (!s_ready)
        return;
    List *L = &s_lists[s_fill];
#ifndef PLATFORM_VITA
    {   /* (PC, IW_LIST_BYTES=1, build 225: what a list hands the render thread to copy, a mean over 60 lists) */
        static int on = -1;
        static uint64_t nv, nix, nhv, nraw, nop, n, nixn, nixmax;
        if (on < 0) on = getenv("IW_LIST_BYTES") != NULL;
        if (on) {
            nv += L->nv; nix += L->nix; nhv += L->nhv; nraw += L->nraw; nop += L->nop;
            uint32_t ln = 0;
            for (uint32_t i = 0; i < L->nop; i++)
                if (L->op[i].kind == OP_DRAW && L->op[i].hv >= 3 && L->op[i].indexed)
                    ln += L->op[i].icount;
            nixn += ln;
            if (ln > nixmax) nixmax = ln;
            if (++n % 60 == 0) {
                rt_log("list bytes: %llu general vertices (%llu KB), %llu indices (%llu KB; native ops' %llu, most %llu), %llu homogeneous (%llu KB), %llu raw (%llu KB); %llu ops a list",
                       (unsigned long long)(nv / 60), (unsigned long long)(nv / 60 * sizeof(V) / 1024), (unsigned long long)(nix / 60),
                       (unsigned long long)(nix / 60 * 4 / 1024), (unsigned long long)(nixn / 60), (unsigned long long)nixmax,
                       (unsigned long long)(nhv / 60), (unsigned long long)(nhv / 60 * sizeof(HV) / 1024),
                       (unsigned long long)(nraw / 60), (unsigned long long)(nraw / 60 * 48 / 1024), (unsigned long long)(nop / 60));
                nv = nix = nhv = nraw = nop = nixn = nixmax = 0;
            }
        }
    }
#endif
    uint32_t pmode = gs_disp_read32(0x12000000);
    uint32_t off = (pmode & 2) ? 0x90 : 0x70;
    {
        static uint32_t last_pmode = ~0u, last_bg = ~0u;
        uint32_t bg = gs_disp_read32(0x120000E0);
        if (pmode != last_pmode || bg != last_bg) {
            rt_log("GS: PMODE %08x (circuits %u%u, MMOD %u AMOD %u SLBG %u ALP %02x), BGCOLOR %06x", pmode, pmode & 1, (pmode >> 1) & 1,
                   (pmode >> 5) & 1, (pmode >> 6) & 1, (pmode >> 7) & 1, (pmode >> 8) & 0xFF, bg & 0xFFFFFF);
            last_pmode = pmode;
            last_bg = bg;
        }
    }
    uint64_t dispfb = gs_disp_read32(0x12000000 + off) | (uint64_t)gs_disp_read32(0x12000004 + off) << 32;
    uint64_t display = gs_disp_read32(0x12000010 + off) | (uint64_t)gs_disp_read32(0x12000014 + off) << 32;
    L->disp_fbp = (uint32_t)(dispfb & 0x1FF);
    L->disp_fbw = (uint32_t)((dispfb >> 9) & 0x3F);
    L->disp_dbx = (uint32_t)((dispfb >> 32) & 0x7FF);
    L->disp_dby = (uint32_t)((dispfb >> 43) & 0x7FF);
    uint32_t magh = (uint32_t)((display >> 23) & 15) + 1, magv = (uint32_t)((display >> 27) & 3) + 1;
    L->disp_w = (uint32_t)(((display >> 32) & 0xFFF) + 1) / magh;
    L->disp_h = (uint32_t)(((display >> 44) & 0x7FF) + 1) / magv;
    if (L->disp_w == 0 || L->disp_w > 640) L->disp_w = 640;
    if (L->disp_h == 0 || L->disp_h > 512) L->disp_h = 448;
    /* The picture goes up only when this list drew into the displayed buffer (the game ends its frame by copying
       its picture there, or flips DISPFB to a buffer it drew). A list cut at a vertical blank in the middle of a
       frame (the game is slower than the display) leaves the screen as it was, so half-drawn frames never show. */
    static uint32_t s_shown_disp_fbp = ~0u;
    int drew = L->disp_fbp != s_last_disp_fbp;
    for (uint32_t i = 0; i < L->nst && !drew; i++)
        drew = L->st[i].fbp == L->disp_fbp;
    for (uint32_t i = 0; i < L->nop && !drew; i++)
        drew = L->op[i].kind == OP_COPY_TO_TARGET && (uint32_t)L->op[i].slot == L->disp_fbp;
    s_last_disp_fbp = L->disp_fbp;
    L->has_display = target_find(L->disp_fbp) >= 0;
    {   /* (the render decimation, tasks.c: the game copies its picture into the displayed buffer at every flip, its
           undrawn steps' too; a copy of a picture already shown, with nothing drawn into the other buffers since,
           is not shown again: each showing waits for the display's blank, and catching up the game makes several
           steps in one refresh) */
        static int back_new;
        extern int g_dec_active;
        int other = 0;
        for (uint32_t i = 0; i < L->nst && !other; i++)
            other = L->st[i].fbp != L->disp_fbp;
        if (other)
            back_new = 1;
        if (drew && g_dec_active && !back_new && L->disp_fbp == s_shown_disp_fbp)
            drew = 0;
        if (drew) {
            back_new = 0;
            s_shown_disp_fbp = L->disp_fbp;
        }
    }
    L->present = drew;
    flip_detect(L);
    {   /* IW_LIST_LOG=n: the first n lists' make-up (which buffers they drew into), for finding pictures cut in two */
        static int ll = -1, nl, llfrom;
        if (ll < 0) {
            ll = getenv("IW_LIST_LOG") ? atoi(getenv("IW_LIST_LOG")) : 0;
            llfrom = getenv("IW_LIST_LOG_FROM") ? atoi(getenv("IW_LIST_LOG_FROM")) : 0;   /* (from that list on) */
        }
        if (nl < ll && (int)s_frame >= llfrom) {
            char b[400]; int o = 0;
            uint32_t lastfbp = ~0u; int runs = 0;
            for (uint32_t i = 0; i < L->nop && o < 360; i++) {
                const Op *op = &L->op[i];
                uint32_t f = op->kind == OP_DRAW ? L->st[op->state].fbp : op->kind == OP_COPY_TO_TARGET ? (uint32_t)op->slot : ~1u;
                if (f == ~1u) continue;
                if (f != lastfbp) { o += snprintf(b + o, sizeof b - o, " %03x", f); lastfbp = f; runs++; }
                else if (o < 358) { b[o++] = '+'; b[o] = 0; }
            }
            b[o] = 0;
            rt_log("list %u: disp %03x present %d:%s", s_frame, L->disp_fbp, drew, o ? b : " (nothing)");
            nl++;
        }
    }
    L->frame = s_frame;
    /* (the step's time on the game's clock, as tasks.c stamped it into the frame's display registers: present's pace) */
    L->nominal_us = (uint64_t)gs_disp_read32(0x120000F8) | (uint64_t)gs_disp_read32(0x120000FC) << 32;
    L->arena_end = direct_on() ? s_arena_seen : s_arena_head;
    L->raw_end = s_raw_seen;
    s_arena_list0 = s_arena_head;
    L->ixr_end = s_ixr_head;
    s_ixr_list0 = s_ixr_head;
    extern volatile int g_perf_where;
    int was = g_perf_where;
    if (!g_gs_threaded)
        g_perf_where = 3;   /* PERF_GPUWAIT */
    plat_mutex_lock(s_mx);
    static int maxq = -1;
    if (maxq < 0) maxq = getenv("IW_LISTS3") ? NLISTS - 1 : 1;   /* (one list ahead of the render thread, as before 35) */
    if (s_qn >= maxq) {   /* (the next list to fill must be drawn already) */
        g_gs_where = GSW_LIST;
        uint64_t w0 = rt_now_us();
        tr_ev('X', 0, 0);   /* (the timeline: the GS thread waiting for the render thread) */
        while (s_qn >= maxq)
            plat_cond_timedwait_us(s_cv, s_mx, 100000);
        tr_ev('x', 0, 0);
        g_gs_wait_render_us += rt_now_us() - w0;
    }
    if (!g_gs_threaded)
        g_perf_where = was;
    s_q[(s_qh + s_qn) % NLISTS] = s_fill;
    s_qn++;
    s_fill = (s_fill + 1) % NLISTS;
    plat_cond_broadcast(s_cv);
    plat_mutex_unlock(s_mx);
    s_have_cur = 0;
    s_frame++;
    tex_patch_check();
    tex_budget();
}

unsigned GsGpu_Frame(void) { return s_frame; }
/* lists waiting for the render thread or being drawn (the VU worker, on its core, then sleeps between batches) */
/* the GPU's memory left (the perf report's render line): textures that no longer fit in the 128 MB of video memory
   go to main memory, slower for the GPU to read */
void GsGpu_MemInfo(char *buf, int n) {
#ifdef PLATFORM_VITA
    snprintf(buf, (size_t)n, "; GPU memory free: video %.1f MB, main %.1f MB, contiguous %.1f MB",
             vglMemFree(VGL_MEM_VRAM) / 1048576.0, vglMemFree(VGL_MEM_RAM) / 1048576.0, vglMemFree(VGL_MEM_PHYCONT) / 1048576.0);
#else
    if (n > 0) buf[0] = 0;
#endif
}
int GsGpu_RenderPending(void) { return __atomic_load_n(&s_qn, __ATOMIC_RELAXED) > 0; }
int GsGpu_Ready(void) { return s_ready; }

/* the rest of the back-end interface the front end knows */
void GsGpu_DrawVu0(int layer, int ctx, const float *v, uint32_t n, const float *k) { (void)layer; (void)ctx; (void)v; (void)n; (void)k; }
void GsGpu_DrawVu4(int ctx, const float *v, uint32_t n, const float *k) { (void)ctx; (void)v; (void)n; (void)k; }
void GsGpu_DrawVu6(int ctx, const float *v, uint32_t n, const float *k) { (void)ctx; (void)v; (void)n; (void)k; }
void GsGpu_Native(int effect) { (void)effect; }
void GsGpu_FbUpload(int second) { (void)second; }
void GsGpu_PagesMoved(uint32_t delta) { (void)delta; }
int GsGpu_ReadFrame(uint32_t fbp, uint8_t *rgba) { (void)fbp; (void)rgba; return 0; }
int GsGpu_Snapshot(uint32_t fbp) { (void)fbp; return 0; }
