#include <stdarg.h>
/*
 * Platform layer for the PS Vita: kernel threads and lightweight mutexes / condition variables, the log file
 * and a text screen (VitaSDK's debugScreen) while there is no picture yet, the buttons, the data folder.
 * Clocks: ARM 444 MHz, bus 222 MHz, GPU 222 MHz (the highest official ones; the system runs apps at 333 / 166 /
 * 111); IW_ARM_MHZ, IW_BUS_MHZ, IW_GPU_MHZ in env.txt to choose others (0: leave as the system has it).
 */
#include <psp2/audioout.h>
#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/dmac.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/power.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <arm_neon.h>
#include "rt.h"
#include "vita/debugScreen.h"

int _newlib_heap_size_user = 192 * 1024 * 1024;
unsigned int sceUserMainThreadStackSize = 2 * 1024 * 1024;

struct PlatMutex { SceKernelLwMutexWork m; };
struct PlatCond { SceKernelLwCondWork c; struct PlatMutex *owner; };
struct PlatThread { SceUID id; void (*fn)(void *); void *arg; };

static int thread_entry(SceSize len, void *argp) {
    (void)len;
    PlatThread *t = *(PlatThread **)argp;
    t->fn(t->arg);
    return 0;
}

/* Cores (as Grarak's Monster Hunter Tri port lays them out): the render thread (vitaGL) on core 0, the draw thread
   (VIF, VU1 programs, GS: the frame's list) on core 1, the game's (EE) threads alone on core 2, the rest (sound,
   movie decoding, the vertical-blank timer, the text screen) on core 3 when a plugin (CapUnlocker) gives apps
   the fourth core, else on core 0 beside the render thread. Threads are made on their core (changing a running
   thread's core was seen not to take). */
#define CPU_MASK_USER_3 0x00080000
static int s_core3 = -1;   /* the fourth core can be used: probed once */

static int probe_entry(SceSize len, void *argp) { (void)len; (void)argp; return 0; }
static int core3_ok(void) {
#ifdef IW_CORE3_OFF   /* (a play build with the fourth core left to the system: iw-vita-NNNn.vpk, the quick menu's freeze) */
    if (s_core3 < 0) {
        s_core3 = 0;
        rt_log("Vita: fourth CPU core left free (IW_CORE3_OFF): sound, movies, the timer and the GS thread share core 0");
    }
#endif
    if (s_core3 < 0 && getenv("IW_CORE3") && atoi(getenv("IW_CORE3")) == 0) {
        /* IW_CORE3=0: the fourth core left alone (a CPU profile: Grarak's psp2prof samples from core 3, so the
           threads there would not be in it) */
        s_core3 = 0;
        rt_log("Vita: fourth CPU core left free (IW_CORE3=0): sound, movies, the timer and the GS thread share core 0");
    }
    if (s_core3 < 0) {
        SceUID id = sceKernelCreateThread("probe", probe_entry, 160, 4096, 0, CPU_MASK_USER_3, NULL);
        s_core3 = id >= 0;
        if (id >= 0) {
            sceKernelStartThread(id, 0, NULL);
            sceKernelWaitThreadEnd(id, NULL, NULL);
            sceKernelDeleteThread(id);
        }
        rt_log("Vita: fourth CPU core %s", s_core3 ? "available: sound, movies and the timer run there" : "not available: sound, movies and the timer share core 0");
    }
    return s_core3;
}

static int gs_alone(void) {   /* (IW_GS_ALONE: role_mask) */
    static int alone = -1;
    if (alone < 0) {
        const char *e = getenv("IW_GS_ALONE");
        alone = e ? atoi(e) : 1;
    }
    return alone;
}
static int role_mask(const char *name) {
    /* (IW_GS_CORE0=1, for profiles: psp2prof samples cores 0-2 only, so the GS thread moved to the render thread's) */
    if (!strcmp(name, "gs") && getenv("IW_GS_CORE0"))
        return SCE_KERNEL_CPU_MASK_USER_0;
    if (!strcmp(name, "skin2")) {   /* (build 246: the second skinning helper, core 2 by default, IW_SKIN2_CORE=n) */
        int c = getenv("IW_SKIN2_CORE") ? atoi(getenv("IW_SKIN2_CORE")) : 2;
        return c == 0 ? SCE_KERNEL_CPU_MASK_USER_0 : c == 1 ? SCE_KERNEL_CPU_MASK_USER_1 : c == 3 && core3_ok() ? CPU_MASK_USER_3 : SCE_KERNEL_CPU_MASK_USER_2;
    }
    if (!strcmp(name, "skin") && getenv("IW_SKIN_CORE")) {   /* (build 245, tests: the skinning helper's core, 0-3: core 0 beside
                                                                the render thread by default; 2 beside the game) */
        int c = atoi(getenv("IW_SKIN_CORE"));
        return c == 1 ? SCE_KERNEL_CPU_MASK_USER_1 : c == 2 ? SCE_KERNEL_CPU_MASK_USER_2 : c == 3 && core3_ok() ? CPU_MASK_USER_3 : SCE_KERNEL_CPU_MASK_USER_0;
    }
    if (!strcmp(name, "render") || !strcmp(name, "vu") || !strcmp(name, "skin") || !strcmp(name, "copier") || !strcmp(name, "perf") || !strcmp(name, "log") || !strcmp(name, "cdio"))
        return SCE_KERNEL_CPU_MASK_USER_0;
    if (!strcmp(name, "draw"))
        return SCE_KERNEL_CPU_MASK_USER_1;
    if (!strcmp(name, "l2pf") && getenv("IW_L2PF_CORE")) {   /* (tests: the L2 prefetcher's core, 0-3; the game's by default) */
        int c = atoi(getenv("IW_L2PF_CORE"));
        return c == 0 ? SCE_KERNEL_CPU_MASK_USER_0 : c == 1 ? SCE_KERNEL_CPU_MASK_USER_1 : c == 3 && core3_ok() ? CPU_MASK_USER_3 : SCE_KERNEL_CPU_MASK_USER_2;
    }
    /* (IW_GS_ALONE=1: the GS thread alone on the fourth core, the sound, movie, timer and screen threads beside the
       render thread on core 0 (r99a, a fight: core 0 35% busy, core 3 76% with the GS thread 62%, which the draw
       thread waited for 11% of its time)) */
    /* (build 222: on by default, without the movies' threads. r216a, a fight at 44 pictures a second: core 0 50% busy
       (render 44%, the skinning's helper 6%), core 3 75% (the GS thread 62%, sound 8%, the timer 3%, prof 2%): at 60
       the GS thread alone would take ~85% of its core and core 0 ~70% with the render thread and the helper; with the
       sound, the timer, the sampler, the text screen and the vertical blank's thread beside the render thread, ~85%
       each. The movies' decoder and sound stay on the fourth core (no fight then). IW_GS_ALONE=0: all of them on the
       fourth core as before; IW_GS_ALONE=2: the movies' threads on core 0 too, as build 140's) */
    int alone = gs_alone();
    if (alone > 0 && (!strcmp(name, "audio") || !strcmp(name, "vsync") || !strcmp(name, "timer") || !strcmp(name, "screen") || !strcmp(name, "prof") ||
                      (alone >= 2 && (!strcmp(name, "mvaudio") || !strcmp(name, "ipu")))) &&
        core3_ok()) {   /* (the names first: core3_ok's probe and its log line only for these, as before; the log thread's own
                           creation came through here before the log was ready, and its line was lost) */
        rt_log_once("gs_alone", "Vita: the GS thread alone on the fourth core; sound, timer, screen and vertical blank beside the render thread "
                    "on core 0 (IW_GS_ALONE=0: on the fourth core)");
        return SCE_KERNEL_CPU_MASK_USER_0;
    }
    if (!strcmp(name, "audio") || !strcmp(name, "mvaudio") || !strcmp(name, "vsync") || !strcmp(name, "ipu") || !strcmp(name, "timer") || !strcmp(name, "screen") || !strcmp(name, "gs") || !strcmp(name, "prof"))
        return core3_ok() ? CPU_MASK_USER_3 : SCE_KERNEL_CPU_MASK_USER_0;
    return SCE_KERNEL_CPU_MASK_USER_2;   /* the game's threads */
}

/* the threads made here, for the CPU report (perf lines: each thread's share of its core, and the core) */
static struct { SceUID id; char name[16]; SceKernelSysClock last; } s_thr[48];
static int s_nthr;

/* "cpu: game 97% (core 2) draw 64% (1) ...": run time of each thread since the last report, over wall_us */
int plat_cpu_report(char *buf, int n, uint64_t wall_us) {
    int k = snprintf(buf, n, "cpu:");
    double core[4] = {0, 0, 0, 0};
    for (int i = 0; i < s_nthr && k < n - 32; i++) {
        SceKernelThreadInfo info;
        memset(&info, 0, sizeof info);
        info.size = sizeof info;
        if (sceKernelGetThreadInfo(s_thr[i].id, &info) < 0)
            continue;
        SceKernelSysClock d = info.runClocks - s_thr[i].last;
        s_thr[i].last = info.runClocks;
        double pct = wall_us ? 100.0 * (double)d / (double)wall_us : 0.0;
        if (info.lastExecutedCpuId >= 0 && info.lastExecutedCpuId < 4)
            core[info.lastExecutedCpuId] += pct;
        if (pct >= 0.5)
            k += snprintf(buf + k, n - k, " %s %.0f%% (%d)", s_thr[i].name, pct, info.lastExecutedCpuId);
    }
    if (k < n - 64)
        k += snprintf(buf + k, n - k, " | cores %.0f%% %.0f%% %.0f%% %.0f%%", core[0], core[1], core[2], core[3]);
    return k;
}

/* (IW_AB=gs0: the GS thread on core 0, beside the render thread, every other period; IW_AB=gsalone: the sound,
   timer and screen threads there instead. The fourth core is the system's too: in r139a the GS thread ran 52% of
   the time, waited 8%, and core 3's threads of ours added up to 69%) */
static void set_core(const char *name, int mask) {
    for (int i = 0; i < s_nthr; i++)
        if (!strcmp(s_thr[i].name, name))
            sceKernelChangeThreadCpuAffinityMask(s_thr[i].id, mask);
}
void plat_ab_apply(uint32_t mask2) {
    static uint32_t last;
    uint32_t ch = mask2 ^ last;
    last = mask2;
    if (ch & 2u)
        set_core("gs", (mask2 & 2u) ? SCE_KERNEL_CPU_MASK_USER_0 : role_mask("gs"));
    if ((ch & 8u) && core3_ok()) {   /* (IW_AB=gsswap: the GS thread on core 0, the render thread on the fourth) */
        set_core("gs", (mask2 & 8u) ? SCE_KERNEL_CPU_MASK_USER_0 : role_mask("gs"));
        set_core("render", (mask2 & 8u) ? CPU_MASK_USER_3 : role_mask("render"));
    }
    if (ch & 4u) {
        static const char *const nm[] = {"audio", "mvaudio", "vsync", "ipu", "timer", "screen", "prof"};
        for (int i = 0; i < (int)(sizeof nm / sizeof nm[0]); i++)
            set_core(nm[i], !(mask2 & 4u) ? role_mask(nm[i]) : gs_alone() > 0 && core3_ok() ? CPU_MASK_USER_3 : SCE_KERNEL_CPU_MASK_USER_0);   /* (build 222: with IW_GS_ALONE on by default, the A/B's other half is the fourth core) */
    }
}

PlatThread *plat_thread_create(const char *name, void (*fn)(void *), void *arg, int stack_kb, int core) {
    PlatThread *t = calloc(1, sizeof *t);
    t->fn = fn;
    t->arg = arg;
    int affinity = core > 0 ? (SCE_KERNEL_CPU_MASK_USER_0 << (core - 1)) : role_mask(name);
    /* the timer must get the CPU even while guest code spins in a polling loop: it runs at a higher priority
       (a smaller number) than the guest threads (160, as the main thread) */
    /* (the VU worker above the render thread on their core: render mostly waits for the GPU, and a batch the
       worker has started holds up the GS thread until it is done) */
    int prio = !strcmp(name, "audio") || !strcmp(name, "mvaudio") || !strcmp(name, "vsync") ? 64 : !strcmp(name, "timer") || !strcmp(name, "prof") ? 96 : !strcmp(name, "screen") ? 180 : !strcmp(name, "vu") || !strcmp(name, "skin") ? 150 : !strcmp(name, "l2pf") || !strcmp(name, "perf") || !strcmp(name, "log") ? 190 : 160;
    if (!strcmp(name, "vu") && getenv("IW_VU_PRIO"))   /* (tests: the VU worker's priority, 64-191) */
        prio = atoi(getenv("IW_VU_PRIO"));
    if (!strcmp(name, "skin") && getenv("IW_SKIN_PRIO"))   /* (tests, build 217: the skinning helper's, beside the render thread's 160) */
        prio = atoi(getenv("IW_SKIN_PRIO"));
    if (!strcmp(name, "skin2"))   /* (build 246: IW_SKIN2_PRIO; build 249: 150 as the first helper's, above the game's 160:
                                     r247e's 44.8 pictures a second against 170's 32.9 (r247b), where it hardly ran) */
        prio = getenv("IW_SKIN2_PRIO") ? atoi(getenv("IW_SKIN2_PRIO")) : 150;
    /* The GS thread at the lowest priority when it is on the fourth core: the system's shell works there too (the PS
       button, the quick menu, the LiveArea), and in a fight our threads kept the core 72-97% busy (187p's log): the
       quick menu came up once, then not again. Below the shell's threads it gives way to them when they have work;
       else the core is the GS thread's as before. (188n left the core to the system: the menu worked, but the fight's
       music stopped and started, its disc reads beside the render and GS threads on core 0.) IW_GS_PRIO=n: n. */
    if (!strcmp(name, "gs") && (affinity & CPU_MASK_USER_3))
        prio = getenv("IW_GS_PRIO") ? atoi(getenv("IW_GS_PRIO")) : 191;
    t->id = sceKernelCreateThread(name, thread_entry, prio, (stack_kb < 256 ? 256 : stack_kb) * 1024, 0, affinity, NULL);
    if (t->id < 0)
        rt_fatal("cannot create thread %s (%08x)", name, t->id);
    if (s_nthr < 48) {
        s_thr[s_nthr].id = t->id;
        snprintf(s_thr[s_nthr].name, sizeof s_thr[s_nthr].name, "%s", name);
        s_nthr++;
    }
    sceKernelStartThread(t->id, sizeof t, &t);
    return t;
}

/* the calling thread (one not made by plat_thread_create: the main thread, the GPU thread) onto its role's core */
void plat_thread_pin(const char *role) {
    sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), role_mask(role));
}

/* (build 200) the physically contiguous memory there is to be had (the movie player's pictures and decoder need it:
   r199a, an HD copy's 14 MB block refused after 3 MB were given): its largest block and its total in MB, found by
   asking for blocks and giving them back; logged at vitaGL's start and at each movie's (movie_gl.c) */
void plat_phycont_probe(const char *when) {
    int largest = 0, total = 0;
    for (int mb = 32; mb >= 1; mb--) {
        SceUID b = sceKernelAllocMemBlock("iw_probe", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, (SceSize)mb << 20, NULL);
        if (b >= 0) {
            sceKernelFreeMemBlock(b);
            largest = mb;
            break;
        }
    }
    SceUID held[64];
    int n = 0;
    while (n < 64) {
        SceUID b = sceKernelAllocMemBlock("iw_probe", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, 1u << 20, NULL);
        if (b < 0) break;
        held[n++] = b;
    }
    total = n;
    while (n > 0) sceKernelFreeMemBlock(held[--n]);
    SceKernelFreeMemorySizeInfo fi;
    memset(&fi, 0, sizeof fi);
    fi.size = sizeof fi;
    int r = sceKernelGetFreeMemorySize(&fi);
    rt_log("phycont (%s): largest block %d MB, %d MB in 1 MB blocks; free memory (%08x): main %u KB, CDRAM %u KB, "
           "phycont %u KB", when, largest, total, (unsigned)r, (unsigned)(fi.size_user >> 10), (unsigned)(fi.size_cdram >> 10),
           (unsigned)(fi.size_phycont >> 10));
}

/* (build 200) the movie player's block of physically contiguous memory, kept from the start (before anything else can
   break that memory up): 18 MB, a movies/hd copy's pictures and decoder, when a block that big is there
   (IW_MOVIE_KEEP_MB=n: that many instead, 0 none); movie_gl.c hands it out. Mapped for the GPU once. */
#include <psp2/gxm.h>
static uint8_t *s_keep;
static uint32_t s_keep_size;
void *plat_phycont_kept(uint32_t *size) { *size = s_keep_size; return s_keep; }
static void phycont_keep(void) {
    /* (off by default since build 203: r199o kept it and the player, stopped while it was still starting the HD
       opening, never gave all of its pieces back; the block was never handed out from its start again, and every
       later movie (stage select's looping previews) was refused, opened again and again: stage select stuck. Each
       piece a block of its own (as before 200) fits: 3 + 11 + 1 MB for an HD copy now) */
    const char *e = getenv("IW_MOVIE_KEEP_MB");
    int mb = e ? atoi(e) : 0;
    if (mb <= 0 || mb > 64)
        return;
    SceUID b = sceKernelAllocMemBlock("iw_movie_keep", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, (SceSize)mb << 20, NULL);
    void *base = NULL;
    if (b >= 0 && sceKernelGetMemBlockBase(b, &base) >= 0 && sceGxmMapMemory(base, (SceSize)mb << 20, SCE_GXM_MEMORY_ATTRIB_RW) >= 0) {
        s_keep = (uint8_t *)base;
        s_keep_size = (uint32_t)mb << 20;
    } else if (b >= 0)
        sceKernelFreeMemBlock(b);
    rt_log("phycont: %d MB kept for the movie player: %s (%08x)", mb, s_keep ? "yes" : "no", (unsigned)b);
}

/* ---- IW_PMON (a test): the Cortex-A9's performance monitor, read by the thread itself on its own core (the draw
   thread on core 1, the GS thread on core 3: each pinned there), its registers straight (CP15 c9), when the system
   lets user code at them: PMUSERENR (readable from user code always) says so; otherwise nothing is touched and the
   log says so. (Build 198 went through the system's ScePerf instead: loading libperf hung the game at its start,
   r199b.) Six events and the cycle counter, read at each picture's end, their rates in the perf report ("pmon
   draw:" / "pmon gs:"), per period, so IW_AB's periods compare them; what else runs on the core counts too.
   IW_PMON=1: data cache stall cycles, PLD stall cycles, write stall cycles, data cache refills, instructions renamed,
   instruction cache stall cycles; 2: issue empty, issue without dispatch, NEON instructions, coherent linefills
   missed / hit (another core's L1 had the line), data evictions; 3: instruction cache misses, main TLB stall,
   branch mispredicts, NEON clock on, load-store instructions, DMB stalls; or six hex event codes "61,80,81,3,68,60".
   Event 11 (cycles) is the cycle counter's, always first in the report. ---- */
static int s_pm_on = -1;
static uint8_t s_pm_ev[7];   /* [0] 0x11: the cycle counter */
static int s_pm_ok[2];
static uint32_t s_pm_last[2][7];
static volatile uint64_t s_pm_acc[2][7];
static volatile uint32_t s_pm_ticks[2];
static inline uint32_t pmu_userenr(void) { uint32_t v; __asm__ volatile("mrc p15, 0, %0, c9, c14, 0" : "=r"(v)); return v; }
static inline uint32_t pmu_pmcr(void) { uint32_t v; __asm__ volatile("mrc p15, 0, %0, c9, c12, 0" : "=r"(v)); return v; }
static inline void pmu_set_pmcr(uint32_t v) { __asm__ volatile("mcr p15, 0, %0, c9, c12, 0" ::"r"(v)); }
static inline void pmu_cnten(uint32_t m) { __asm__ volatile("mcr p15, 0, %0, c9, c12, 1" ::"r"(m)); }
static inline void pmu_sel(uint32_t i) { __asm__ volatile("mcr p15, 0, %0, c9, c12, 5" ::"r"(i)); __asm__ volatile("isb"); }
static inline void pmu_evtype(uint32_t e) { __asm__ volatile("mcr p15, 0, %0, c9, c13, 1" ::"r"(e)); }
static inline uint32_t pmu_evcnt(void) { uint32_t v; __asm__ volatile("mrc p15, 0, %0, c9, c13, 2" : "=r"(v)); return v; }
static inline uint32_t pmu_ccnt(void) { uint32_t v; __asm__ volatile("mrc p15, 0, %0, c9, c13, 0" : "=r"(v)); return v; }
static int pmon_init(void) {
    if (s_pm_on >= 0)
        return s_pm_on;
    const char *e = getenv("IW_PMON");
    s_pm_on = 0;
    if (!e || !*e || (e[0] == '0' && !e[1]))
        return 0;
    static const uint8_t sets[3][6] = {{0x61, 0x80, 0x81, 0x03, 0x68, 0x60}, {0x67, 0x66, 0x74, 0x50, 0x51, 0x65},
                                       {0x01, 0x62, 0x10, 0x8B, 0x72, 0x86}};
    s_pm_ev[0] = 0x11;
    if (!e[1] && e[0] >= '1' && e[0] <= '3')
        memcpy(s_pm_ev + 1, sets[e[0] - '1'], 6);
    else {
        memcpy(s_pm_ev + 1, sets[0], 6);
        const char *q = e;
        for (int i = 1; i < 7 && *q; i++) {
            char *end;
            unsigned long v = strtoul(q, &end, 16);
            if (end == q) break;
            s_pm_ev[i] = (uint8_t)v;
            q = *end ? end + 1 : end;
        }
    }
    s_pm_on = 1;
    return 1;
}
void plat_pmon_thread(int who) {
    if (who < 0 || who > 1 || !pmon_init())
        return;
    uint32_t ue = pmu_userenr();
    if (!(ue & 1)) {
        rt_log("pmon: %s thread: the performance monitor is closed to user code (PMUSERENR %08x): not counted",
               who ? "gs" : "draw", (unsigned)ue);
        return;
    }
    uint32_t pmcr = pmu_pmcr();
    int ncnt = (int)((pmcr >> 11) & 31);
    /* (E on, the cycle counter every cycle (D off); the counters are not reset: other users of the monitor keep theirs) */
    pmu_set_pmcr((pmcr | 1u) & ~8u);
    for (int i = 0; i < 6 && i < ncnt; i++) {
        pmu_sel((uint32_t)i);
        pmu_evtype(s_pm_ev[i + 1]);
    }
    pmu_cnten(0x8000003Fu);
    s_pm_last[who][0] = pmu_ccnt();
    for (int i = 0; i < 6; i++) {
        pmu_sel((uint32_t)i);
        s_pm_last[who][i + 1] = pmu_evcnt();
    }
    s_pm_ok[who] = ncnt >= 6;
    rt_log("pmon: %s thread: PMUSERENR %08x, PMCR %08x (%d counters)%s; events 11 %02x %02x %02x %02x %02x %02x", who ? "gs" : "draw",
           (unsigned)ue, (unsigned)pmcr, ncnt, s_pm_ok[who] ? "" : ": too few, not counted", s_pm_ev[1], s_pm_ev[2],
           s_pm_ev[3], s_pm_ev[4], s_pm_ev[5], s_pm_ev[6]);
}
void plat_pmon_tick(int who) {
    if (s_pm_on <= 0 || !s_pm_ok[who])
        return;
    uint32_t v = pmu_ccnt();
    s_pm_acc[who][0] += (uint32_t)(v - s_pm_last[who][0]);
    s_pm_last[who][0] = v;
    for (int i = 0; i < 6; i++) {
        pmu_sel((uint32_t)i);
        v = pmu_evcnt();
        s_pm_acc[who][i + 1] += (uint32_t)(v - s_pm_last[who][i + 1]);
        s_pm_last[who][i + 1] = v;
    }
    s_pm_ticks[who]++;
}
void plat_pmon_report(double secs) {
    if (s_pm_on <= 0)
        return;
    static uint64_t a0[2][7];
    static uint32_t t0[2];
    for (int w = 0; w < 2; w++) {
        if (!s_pm_ok[w])
            continue;
        uint64_t d[7];
        for (int i = 0; i < 7; i++) {
            uint64_t a = s_pm_acc[w][i];
            d[i] = a - a0[w][i];
            a0[w][i] = a;
        }
        uint32_t tk = s_pm_ticks[w] - t0[w];
        t0[w] = s_pm_ticks[w];
        char b[512];
        int o = snprintf(b, sizeof b, "pmon %s: %u reads;", w ? "gs" : "draw", (unsigned)tk);
        for (int i = 0; i < 7; i++)
            o += snprintf(b + o, sizeof b - o, " %02x %.2f M/s", s_pm_ev[i], (double)d[i] / 1e6 / (secs > 0 ? secs : 1));
        if (d[0]) {
            o += snprintf(b + o, sizeof b - o, " | per cycle:");
            for (int i = 1; i < 7; i++)
                o += snprintf(b + o, sizeof b - o, " %02x %.3f", s_pm_ev[i], (double)d[i] / (double)d[0]);
        }
        rt_log("%s", b);
    }
}

/* ---- (build 205) the profile of an instrumented Vita build (make VITA_PGO_GEN=1: clang's -fprofile-instr-generate and
   LLVM's profile runtime for the Vita, Grarak's psp2-tooling pgo/): the system ends an app without an exit, so the
   counts are written here, by the perf thread, every IW_PGO_SECS seconds (60) from IW_PGO_FIRST (60) after the start:
   the runtime's buffer into a memory block, then into ux0:data/iw/iw.profraw (through a .tmp: a run cut short keeps
   the last whole one). llvm-profdata merge on the PC makes the profile for -fprofile-instr-use. ---- */
#ifdef IW_PGO_GEN
extern uint64_t __llvm_profile_get_size_for_buffer(void);
extern int __llvm_profile_write_buffer(char *buf);
void plat_pgo_tick(void) {
    static uint64_t t0, last;
    static int every = -1, first;
    uint64_t now = rt_now_us();
    if (every < 0) {
        const char *e = getenv("IW_PGO_SECS"), *f = getenv("IW_PGO_FIRST");
        every = e ? atoi(e) : 60;
        first = f ? atoi(f) : 60;
        t0 = now;
        last = 0;
    }
    if (every <= 0 || now - t0 < (uint64_t)first * 1000000u || (last && now - last < (uint64_t)every * 1000000u))
        return;
    last = now;
    uint64_t sz = __llvm_profile_get_size_for_buffer();
    uint32_t blk = (uint32_t)((sz + 0xFFFFF) & ~0xFFFFFull);
    SceUID b = sceKernelAllocMemBlock("iw_pgo", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, blk, NULL);
    void *base = NULL;
    if (b < 0 || sceKernelGetMemBlockBase(b, &base) < 0) {
        rt_log("pgo: no memory for the profile (%u bytes: %08x)", (unsigned)sz, (unsigned)b);
        return;
    }
    int r = __llvm_profile_write_buffer((char *)base);
    int wr = -1;
    if (r == 0) {
        SceUID fd = sceIoOpen("ux0:data/iw/iw.profraw.tmp", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
        if (fd >= 0) {
            wr = sceIoWrite(fd, base, (SceSize)sz);
            sceIoClose(fd);
            if (wr == (int)sz) {
                sceIoRemove("ux0:data/iw/iw.profraw");
                sceIoRename("ux0:data/iw/iw.profraw.tmp", "ux0:data/iw/iw.profraw");
            }
        }
    }
    sceKernelFreeMemBlock(b);
    rt_log("pgo: the profile written at %.0f s: %u bytes (%d, %d), %.1f ms", (double)(now - t0) / 1e6, (unsigned)sz, r, wr,
           (double)(rt_now_us() - now) / 1000.0);
}
#else
void plat_pgo_tick(void) {}
#endif

PlatMutex *plat_mutex_create(void) {
    PlatMutex *m = memalign(8, sizeof *m);
    sceKernelCreateLwMutex(&m->m, "iw", 0, 0, NULL);
    return m;
}
void plat_mutex_lock(PlatMutex *m) { sceKernelLockLwMutex(&m->m, 1, NULL); }
void plat_mutex_unlock(PlatMutex *m) { sceKernelUnlockLwMutex(&m->m, 1); }

/* LwCond is tied to one LwMutex at creation: create on first use with the mutex it is used with */
PlatCond *plat_cond_create(void) {
    PlatCond *c = memalign(8, sizeof *c);
    memset(c, 0, sizeof *c);
    return c;
}
static void cond_bind(PlatCond *c, PlatMutex *m) {
    if (!c->owner) {
        sceKernelCreateLwCond(&c->c, "iwc", 0, &m->m, NULL);
        c->owner = m;
    }
}
void plat_cond_wait(PlatCond *c, PlatMutex *m) {
    cond_bind(c, m);
    sceKernelWaitLwCond(&c->c, NULL);
}
int plat_cond_timedwait_us(PlatCond *c, PlatMutex *m, uint32_t us) {
    cond_bind(c, m);
    SceUInt32 t = us;
    return sceKernelWaitLwCond(&c->c, &t) < 0;
}
void plat_cond_signal(PlatCond *c) {
    if (c->owner)
        sceKernelSignalLwCond(&c->c);
}
void plat_cond_broadcast(PlatCond *c) {
    if (c->owner)
        sceKernelSignalLwCondAll(&c->c);
}

/* The clock: the 32-bit read (0.28 us against 0.68 for the 64-bit one, the startup log), its upper half from a 64-bit
   reading the vsync thread keeps at most a refresh old (the same clock: exact while that is within half of the 32-bit
   range, 35 minutes) */
static volatile uint64_t s_time_base;
uint64_t plat_time_us(void) {
    uint64_t base = __atomic_load_n(&s_time_base, __ATOMIC_RELAXED);
    if (__builtin_expect(!base, 0)) {
        base = sceKernelGetProcessTimeWide();
        __atomic_store_n(&s_time_base, base, __ATOMIC_RELAXED);
        return base;
    }
    uint32_t lo = sceKernelGetProcessTimeLow();
    uint64_t t = (base & ~0xFFFFFFFFull) | lo;
    if (t + 0x80000000ull < base)
        t += 0x100000000ull;
    else if (t > base + 0x80000000ull)
        t -= 0x100000000ull;
    return t;
}

/* the display's vertical blanks, as they happen (plat_time_us): the PS2's are kept in step with them (kernel.c),
   so that the game finishes a frame once per refresh, in time for it */
#include <psp2/display.h>
volatile uint64_t g_plat_vblank_us;
static volatile uint32_t s_vbl_n, s_vbl_min = ~0u, s_vbl_max;
/* The clocks the game set (plat_init): back from the LiveArea (the PS button) or from the system's sleep the system
   has its own clocks again, and the game ran on at 333 MHz (the BT3 port's "clocks set again"). As the BT3 port:
   only when the whole program was put aside, more than a second between two vertical blanks of this thread (184-186
   looked every two seconds and set them whenever lower: the quick menu (PS button held) froze over a running game
   in 186p), and only clocks below the game's (an overclock the player chose with a plugin is left as it is). */
static volatile int s_clk_arm, s_clk_bus, s_clk_gpu, s_clk_xbar;
static volatile uint32_t s_clk_again;
static void clocks_back(uint32_t away_ms) {
    if (!s_clk_arm)
        return;
    int a = scePowerGetArmClockFrequency(), b = scePowerGetBusClockFrequency(), g = scePowerGetGpuClockFrequency(),
        x = scePowerGetGpuXbarClockFrequency();
    int low = (s_clk_arm > 0 && a < s_clk_arm) || (s_clk_bus > 0 && b < s_clk_bus) || (s_clk_gpu > 0 && g < s_clk_gpu) ||
              (s_clk_xbar > 0 && x < s_clk_xbar);
    if (low) {
        if (s_clk_arm > 0 && a < s_clk_arm) scePowerSetArmClockFrequency(s_clk_arm);
        if (s_clk_bus > 0 && b < s_clk_bus) scePowerSetBusClockFrequency(s_clk_bus);
        if (s_clk_gpu > 0 && g < s_clk_gpu) scePowerSetGpuClockFrequency(s_clk_gpu);
        if (s_clk_xbar > 0 && x < s_clk_xbar) scePowerSetGpuXbarClockFrequency(s_clk_xbar);
        s_clk_again++;
    }
    if (s_clk_again <= 20)
        rt_log("Vita: back after %u ms away (the LiveArea or sleep); the clocks were ARM %d, bus %d, GPU %d, crossbar %d MHz%s",
               away_ms, a, b, g, x, low ? ": set again" : "");
}
static void vsync_thread(void *arg) {
    (void)arg;
    for (;;) {
        sceDisplayWaitVblankStart();
        uint64_t t = sceKernelGetProcessTimeWide(), d = t - g_plat_vblank_us;
        if (g_plat_vblank_us && d > 1000000)
            clocks_back((uint32_t)(d / 1000));
        __atomic_store_n(&s_time_base, t, __ATOMIC_RELAXED);
        if (g_plat_vblank_us && d < 1000000) {
            if (d < s_vbl_min) s_vbl_min = (uint32_t)d;
            if (d > s_vbl_max) s_vbl_max = (uint32_t)d;
        }
        g_plat_vblank_us = t;
        s_vbl_n++;
    }
}
/* (the perf report: the display's blanks since the last report) */
int plat_vsync_report(char *buf, int n, uint64_t wall_us) {
    static uint32_t n0;
    uint32_t c = s_vbl_n;
    int k = snprintf(buf, n, "display: %.1f vertical blanks/s (%u-%u us apart)", wall_us ? (c - n0) * 1e6 / (double)wall_us : 0.0,
                     s_vbl_min == ~0u ? 0 : s_vbl_min, s_vbl_max);
    n0 = c;
    s_vbl_min = ~0u;
    s_vbl_max = 0;
    return k;
}
void plat_sleep_us(uint32_t us) { sceKernelDelayThread(us); }
const char *plat_data_dir(void) { return "ux0:data/iw"; }

/* ------------------------------------------------------------------ log: file + the last lines on screen */

static SceUID s_logfd = -1;
#define TEXT_LINES 30
static char s_lines[TEXT_LINES][120];
static int s_nlines;
static volatile int s_text_dirty;
static volatile int s_boot_text;     /* the text log shown over the boot picture (a FATAL message) */

/* (the file written by a thread of its own, from a ring: each sceIoWrite to the memory card took milliseconds, and a
   line logged from the timer, draw or GS thread held it up that long; IW_LOG_SYNC=1: written at once) */
#define LOGRING (128u << 10)
static char *s_logring;
static volatile uint32_t s_log_head, s_log_tail;   /* (bytes, counting on) */
static volatile int s_log_lock;
static int s_log_async = -1;
/* (a short spin, then the CPU given up: the log thread (priority 190) shares core 0 with the render thread (160);
   holding this lock when render preempted it and logged, it never ran again while render spun here: everything
   stopped, the log too (r120a, frozen on the Bandai Namco screen)) */
static void log_lock(void) {
    for (int spin = 0; __atomic_exchange_n(&s_log_lock, 1, __ATOMIC_ACQUIRE); spin++) {
        if (spin < 200)
            __asm__ volatile("yield");
        else
            sceKernelDelayThread(100);
    }
}
static void log_unlock(void) { __atomic_store_n(&s_log_lock, 0, __ATOMIC_RELEASE); }
static void log_drain_locked(void) {   /* (the caller holds the lock) */
    uint32_t h = s_log_head, t = s_log_tail;
    while (t != h) {
        uint32_t pos = t % LOGRING, run = h - t;
        if (run > LOGRING - pos) run = LOGRING - pos;
        if (s_logfd >= 0) sceIoWrite(s_logfd, s_logring + pos, run);
        t += run;
    }
    s_log_tail = t;
}
/* (a freeze's diagnosis: when neither a picture nor a game step has come for 4 s, where each thread is, written
   straight to the log file, not through the ring or the log's lock, again every 30 s while it lasts) */
volatile uint8_t g_render_where;   /* (gs_gles.c's render thread: 0 waiting for a list, 1 drawing, 2 the movie, 3 showing) */
static void watch_thread(void *arg) {
    (void)arg;
    extern volatile uint32_t g_present_frame, g_task_steps, g_cur_task;
    extern volatile uint8_t g_gs_where, g_draw_where;
    uint32_t lp = g_present_frame, ls = g_task_steps, still = 0, told = 0;
    for (;;) {
        sceKernelDelayThread(500000);
        uint32_t p = g_present_frame, st = g_task_steps;
        if (p != lp || st != ls || (!p && !st)) { lp = p; ls = st; still = 0; told = 0; continue; }   /* (not before the first) */
        still++;
        if (still < 8 || (told && still - told < 60))
            continue;
        told = still;
        CPU *c = kernel_current();
        char b[400];
        int n = snprintf(b, sizeof b, "WATCH: nothing for %u s: picture %u, step %u, task %08x, blank %u; game thread %s "
                         "fn %08x pc %08x (where %d, in the port's code %d: rt.h EEW_); draw thread at %u, GS thread at %u, render thread at %u\n",
                         still / 2, p, st, (unsigned)g_cur_task, (unsigned)g_frame_count, c ? "in" : "idle",
                         c ? c->fn : 0, c ? c->pc : 0, g_perf_where, (int)g_ee_where, g_draw_where, g_gs_where, g_render_where);
        if (s_logfd >= 0 && n > 0) sceIoWrite(s_logfd, b, (SceSize)(n < (int)sizeof b ? n : (int)sizeof b - 1));
    }
}
static void log_thread(void *arg) {
    (void)arg;
    static char buf[16384];
    for (;;) {
        sceKernelDelayThread(50000);
        for (;;) {
            log_lock();
            uint32_t h = s_log_head, t = s_log_tail, run = h - t, pos = t % LOGRING;
            if (run > LOGRING - pos) run = LOGRING - pos;
            if (run > sizeof buf) run = sizeof buf;
            memcpy(buf, s_logring + pos, run);
            s_log_tail = t + run;
            log_unlock();
            if (!run) break;
            if (s_logfd >= 0) sceIoWrite(s_logfd, buf, run);   /* (outside the lock: the writers go on meanwhile) */
        }
    }
}
void plat_log_flush(void) {
    if (!s_logring) return;
    log_lock();
    log_drain_locked();
    log_unlock();
}
void plat_log_write(const char *s, size_t n) {
    if (s_log_async < 0 && s_logfd >= 0) {
        s_log_async = !(getenv("IW_LOG_SYNC") && atoi(getenv("IW_LOG_SYNC")) != 0);
        if (s_log_async) {
            s_logring = malloc(LOGRING);
            if (s_logring) {
                plat_thread_create("log", log_thread, NULL, 64, 0);
                plat_thread_create("watch", watch_thread, NULL, 64, 0);
            }
            else
                s_log_async = 0;
        }
    }
    if (s_log_async > 0 && s_logring) {
        log_lock();
        if (s_log_head + n - s_log_tail > LOGRING)
            log_drain_locked();   /* (full: written here, as before) */
        if (n > LOGRING) {
            if (s_logfd >= 0) sceIoWrite(s_logfd, s, n);
        } else {
            for (size_t k = 0; k < n;) {
                uint32_t pos = (s_log_head + k) % LOGRING, run = (uint32_t)(n - k);
                if (run > LOGRING - pos) run = LOGRING - pos;
                memcpy(s_logring + pos, s + k, run);
                k += run;
            }
            s_log_head += (uint32_t)n;
        }
        log_unlock();
    } else if (s_logfd >= 0)
        sceIoWrite(s_logfd, s, n);
    char line[120];
    size_t k = n < sizeof line - 1 ? n : sizeof line - 1;
    memcpy(line, s, k);
    line[k] = 0;
    char *nl = strchr(line, '\n');
    if (nl)
        *nl = 0;
    if (s_nlines == TEXT_LINES) {
        memmove(s_lines[0], s_lines[1], sizeof s_lines[0] * (TEXT_LINES - 1));
        s_nlines--;
    }
    strcpy(s_lines[s_nlines++], line);
    s_text_dirty = 1;
    if (!strncmp(line, "FATAL", 5))
        s_boot_text = 1;   /* (what went wrong shown over the boot picture) */
}

static volatile uint64_t s_picture_time;   /* when the game last put a picture up */

/* ---- The boot picture (as the Tenkaichi 3 and Conduit 2 ports have it): the LiveArea's sky and logo, the same
   picture as the system's splash (sce_sys/pic0.png, tools/vita/bootimg.py), from the start until the game's first
   picture (gs_gles.c draws it once the GL has the screen). The text log stays under it: shown on a FATAL message,
   or with IW_BOOT_TEXT=1 (env.txt). ---- */
#include <zlib.h>
static uint32_t *s_boot_px;          /* 960 x 544 RGBA */
void *psvDebugScreenBase(void);
static void boot_load(void) {
    SceUID fd = sceIoOpen("app0:boot.z", SCE_O_RDONLY, 0);
    if (fd < 0)
        return;
    int n = (int)sceIoLseek(fd, 0, SCE_SEEK_END);
    sceIoLseek(fd, 0, SCE_SEEK_SET);
    uint8_t *z = n > 0 ? malloc((size_t)n) : NULL;
    if (z && sceIoRead(fd, z, (SceSize)n) == n) {
        uLongf out = 960u * 544u * 4u;
        s_boot_px = malloc(out);
        if (s_boot_px && (uncompress((Bytef *)s_boot_px, &out, z, (uLong)n) != Z_OK || out != 960u * 544u * 4u)) {
            free(s_boot_px);
            s_boot_px = NULL;
        }
    }
    free(z);
    sceIoClose(fd);
    uint32_t *fb = psvDebugScreenBase();
    if (s_boot_px && fb)
        memcpy(fb, s_boot_px, 960u * 544u * 4u);   /* (the text screen's frame buffer: 960 wide, RGBA bytes) */
}
const uint32_t *plat_boot_image(void) { return s_boot_px; }
void plat_boot_done(void) {
    free(s_boot_px);
    s_boot_px = NULL;
}

void plat_present_text(void) {
    if (!s_text_dirty)
        return;
    {
        static int env = -1;
        if (env < 0) env = getenv("IW_BOOT_TEXT") && atoi(getenv("IW_BOOT_TEXT")) != 0;
        if (s_boot_px && !s_boot_text && !env)
            return;   /* (the boot picture up: no log over it) */
    }
    s_text_dirty = 0;
    if (plat_time_us() - s_picture_time < 1000000) {
        /* a picture is up: only the last lines, at the top */
        psvDebugScreenPrintf("\033[H");
        int from = s_nlines > 3 ? s_nlines - 3 : 0;
        for (int i = from; i < s_nlines; i++)
            psvDebugScreenPrintf("%-118.118s\n", s_lines[i]);
        return;
    }
    psvDebugScreenPrintf("\033[H\033[2J");
    for (int i = 0; i < s_nlines; i++)
        psvDebugScreenPrintf("%.118s\n", s_lines[i]);
}

/* the game's picture (RGBA, w x h): scaled to the screen's height, 4:3 centred (or across the screen: wide.c) */
void *psvDebugScreenBase(void);
void plat_present_picture(const uint32_t *rgba, int w, int h) {
    uint32_t *fb = psvDebugScreenBase();
    if (!fb || w <= 0 || h <= 0)
        return;
    const int dh = 544, dw = iw_wide() ? 960 : 725, x0 = (960 - dw) / 2;
    for (int y = 0; y < dh; y++) {
        const uint32_t *src = rgba + (size_t)(y * h / dh) * w;
        uint32_t *dst = fb + (size_t)y * 960 + x0;
        for (int x = 0; x < dw; x++)
            dst[x] = src[x * w / dw];
    }
    s_picture_time = plat_time_us();
}

static volatile int s_gl_active;   /* vitaGL owns the display: no more text screen */

static void screen_thread(void *arg) {
    (void)arg;
    for (;;) {
        if (!s_gl_active)
            plat_present_text();
        sceKernelDelayThread(200000);
    }
}

/* ------------------------------------------------------------------ GL (vitaGL), on the render thread */
#include <vitaGL.h>
#ifndef SCE_KERNEL_MAX_MAIN_CDIALOG_MEM_SIZE
#define SCE_KERNEL_MAX_MAIN_CDIALOG_MEM_SIZE 0x8C6000   /* (vitaGL's mem_utils.h) */
#endif
int plat_gl_init(void) {
    s_gl_active = 1;
    sceKernelDelayThread(250000);   /* let the text screen thread finish its last frame */
    vglSetupRuntimeShaderCompiler(SHARK_OPT_DEFAULT, GL_TRUE, GL_FALSE, GL_FALSE);
    /* (this vitaGL's init returns whether it had to lower the resolution, not whether it worked: GL_FALSE is the
       normal outcome) */
    /* scenes a render target can have under way at once (GXM's scenesPerFrame; vitaGL's default 1): the game
       draws into a target, then another, then the first again in one frame, and a target is begun again while its
       last scene may still be on the GPU (build 56, a scene per draw by mistake: the top of the picture came from
       another frame). IW_RT_SCENES (the targets; the screen: 2) */
    {
        const char *e = getenv("IW_RT_SCENES");
        int n = e ? atoi(e) : 4;
        if (n < 1) n = 1;
        if (n > 8) n = 8;
        vglSetupRenderTargetScenesNum(2, (uint8_t)n);
        rt_log("vitaGL: render targets for %d scenes at once (the screen 2)", n);
    }
    /* IW_VGL_CACHED=1 (a test): vitaGL's memory pools in cached memory (vglUseCachedMem): its copies of vertices and
       textures (sceClibMemcpy, a fifth of the render thread) into uncached memory become cached writes */
    if (getenv("IW_VGL_CACHED") && atoi(getenv("IW_VGL_CACHED")) != 0) {
        vglUseCachedMem(GL_TRUE);
        rt_log("vitaGL: memory pools cached (IW_VGL_CACHED)");
    }
    /* IW_MSAA=2 / 4 (a test): every render target multisampled (vitaGL's msaa mode is global: the frame, the
       copies, the shadow maps; depth buffers 2 / 4 times the samples), the edges of the 3D smoothed as Killzone
       Mercenary's at the screen's resolution; the GPU's cost and the memory to be seen (IW_GPU_PROF) */
#ifndef IW_MSAA_DEFAULT
#define IW_MSAA_DEFAULT 0   /* (-DIW_MSAA_DEFAULT=4: a play build with it, iw-vita-NNNm.vpk) */
#endif
    SceGxmMultisampleMode msaa = SCE_GXM_MULTISAMPLE_NONE;
    {
        int m = getenv("IW_MSAA") ? atoi(getenv("IW_MSAA")) : IW_MSAA_DEFAULT;
        if (m == 2) msaa = SCE_GXM_MULTISAMPLE_2X;
        else if (m >= 4) msaa = SCE_GXM_MULTISAMPLE_4X;
        if (m) rt_log("vitaGL: %dx multisampling (IW_MSAA)", m >= 4 ? 4 : 2);
    }
    /* IW_VGL_PARAM_MB=n (a test, build 191): GXM's parameter buffer, the binned geometry of the scenes in flight
       (vitaGL's default 16 MB). When a scene's geometry outgrows it the GPU renders the scene in parts (a partial
       render: colour and depth stored and loaded back in the middle of the scene), a cost the GPU lines show as a
       slow scene. The Burst Limit port's fight waited ~250 ms a frame where it had too little. */
    if (getenv("IW_VGL_PARAM_MB")) {
        int mb = atoi(getenv("IW_VGL_PARAM_MB"));
        if (mb >= 4 && mb <= 64) {
            vglSetParamBufferSize((uint32_t)mb << 20);
            rt_log("vitaGL: GXM parameter buffer %d MB (IW_VGL_PARAM_MB)", mb);
        }
    }
    /* (as vglInitExtended, but leaving the physically contiguous memory to the movie player's pictures: all of it since
       build 198 (an app has 18 MB; vitaGL took 2, which it used only once its main memory was full, and a movies/hd
       copy's player asks for 18: r197e's opening showed nothing); vitaGL's pool of it none) */
    GLboolean r = vglInitWithCustomThreshold(0, 960, 544, 16 * 1024 * 1024, 0, 256 * 1024 * 1024,
                                             SCE_KERNEL_MAX_MAIN_CDIALOG_MEM_SIZE, msaa);
    /* shaders compiled in glCompileShader (in pairs, as the back end does), so that a failure shows there with its
       log instead of inside glLinkProgram (the default, postponed mode, crashes linking a shader that failed) */
    vglSetSemanticBindingMode(VGL_MODE_SHADER_PAIR);
    plat_phycont_probe("after vitaGL");
    phycont_keep();
    if (s_keep)
        plat_phycont_probe("the movie block kept");
    const char *ren = (const char *)glGetString(GL_RENDERER);
    rt_log("vitaGL: up (%d), renderer %s", (int)r, ren ? ren : "?");
    return 0;
}
void plat_gl_screen(int *w, int *h) { *w = 960; *h = 544; }
/* What is on the screen (IW_SCREEN_LOG presents, default 5000: the intro and title): after a swap, the display
   buffer that vitaGL draws into next holds the picture of three swaps ago, finished and shown (at most two swaps
   wait in the display queue); its mean brightness over a grid of the 4:3 picture is logged with the list frame it
   came from, 16 to a line, so pictures that flash (a frame darker or brighter than its neighbours) show up. */
extern void *gxm_color_surfaces_addr[];
extern unsigned int gxm_back_buffer_index;
extern int DISPLAY_STRIDE;
extern volatile uint32_t g_present_frame;
/* ---- the pace of a decimated fight's pictures (gs_gles.c has the why): each display buffer's picture carries its
   step's time on the game's clock; vitaGL's display thread calls pace_display_cb when the picture's rendering is
   done, just before it sets the buffer for the next refresh: held there until its time (the step's plus a delay
   that follows how late the pictures come, at most IW_PACE_MAX_MS), at the refresh before which it is due. The
   render thread is not held (at most two pictures wait in the display queue). ---- */
static volatile uint64_t s_pace_nom[8];
static volatile uint64_t s_swap_us[8];   /* (when each buffer's picture was handed to vitaGL: the GPU's latency) */
volatile uint64_t g_gpu_lat_sum;
volatile uint32_t g_gpu_lat_n, g_gpu_lat_max;
extern volatile uint64_t g_pace_nominal_next;
extern uint64_t g_pace_d_us;
extern volatile uint32_t g_pace_n, g_pace_late, g_pace_waited_us, g_pace_judder_n, g_pace_judder_sum, g_pace_r_max, g_pace_r_min;
extern volatile uint64_t g_pace_r_sum;
extern volatile uint32_t g_ab_mask;
extern void *gxm_color_surfaces_addr[];
extern uint8_t gxm_display_buffer_count;
/* ---- IW_SCREEN_GRID=step,n[,step,n]: from that logic step on, n pictures each logged as the mean brightness of a
   32 x 18 grid of the screen (cells of 30 x 30, 16 samples each; a byte per cell in hex, two lines of 288), the second
   line ending with the draw thread's notes for the picture (gs_gles.c g_pic_*): tools/vita/gridblink.py finds the
   cells that flicker (a picture unlike both its neighbours, which are alike), for the flickers the runner's captures
   (seconds apart) miss. Read as vitaGL's display thread is about to show the buffer (pace_display_cb: its rendering
   done, what goes on the screen), or with IW_GRID_AT=swap as before (195d), after the swap: the buffer three swaps
   old, which a GPU more than two pictures behind (r194x: pictures done up to 110 ms after their swap) has not
   finished, its bottom tiles still the older picture's. ---- */
static uint32_t s_buf_frame[8];
static uint8_t s_buf_set[8];
static char s_buf_note[8][64];
static int s_grid_on = -1, s_grid_win, s_grid_cb;
static uint32_t s_grid_step[2], s_grid_n[2];
static void grid_init(void) {
    const char *e = getenv("IW_SCREEN_GRID");
    unsigned s0 = 0, n0 = 0, s1 = 0, n1 = 0;
    s_grid_on = e && sscanf(e, "%u,%u,%u,%u", &s0, &n0, &s1, &n1) >= 2;
    s_grid_step[0] = s0; s_grid_n[0] = n0; s_grid_step[1] = s1; s_grid_n[1] = n1;
    s_grid_win = 0;
    s_grid_cb = !(getenv("IW_GRID_AT") && !strcmp(getenv("IW_GRID_AT"), "swap"));
    if (s_grid_on)
        rt_log("screen grid: %u pictures from step %u, %u from step %u, read %s", n0, s0, n1, s1,
               s_grid_cb ? "as each is shown (the display thread)" : "after the swap (IW_GRID_AT=swap)");
}
/* IW_GRID_DUMP=n (195f, with IW_SCREEN_GRID): in each window, after its 20th picture, the first n pictures whose
   bottom row of cells changed from the picture before by more than 14 in a cell are logged with that picture before
   them: the screen's bottom 112 rows, columns 0-719, every other pixel each way (360 x 56), as "gdump <picture>
   <0 before / 1 it> <line> <hex RGB>" lines (tools/vita/gdump.py makes PNGs of them) */
#define GD_W 360
#define GD_H 56
static uint8_t s_gd_prev[GD_W * GD_H * 3], s_gd_cur[GD_W * GD_H * 3];
static int s_gd_n = -1, s_gd_left[2], s_gd_pics, s_gd_have;
static uint8_t s_gd_prev_row[32];
static uint32_t s_gd_prev_frame;
static void gd_crop(const uint32_t *gfb, int stride, uint8_t *out) {
    for (int y = 0; y < GD_H; y++) {
        const uint32_t *row = gfb + (size_t)(432 + y * 2) * stride;
        for (int x = 0; x < GD_W; x++) {
            uint32_t p = row[x * 2];
            uint8_t *q = out + (y * GD_W + x) * 3;
            q[0] = (uint8_t)p; q[1] = (uint8_t)(p >> 8); q[2] = (uint8_t)(p >> 16);
        }
    }
}
static void gd_log(const uint8_t *img, uint32_t frame, int which) {
    static const char hx[] = "0123456789abcdef";
    static char line[1100];
    int o = 0, ln = 0;
    for (int i = 0; i < GD_W * GD_H * 3; i++) {
        if (o == 0) o = snprintf(line, sizeof line, "gdump %u %d %d ", (unsigned)frame, which, ln);
        line[o++] = hx[img[i] >> 4];
        line[o++] = hx[img[i] & 15];
        if (o >= 1000 || i == GD_W * GD_H * 3 - 1) {
            line[o] = 0;
            rt_log("%s", line);
            o = 0;
            ln++;
        }
    }
}
static void grid_sample(const uint32_t *gfb, unsigned b) {
    extern volatile uint32_t g_task_steps;
    if (s_grid_win >= 2 || s_grid_n[s_grid_win] == 0 || g_task_steps < s_grid_step[s_grid_win] || !gfb || !s_buf_set[b])
        return;
    static char gl[640];
    const int stride = DISPLAY_STRIDE > 0 ? DISPLAY_STRIDE : 960;
    static const char hx[] = "0123456789abcdef";
    int o = 0;
    if (s_gd_n < 0) {
        s_gd_n = getenv("IW_GRID_DUMP") ? atoi(getenv("IW_GRID_DUMP")) : 0;
        s_gd_left[0] = s_gd_left[1] = s_gd_n;
    }
    uint8_t row17[32];
    for (int cy = 0; cy < 18; cy++) {
        if (cy == 0 || cy == 9)   /* (two lines of 9 rows: rt_log's lines are at most 1 KB) */
            o = snprintf(gl, sizeof gl, "grid %u %u %c ", (unsigned)s_buf_frame[b], (unsigned)g_task_steps, cy ? 'b' : 'a');
        for (int cx = 0; cx < 32; cx++) {
            uint32_t sum = 0;
            for (int sy = 0; sy < 4; sy++) {
                const uint32_t *row = gfb + (size_t)(cy * 30 + 4 + sy * 7) * stride + cx * 30 + 4;
                for (int sx = 0; sx < 4; sx++) {
                    uint32_t p = row[sx * 7];
                    sum += ((p & 0xFF) * 2 + ((p >> 8) & 0xFF) * 5 + ((p >> 16) & 0xFF)) >> 3;
                }
            }
            sum >>= 4;
            if (cy == 17) row17[cx] = (uint8_t)sum;
            gl[o++] = hx[sum >> 4];
            gl[o++] = hx[sum & 15];
        }
        if (cy == 8 || cy == 17) {
            gl[o] = 0;
            if (cy == 17)
                rt_log("%s %s", gl, s_buf_note[b]);
            else
                rt_log("%s", gl);
        }
    }
    if (s_gd_n > 0) {   /* (IW_GRID_DUMP) */
        static int gd_win = -1;
        if (gd_win != s_grid_win) { gd_win = s_grid_win; s_gd_pics = 0; s_gd_have = 0; }
        gd_crop(gfb, stride, s_gd_cur);
        int jump = 0;
        for (int cx = 0; cx < 24 && s_gd_have; cx++) {
            int d = (int)row17[cx] - (int)s_gd_prev_row[cx];
            if (d > 14 || d < -14) jump = 1;
        }
        if (jump && s_gd_pics >= 20 && s_gd_left[s_grid_win] > 0) {
            s_gd_left[s_grid_win]--;
            gd_log(s_gd_prev, s_gd_prev_frame, 0);
            gd_log(s_gd_cur, s_buf_frame[b], 1);
        }
        memcpy(s_gd_prev, s_gd_cur, sizeof s_gd_prev);
        memcpy(s_gd_prev_row, row17, sizeof s_gd_prev_row);
        s_gd_prev_frame = s_buf_frame[b];
        s_gd_have = 1;
        s_gd_pics++;
    }
    if (--s_grid_n[s_grid_win] == 0) s_grid_win++;
}
static void pace_display_cb(void *framebuf) {
    if (s_grid_on > 0 && s_grid_cb)   /* (IW_SCREEN_GRID: the picture as it goes on the screen) */
        for (int i = 0; i < gxm_display_buffer_count && i < 8; i++)
            if (gxm_color_surfaces_addr[i] == framebuf)
                grid_sample((const uint32_t *)framebuf, (unsigned)i);
    static int on = -1, dmax, decay;
    static uint64_t prev_nom, prev_show;
    if (on < 0) {
        /* (on by default: r117d, uneven by 0.19-0.25 refreshes a picture against 0.44-1.20, the pictures drawn as many) */
        on = getenv("IW_PACE") ? atoi(getenv("IW_PACE")) != 0 : 1;
        dmax = (getenv("IW_PACE_MAX_MS") ? atoi(getenv("IW_PACE_MAX_MS")) : 120) * 1000;
        decay = getenv("IW_PACE_DECAY_US") ? atoi(getenv("IW_PACE_DECAY_US")) : 300;
    }
    uint64_t nom = 0, sw = 0;
    for (int i = 0; i < gxm_display_buffer_count && i < 8; i++)
        if (gxm_color_surfaces_addr[i] == framebuf) {
            nom = s_pace_nom[i];
            sw = s_swap_us[i];
        }
    uint64_t now = rt_now_us(), toff = plat_time_us() - now;   /* (the step times are rt_now_us's) */
    if (sw && now > sw && now - sw < 1000000) {   /* (the swap to the display thread: the GPU's work, and any wait behind
                                                     the picture before it in the display queue) */
        uint32_t l = (uint32_t)(now - sw);
        g_gpu_lat_sum += l;
        g_gpu_lat_n++;
        if (l > g_gpu_lat_max) g_gpu_lat_max = l;
    }
    const uint64_t P = 16683;
    if (!nom || (now < nom && nom - now > 200000) || (now >= nom && now - nom > 1000000)) {
        prev_nom = 0;
        return;
    }
    uint32_t r = now > nom ? (uint32_t)(now - nom) : 0;   /* (ready before its step's time: the game ran ahead, IW_DEC_AHEAD) */
    g_pace_r_sum += r;
    if (r > g_pace_r_max) g_pace_r_max = r;
    if (r < g_pace_r_min) g_pace_r_min = r;
    int pace = on ^ ((g_ab_mask & 524288u) != 0);   /* (IW_AB=pace) */
    uint64_t show = now;
    /* (the delay: the fourth latest of the last 32 pictures' readiness (the slowest one in eight goes up when ready,
       out of step), 2 ms over it, at most dmax) */
    static uint32_t rs[32], rn;
    rs[rn++ & 31] = r;
    {
        uint32_t top[4] = {0, 0, 0, 0}, n = rn < 32 ? rn : 32;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t v = rs[i];
            for (int j = 0; j < 4; j++)
                if (v > top[j]) { uint32_t t = top[j]; top[j] = v; v = t; }
        }
        uint32_t d = (n >= 8 ? top[3] : top[0]) + 2000;
        g_pace_d_us = d < (uint32_t)dmax ? d : (uint32_t)dmax;
    }
    (void)decay;
    if (pace) {
        if (r > g_pace_d_us) {
            g_pace_late++;
        } else {
            uint64_t target = nom + g_pace_d_us;
            /* (the refresh nearest the target; set the buffer a little before it: it goes up at the next one) */
            uint64_t vb = g_plat_vblank_us > toff ? g_plat_vblank_us - toff : 0, release = target;
            if (vb && vb <= target && target - vb < 1000000) {
                uint64_t k = (target - vb + P / 2) / P;
                release = vb + k * P;
                release = release > 2000 ? release - 2000 : release;
            }
            if (now + 300 < release) {
                uint64_t w0 = now, cap = now + 4 * P;   /* (never more than four refreshes in one) */
                if (release > cap) release = cap;
                while (now + 300 < release) {
                    uint64_t left = release - now;
                    sceKernelDelayThread(left > 2000 ? (SceUInt)(left - 1000) : 200);
                    now = rt_now_us();
                }
                g_pace_waited_us += (uint32_t)(now - w0);
            }
        }
        show = now;
    }
    if (prev_nom && nom > prev_nom) {   /* (how far apart they go up against how far apart their steps are, in refreshes) */
        int64_t ds = (int64_t)((nom - prev_nom + P / 2) / P), dw = (int64_t)((show - prev_show + P / 2) / P);
        g_pace_judder_sum += (uint32_t)(dw > ds ? dw - ds : ds - dw);
        g_pace_judder_n++;
    }
    prev_nom = nom;
    prev_show = show;
    g_pace_n++;
}
void plat_gl_present(int w, int h) {
    (void)w;
    (void)h;
    {   /* (this picture's step time, for the display thread's pace) */
        static int cb_set;
        if (!cb_set) {
            cb_set = 1;
            vglSetDisplayCallback(pace_display_cb);
        }
        s_pace_nom[gxm_back_buffer_index & 7] = g_pace_nominal_next;
        g_pace_nominal_next = 0;
    }
    static int left = -1;
    if (left < 0)
        left = getenv("IW_SCREEN_LOG") ? atoi(getenv("IW_SCREEN_LOG")) : 5000;
    unsigned b = gxm_back_buffer_index & 7;   /* (the buffer this picture was drawn into) */
    if (s_grid_on < 0)
        grid_init();
    s_buf_frame[b] = g_present_frame;
    if (s_grid_on > 0) {   /* (IW_SCREEN_GRID: what the draw thread did for this picture, gs_gles.c g_pic_*) */
        extern volatile uint32_t g_pic_lists, g_pic_scenes, g_pic_zload70, g_pic_flush, g_pic_noop, g_pic_zclr;
        extern volatile uint32_t g_task_steps;
        snprintf(s_buf_note[b], sizeof s_buf_note[b], "l%u s%u z%u f%u n%u c%u t%u", g_pic_lists, g_pic_scenes, g_pic_zload70,
                 g_pic_flush, g_pic_noop, g_pic_zclr, g_task_steps);
        g_pic_lists = g_pic_scenes = g_pic_zload70 = g_pic_flush = g_pic_noop = g_pic_zclr = 0;
    }
    __atomic_store_n(&s_buf_set[b], 1, __ATOMIC_RELEASE);
    s_swap_us[b] = rt_now_us();
    vglSwapBuffers(GL_FALSE);
    if (s_grid_on > 0 && !s_grid_cb) {   /* (IW_GRID_AT=swap: the buffer three swaps old, as in 195d) */
        unsigned gb = gxm_back_buffer_index & 7;
        grid_sample((const uint32_t *)gxm_color_surfaces_addr[gb], gb);
    }
    if (left <= 0)
        return;
    unsigned nb = gxm_back_buffer_index & 7;
    const uint32_t *fb = (const uint32_t *)gxm_color_surfaces_addr[nb];
    if (!fb || !s_buf_set[nb])
        return;
    left--;
    uint32_t sum = 0;
    const int stride = DISPLAY_STRIDE > 0 ? DISPLAY_STRIDE : 960;
    for (int gy = 0; gy < 16; gy++) {
        const uint32_t *row = fb + (size_t)(17 + gy * 34) * stride;
        for (int gx = 0; gx < 32; gx++) {
            uint32_t p = row[129 + gx * 22];   /* (ABGR: the 4:3 picture is x 117..841) */
            sum += ((p & 0xFF) * 2 + ((p >> 8) & 0xFF) * 5 + ((p >> 16) & 0xFF)) >> 3;
        }
    }
    static char line[400];
    static int n, o;
    if (n == 0)
        o = snprintf(line, sizeof line, "screen:");
    o += snprintf(line + o, sizeof line - o, " %u:%.1f", (unsigned)s_buf_frame[nb], sum / 512.0);
    if (++n == 16 || left == 0) {
        rt_log("%s", line);
        n = 0;
    }
}

static char s_startup[4096];
/* a line for the log now and again after the run's first line (plat_startup_report) */
static void startup_log(const char *fmt, ...) {
    char line[640];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    rt_log("%s", line);
    snprintf(s_startup + strlen(s_startup), sizeof s_startup - strlen(s_startup), "%s\n", line);
}

/* ---- plat_copy: the DMA engine for the bigger copies, if it copies right (cache lines around the ends included:
   the queues' entries sit next to each other) and is faster than memcpy at that size, both measured here ---- */
static uint32_t s_dmac_min;   /* the smallest copy that goes to the DMA engine (0: none) */
static int s_clib;            /* the system's memcpy (sceClibMemcpy) measured faster than newlib's */
void plat_copy(void *dst, const void *src, size_t n) {
    if (s_dmac_min && n >= s_dmac_min)
        sceDmacMemcpy(dst, src, n);
    else if (s_clib)
        sceClibMemcpy(dst, src, n);
    else
        memcpy(dst, src, n);
}
static void plat_copy_init(void) {
    const uint32_t N = 2u << 20;
    uint8_t *src = memalign(64, N), *dst = memalign(64, N + 4096);
    if (!src || !dst) {
        free(src);
        free(dst);
        return;
    }
    for (uint32_t i = 0; i < N; i++)
        src[i] = (uint8_t)(i * 7 + (i >> 11));
    memset(dst, 0x5A, N + 4096);
    /* right? copies at odd places, with the bytes just around them written by the CPU (still in its cache) */
    int ok = 1;
    static const uint32_t offs[][3] = {{0, 0, 4096}, {16, 48, 4128}, {48, 16, 16400}, {32, 1008, 65552}, {112, 80, 2048}};
    for (unsigned t = 0; t < sizeof offs / sizeof offs[0] && ok; t++) {
        uint32_t d = 1024 + offs[t][0], so = offs[t][1], n = offs[t][2];
        for (uint32_t k = 1; k <= 64; k++) {
            dst[d - k] = (uint8_t)(0xA0 + k);
            dst[d + n + k - 1] = (uint8_t)(0xC0 + k);
        }
        sceDmacMemcpy(dst + d, src + so, n);
        if (memcmp(dst + d, src + so, n) != 0)
            ok = 0;
        for (uint32_t k = 1; k <= 64 && ok; k++)
            if (dst[d - k] != (uint8_t)(0xA0 + k) || dst[d + n + k - 1] != (uint8_t)(0xC0 + k))
                ok = 0;
        /* and again after the CPU has read the destination (lines in its cache that the engine must not leave
           stale) */
        for (uint32_t i = 0; i < n; i++)
            src[so + i] ^= 0xFF;
        sceDmacMemcpy(dst + d, src + so, n);
        if (memcmp(dst + d, src + so, n) != 0)
            ok = 0;
    }
    /* faster? the 2 MB in pieces of each size, both ways */
    static const uint32_t sizes[] = {2048, 4096, 8192, 16384, 65536};
    double mc[5], dm[5], cl[5];
    for (int z = 0; z < 5; z++) {
        uint32_t sz = sizes[z];
        uint64_t t0 = sceKernelGetProcessTimeWide();
        for (uint32_t o = 0; o + sz <= N; o += sz)
            memcpy(dst + o, src + o, sz);
        uint64_t t1 = sceKernelGetProcessTimeWide();
        for (uint32_t o = 0; o + sz <= N; o += sz)
            sceDmacMemcpy(dst + o, src + o, sz);
        uint64_t t2 = sceKernelGetProcessTimeWide();
        for (uint32_t o = 0; o + sz <= N; o += sz)
            sceClibMemcpy(dst + o, src + o, sz);
        uint64_t t3 = sceKernelGetProcessTimeWide();
        mc[z] = 2.0 / ((double)(t1 - t0) / 1e6 + 1e-9);
        dm[z] = 2.0 / ((double)(t2 - t1) / 1e6 + 1e-9);
        cl[z] = 2.0 / ((double)(t3 - t2) / 1e6 + 1e-9);
    }
    /* sceClibMemcpy right too? */
    int clib_ok = 1;
    for (uint32_t t = 0; t < 64 && clib_ok; t++) {
        uint32_t d = 1024 + t * 4, so = t * 12, n = 100 + t * 997;
        sceClibMemcpy(dst + d, src + so, n);
        clib_ok = memcmp(dst + d, src + so, n) == 0;
    }
    s_clib = clib_ok && cl[1] + cl[3] > (mc[1] + mc[3]) * 1.1;
    double bc[5];   /* the CPU copy plat_copy uses below the threshold */
    for (int z = 0; z < 5; z++)
        bc[z] = s_clib ? cl[z] : mc[z];
    s_dmac_min = 0;
    if (ok && !(getenv("IW_DMAC") && atoi(getenv("IW_DMAC")) == 0)) {
        for (int z = 4; z >= 0 && dm[z] > bc[z] * 1.25; z--)
            s_dmac_min = sizes[z];
    }
    char line[640], dm_s[64];
    if (s_dmac_min)
        snprintf(dm_s, sizeof dm_s, "the DMA engine for copies of %u bytes or more", (unsigned)s_dmac_min);
    else
        snprintf(dm_s, sizeof dm_s, "the DMA engine not used");
    snprintf(line, sizeof line, "Vita: DMA engine copies %s; MB/s memcpy / sceClibMemcpy / DMA by size: 2K %.0f/%.0f/%.0f 4K %.0f/%.0f/%.0f 8K %.0f/%.0f/%.0f 16K %.0f/%.0f/%.0f 64K %.0f/%.0f/%.0f; %s, %s",
             ok ? "right" : "WRONG", mc[0], cl[0], dm[0], mc[1], cl[1], dm[1], mc[2], cl[2], dm[2], mc[3], cl[3], dm[3], mc[4], cl[4], dm[4],
             s_clib ? "sceClibMemcpy for the others" : "memcpy for the others", dm_s);
    rt_log("%s", line);
    snprintf(s_startup + strlen(s_startup), sizeof s_startup - strlen(s_startup), "%s\n", line);
    free(src);
    free(dst);
}

/* (what plat_init measured, logged again after the run's first line) */
void plat_startup_report(void) {
    char *p = s_startup;
    while (*p) {
        char *e = strchr(p, '\n');
        if (!e) break;
        *e = 0;
        rt_log("%s", p);
        p = e + 1;
    }
}

/* the unpacks' copy, measured (the draw thread's VIF data into VU memory: a fifth of its time in a fight): 512 KB
   from memory the caches do not have (written long before, as the game's packets are) into a 16 KB buffer, without
   and with the source read ahead by 64..512 bytes; then 256 KB the L2 has (read just before, the first-level cache
   emptied of it) without and with a read-ahead of 256; MB/s */
static void __attribute__((noinline)) bench_copy(uint8_t *d, const uint8_t *s, uint32_t n, uint32_t pf) {
    for (uint32_t o = 0; o < n; o += 64) {
        if (pf) {
            __builtin_prefetch(s + o + pf);
            __builtin_prefetch(s + o + pf + 32);
        }
        uint32x4_t a = vld1q_u32((const uint32_t *)(s + o)), b = vld1q_u32((const uint32_t *)(s + o + 16));
        uint32x4_t c = vld1q_u32((const uint32_t *)(s + o + 32)), e = vld1q_u32((const uint32_t *)(s + o + 48));
        uint8_t *q = d + (o & 16383);
        vst1q_u32((uint32_t *)q, a);
        vst1q_u32((uint32_t *)(q + 16), b);
        vst1q_u32((uint32_t *)(q + 32), c);
        vst1q_u32((uint32_t *)(q + 48), e);
    }
}
static volatile uint32_t s_bench_sink;
static void bench_touch(const uint8_t *p, uint32_t n) {
    uint32_t s = 0;
    for (uint32_t o = 0; o < n; o += 32)
        s += p[o];
    s_bench_sink += s;
}
static void copy_bench(void) {
    uint8_t *src = memalign(64, 7 << 20), *dst = memalign(64, 16 << 10), *ev = memalign(64, 128 << 10);
    if (!src || !dst || !ev) {
        free(src); free(dst); free(ev);
        return;
    }
    memset(src, 3, 7 << 20);
    memset(ev, 1, 128 << 10);
    static const uint32_t dist[] = {0, 64, 128, 256, 512};
    double cold[5], warm[2];
    uint32_t off = 0;
    for (int v = 0; v < 5; v++) {
        uint64_t t0 = sceKernelGetProcessTimeWide();
        bench_copy(dst, src + off, 512 << 10, dist[v]);
        uint64_t t1 = sceKernelGetProcessTimeWide();
        cold[v] = 0.5 / ((double)(t1 - t0) / 1e6 + 1e-9);
        off += 512 << 10;
    }
    for (int v = 0; v < 2; v++) {
        const uint8_t *w = src + (5 << 20) + (uint32_t)v * (256 << 10);
        bench_touch(w, 256 << 10);
        bench_touch(ev, 128 << 10);   /* (the first-level cache's 32 KB filled with something else) */
        uint64_t t0 = sceKernelGetProcessTimeWide();
        bench_copy(dst, w, 256 << 10, v ? 256 : 0);
        uint64_t t1 = sceKernelGetProcessTimeWide();
        warm[v] = 0.25 / ((double)(t1 - t0) / 1e6 + 1e-9);
    }
    startup_log("Vita: the unpacks' copy, MB/s: from memory not cached %.0f, read ahead 64 %.0f, 128 %.0f, 256 %.0f, 512 %.0f; from the L2 %.0f, read ahead 256 %.0f",
                cold[0], cold[1], cold[2], cold[3], cold[4], warm[0], warm[1]);
    free(src);
    free(dst);
    free(ev);
}

void plat_init(void) {
    setenv("BT3_GS", "gpu", 0);   /* the GPU back end draws (runtime/gpu/gs_gles.c on vitaGL) */
    sceIoMkdir("ux0:data/iw", 0777);
    /* (each run its own log: the last one kept as log-prev.txt; appended run after run it grew to 9 MB, which the
       tests' Wi-Fi fetch timed out on, and a memory card would only fill) */
    sceIoRemove("ux0:data/iw/log-prev.txt");
    sceIoRename("ux0:data/iw/log.txt", "ux0:data/iw/log-prev.txt");
    s_logfd = sceIoOpen("ux0:data/iw/log.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    psvDebugScreenInit();
    boot_load();
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);   /* (L2 / R2: plat_pad_buttons) */
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);  /* (build 258: or the screen's halves) */
    rt_log("Vita: ARM clock %d MHz, bus %d MHz, GPU %d MHz", scePowerGetArmClockFrequency(),
           scePowerGetBusClockFrequency(), scePowerGetGpuClockFrequency());
    /* ux0:data/iw/env.txt: NAME=VALUE lines, the PC build's environment variables (IW_FRAMESKIP=0 ...). A play
       build (-DIW_PLAY: one to play by hand) leaves it alone: a test round stopped midway can leave its settings
       there (an IW_PAD_SEQ would press the buttons for whoever plays), and a play build runs as a release would. */
#ifdef IW_PLAY
    rt_log("play build: the tests' settings (ux0:data/iw/env.txt) not read");
    SceUID fd = -1;
#else
    SceUID fd = sceIoOpen("ux0:data/iw/env.txt", SCE_O_RDONLY, 0);
#endif
    if (fd >= 0) {
        static char buf[8192];   /* (IW_PAD_SEQ scripts run long) */
        int n = sceIoRead(fd, buf, sizeof buf - 1);
        sceIoClose(fd);
        if (n > 0) {
            buf[n] = 0;
            for (char *line = strtok(buf, "\r\n"); line; line = strtok(NULL, "\r\n")) {
                char *eq = strchr(line, '=');
                if (line[0] == '#' || !eq)
                    continue;
                *eq = 0;
                setenv(line, eq + 1, 1);
                rt_log("env.txt: %s=%s", line, eq + 1);
            }
        }
    }
    /* (after env.txt: IW_CORE3 decides their core) */
    plat_thread_create("screen", screen_thread, NULL, 64, 0);
    plat_thread_create("vsync", vsync_thread, NULL, 64, 0);
    {   /* the clocks: ARM 444, bus 222, GPU 222 MHz unless env.txt says otherwise */
        const char *a = getenv("IW_ARM_MHZ"), *b = getenv("IW_BUS_MHZ"), *g = getenv("IW_GPU_MHZ");
        int arm = a ? atoi(a) : 444, bus = b ? atoi(b) : 222, gpu = g ? atoi(g) : 222;
        int ra = arm > 0 ? scePowerSetArmClockFrequency(arm) : 0;
        int rb = bus > 0 ? scePowerSetBusClockFrequency(bus) : 0;
        int rg = gpu > 0 ? scePowerSetGpuClockFrequency(gpu) : 0;
        /* the GPU's crossbar (its path to memory: textures, the frame buffers' loads and stores) at its highest
           official clock too, 166 MHz (the system leaves it at 111) */
        const char *x = getenv("IW_XBAR_MHZ");
        int xbar = x ? atoi(x) : 166;
        int rx = xbar > 0 ? scePowerSetGpuXbarClockFrequency(xbar) : 0;
        s_clk_bus = bus; s_clk_gpu = gpu; s_clk_xbar = xbar;
        s_clk_arm = arm != 0 ? arm : -1;   /* (last: clocks_back acts once it is set) */
        rt_log("Vita: clocks set (%08x %08x %08x %08x): ARM %d MHz, bus %d MHz, GPU %d MHz, GPU crossbar %d MHz", (unsigned)ra, (unsigned)rb,
               (unsigned)rg, (unsigned)rx, scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(), scePowerGetGpuClockFrequency(),
               scePowerGetGpuXbarClockFrequency());
        snprintf(s_startup + strlen(s_startup), sizeof s_startup - strlen(s_startup), "Vita: clocks ARM %d MHz, bus %d MHz, GPU %d MHz, crossbar %d MHz\n",
                 scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(), scePowerGetGpuClockFrequency(), scePowerGetGpuXbarClockFrequency());
    }
#ifndef IW_PLAY   /* (build 194: the measurements only, ~0.6 s of the start; a play build goes without them: plat_copy_init still decides) */
    {
        {   /* the locks, measured once: an LwMutex's lock / unlock with nobody else on it, a cond signal with nobody
               waiting, and an atomic compare-and-swap pair, 20000 each (the kernel's lock K is taken ~6 times a DMA
               transfer, ~4000 transfers a second) */
            PlatMutex *mx = plat_mutex_create();
            PlatCond *cv = plat_cond_create();
            uint64_t t0 = sceKernelGetProcessTimeWide();
            for (int k = 0; k < 20000; k++) { plat_mutex_lock(mx); plat_mutex_unlock(mx); }
            uint64_t t1 = sceKernelGetProcessTimeWide();
            plat_mutex_lock(mx);
            for (int k = 0; k < 20000; k++) plat_cond_signal(cv);
            plat_mutex_unlock(mx);
            uint64_t t2 = sceKernelGetProcessTimeWide();
            static volatile int at;
            for (int k = 0; k < 20000; k++) {
                int e = 0;
                while (!__atomic_compare_exchange_n(&at, &e, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) e = 0;
                __atomic_store_n(&at, 0, __ATOMIC_RELEASE);
            }
            uint64_t t3 = sceKernelGetProcessTimeWide();
            for (int k = 0; k < 20000; k++) (void)sceKernelGetProcessTimeWide();
            uint64_t t4 = sceKernelGetProcessTimeWide();
            startup_log("Vita: an LwMutex lock + unlock %.0f ns, a cond signal (none waiting) %.0f ns, an atomic lock + unlock %.0f ns, the clock %.0f ns",
                   (double)(t1 - t0) * 1000.0 / 20000, (double)(t2 - t1) * 1000.0 / 20000, (double)(t3 - t2) * 1000.0 / 20000,
                   (double)(t4 - t3) * 1000.0 / 20000);
        }
        /* the memory system, measured once (the draw queue copies a few MB a frame): memcpy of 4 MB, 8 times */
        uint8_t *a = malloc(4 << 20), *b = malloc(4 << 20);
        if (a && b) {
            memset(a, 1, 4 << 20);
            memset(b, 2, 4 << 20);
            uint64_t t0 = sceKernelGetProcessTimeWide();
            for (int k = 0; k < 8; k++)
                memcpy((k & 1) ? a : b, (k & 1) ? b : a, 4 << 20);
            uint64_t t1 = sceKernelGetProcessTimeWide();
            volatile uint32_t sum = 0;
            for (int k = 0; k < (4 << 20); k += 64)
                sum += a[k];
            uint64_t t2 = sceKernelGetProcessTimeWide();
            /* a NEON copy (64 bytes a step, prefetching ahead) and the DMA engine, for comparison */
            uint64_t t3 = sceKernelGetProcessTimeWide();
            for (int k = 0; k < 8; k++) {
                const uint8_t *src = (k & 1) ? b : a;
                uint8_t *dst = (k & 1) ? a : b;
                for (int o = 0; o < (4 << 20); o += 64) {
                    __builtin_prefetch(src + o + 512);
                    /* (four single loads: clang 18 gives vld1q_u8_x4 a 32-byte alignment hint, which faults on
                       malloc's 8-byte aligned memory: the clang build died here at its start) */
                    uint8x16_t v0 = vld1q_u8(src + o), v1 = vld1q_u8(src + o + 16);
                    uint8x16_t v2 = vld1q_u8(src + o + 32), v3 = vld1q_u8(src + o + 48);
                    vst1q_u8(dst + o, v0);
                    vst1q_u8(dst + o + 16, v1);
                    vst1q_u8(dst + o + 32, v2);
                    vst1q_u8(dst + o + 48, v3);
                }
            }
            uint64_t t4 = sceKernelGetProcessTimeWide();
            for (int k = 0; k < 8; k++)
                sceDmacMemcpy((k & 1) ? a : b, (k & 1) ? b : a, 4 << 20);
            uint64_t t5 = sceKernelGetProcessTimeWide();
            rt_log("Vita: memcpy %.0f MB/s, NEON copy %.0f MB/s, DMA copy %.0f MB/s, reading %.0f MB/s", 32.0 / ((double)(t1 - t0) / 1e6),
                   32.0 / ((double)(t4 - t3) / 1e6), 32.0 / ((double)(t5 - t4) / 1e6), 4.0 / ((double)(t2 - t1) / 1e6 + 1e-9));
            snprintf(s_startup + strlen(s_startup), sizeof s_startup - strlen(s_startup),
                     "Vita: memcpy %.0f MB/s, NEON copy %.0f MB/s, DMA copy %.0f MB/s, reading %.0f MB/s\n", 32.0 / ((double)(t1 - t0) / 1e6),
                     32.0 / ((double)(t4 - t3) / 1e6), 32.0 / ((double)(t5 - t4) / 1e6), 4.0 / ((double)(t2 - t1) / 1e6 + 1e-9));
        }
        /* (build 120's TLB benchmark, r120a: a read a page apart over 32 MB 337 ns in the heap, 352 in a user block, 328
           in a physically contiguous one, against 142-173 a line apart: no bigger pages to be had; taken out) */
        {   /* the clock's own cost (the draw thread reads it for its timings) */
            uint64_t c0 = sceKernelGetProcessTimeWide(), c1 = c0;
            for (int k = 0; k < 10000; k++)
                c1 = sceKernelGetProcessTimeWide();
            SceUInt32 l0 = sceKernelGetProcessTimeLow(), l1 = l0;
            for (int k = 0; k < 10000; k++)
                l1 = sceKernelGetProcessTimeLow();
            startup_log("Vita: the clock costs %.2f us a read (sceKernelGetProcessTimeWide), %.2f (Low)", (double)(c1 - c0) / 10000.0,
                        (double)(l1 - l0) / 10000.0);
        }
        free(a);
        free(b);
    }
    {
        /* the sizes the draw and GS threads work in: a 256 KB ring that stays in the 2 MB second-level cache
           (written with 16-byte stores, without and with a prefetch for writing ahead, read back), and memory
           the CPU does not cache (vitaGL's, where the vertex arena is), written and read */
        uint8_t *r = memalign(64, 256 << 10);
        SceUID ub = sceKernelAllocMemBlock("iw_bench_nc", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 1 << 20, NULL);
        uint8_t *u = NULL;
        if (ub >= 0) sceKernelGetMemBlockBase(ub, (void **)&u);
        if (r && u) {
            float32x4_t v0 = vdupq_n_f32(1.0f);
            memset(r, 0, 256 << 10);
            uint64_t t0 = sceKernelGetProcessTimeWide();
            for (int k = 0; k < 16; k++)
                for (int o = 0; o < (256 << 10); o += 16)
                    vst1q_f32((float *)(r + o), v0);
            uint64_t t1 = sceKernelGetProcessTimeWide();
            for (int k = 0; k < 16; k++)
                for (int o = 0; o < (256 << 10); o += 16) {
                    if (!(o & 31)) __builtin_prefetch(r + ((o + 1024) & ((256 << 10) - 1)), 1);
                    vst1q_f32((float *)(r + o), v0);
                }
            uint64_t t2 = sceKernelGetProcessTimeWide();
            float32x4_t acc = vdupq_n_f32(0.0f);
            for (int k = 0; k < 16; k++)
                for (int o = 0; o < (256 << 10); o += 16)
                    acc = vaddq_f32(acc, vld1q_f32((const float *)(r + o)));
            uint64_t t3 = sceKernelGetProcessTimeWide();
            for (int k = 0; k < 4; k++)
                for (int o = 0; o < (1 << 20); o += 16)
                    vst1q_f32((float *)(u + o), v0);
            uint64_t t4 = sceKernelGetProcessTimeWide();
            for (int o = 0; o < (1 << 20); o += 16)
                acc = vaddq_f32(acc, vld1q_f32((const float *)(u + o)));
            uint64_t t5 = sceKernelGetProcessTimeWide();
            /* a vertex transform in the first-level cache: four vertices by a 4x4 matrix, the HV path's arithmetic */
            float32x4_t m0 = vdupq_n_f32(0.5f), m1 = vdupq_n_f32(0.25f), m2 = vdupq_n_f32(0.125f), m3 = vdupq_n_f32(2.0f);
            float *vb = (float *)r;
            uint64_t t6 = sceKernelGetProcessTimeWide();
            for (int k = 0; k < 4000; k++)
                for (int o = 0; o < 64; o++) {
                    float32x4x4_t q = vld4q_f32(vb + o * 16);
                    float32x4_t x = vmulq_f32(q.val[0], m0);
                    x = vmlaq_f32(x, q.val[1], m1); x = vmlaq_f32(x, q.val[2], m2); x = vmlaq_f32(x, q.val[3], m3);
                    float32x4_t y = vmulq_f32(q.val[0], m1);
                    y = vmlaq_f32(y, q.val[1], m2); y = vmlaq_f32(y, q.val[2], m3); y = vmlaq_f32(y, q.val[3], m0);
                    float32x4_t z = vmulq_f32(q.val[0], m2);
                    z = vmlaq_f32(z, q.val[1], m3); z = vmlaq_f32(z, q.val[2], m0); z = vmlaq_f32(z, q.val[3], m1);
                    float32x4_t w = vmulq_f32(q.val[0], m3);
                    w = vmlaq_f32(w, q.val[1], m0); w = vmlaq_f32(w, q.val[2], m1); w = vmlaq_f32(w, q.val[3], m2);
                    float32x4x4_t o4 = {{x, y, z, w}};
                    vst4q_f32(vb + 1024 + o * 16, o4);
                }
            uint64_t t7 = sceKernelGetProcessTimeWide();
            volatile float keep = vgetq_lane_f32(acc, 0) + vb[1024];
            (void)keep;
            double ns_v = (double)(t7 - t6) * 1000.0 / (4000.0 * 64 * 4);
            startup_log("Vita: 256 KB in the L2: written %.0f MB/s (%.0f with a prefetch ahead), read %.0f MB/s; uncached memory: written %.0f MB/s, read %.0f MB/s; a vertex transform %.1f ns (%.0f cycles at 444 MHz)",
                   4.0 / ((double)(t1 - t0) / 1e6), 4.0 / ((double)(t2 - t1) / 1e6), 4.0 / ((double)(t3 - t2) / 1e6),
                   4.0 / ((double)(t4 - t3) / 1e6), 1.0 / ((double)(t5 - t4) / 1e6 + 1e-9), ns_v, ns_v * 0.444);
        }
        free(r);
        if (ub >= 0) sceKernelFreeMemBlock(ub);
    }
    copy_bench();
#endif
    plat_copy_init();
}

/* ------------------------------------------------------------------ buttons (SCE_PAD constants, pressed = 1) */

extern int pad_dm_field(void);
extern int ux_touch_front(void);   /* (ux.c: Vita Settings > L2 / R2) */
uint32_t pad_script_buttons(void);
uint32_t plat_pad_buttons(void) {
    SceCtrlData d;
    memset(&d, 0, sizeof d);
    sceCtrlPeekBufferPositive(0, &d, 1);
    uint32_t b = 0, v = d.buttons;
    if (v & SCE_CTRL_SELECT) b |= 0x0100;
    if (v & SCE_CTRL_START) b |= 0x0800;
    if (v & SCE_CTRL_UP) b |= 0x1000;
    if (v & SCE_CTRL_RIGHT) b |= 0x2000;
    if (v & SCE_CTRL_DOWN) b |= 0x4000;
    if (v & SCE_CTRL_LEFT) b |= 0x8000;
    if (v & SCE_CTRL_LTRIGGER) b |= 0x0004;   /* L1 */
    if (v & SCE_CTRL_RTRIGGER) b |= 0x0008;   /* R1 */
    if (v & SCE_CTRL_TRIANGLE) b |= 0x0010;
    if (v & SCE_CTRL_CIRCLE) b |= 0x0020;
    if (v & SCE_CTRL_CROSS) b |= 0x0040;
    if (v & SCE_CTRL_SQUARE) b |= 0x0080;
    {   /* the Vita has no L2 / R2: the rear touch pad's left half is L2, its right half R2 (as the BT3 port); build 258
           (players: the rear pad pressed by accident): Vita Settings > L2 / R2 > Front touch, the screen's halves instead
           (both pads: x 0..1919) */
        SceTouchData t;
        memset(&t, 0, sizeof t);
        if (sceTouchPeek(ux_touch_front() ? SCE_TOUCH_PORT_FRONT : SCE_TOUCH_PORT_BACK, &t, 1) > 0)
            for (unsigned i = 0; i < t.reportNum && i < 6; i++)
                b |= t.report[i].x < 960 ? 0x0001u : 0x0002u;
    }
    {   /* Dragon Mission's third-person fields (pad.c pad_dm_field): L / R and the rear pad trade places, the field's
           L2 / R2 on the shoulder buttons, its L1 / R1 on the rear pad's halves. IW_DM_SHOULDERS=0 (env.txt): not */
        static int on = -1;
        if (on < 0)
            on = !(getenv("IW_DM_SHOULDERS") && atoi(getenv("IW_DM_SHOULDERS")) == 0);
        if (on && (b & 0xFu) && pad_dm_field())
            b = (b & ~0xFu) | ((b & 0xCu) >> 2) | ((b & 0x3u) << 2);
    }
    /* hold START + SELECT: quit */
    if ((v & SCE_CTRL_START) && (v & SCE_CTRL_SELECT) && (v & SCE_CTRL_LTRIGGER)) {
        rt_log("quit (START + SELECT + L)");
        sceKernelExitProcess(0);
    }
    return b | pad_script_buttons();   /* (env.txt: IW_PAD_SCRIPT / IW_PAD_CMD / IW_PAD_AUTO, for unattended tests) */
}

void plat_pad_sticks(uint8_t out[4]) {
    SceCtrlData d;
    memset(&d, 0, sizeof d);
    sceCtrlPeekBufferPositive(0, &d, 1);
    out[0] = d.rx;
    out[1] = d.ry;
    out[2] = d.lx;
    out[3] = d.ly;
}

void *plat_alloc_ram(size_t size) { return memalign(64, size); }

void *plat_file_open(const char *path) {
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0)
        return NULL;
    SceUID *p = malloc(sizeof *p);
    *p = fd;
    return p;
}
long plat_file_pread(void *f, void *buf, size_t n, uint64_t off) { return sceIoPread(*(SceUID *)f, buf, n, (SceOff)off); }
int plat_list_dir(const char *dir, int (*cb)(const char *name, uint64_t size, int is_dir, void *u), void *u) {
    SceUID d = sceIoDopen(dir);
    if (d < 0)
        return -1;
    SceIoDirent e;
    memset(&e, 0, sizeof e);
    while (sceIoDread(d, &e) > 0) {
        if (cb(e.d_name, (uint64_t)e.d_stat.st_size, SCE_S_ISDIR(e.d_stat.st_mode), u))
            break;
        memset(&e, 0, sizeof e);
    }
    sceIoDclose(d);
    return 0;
}
void plat_file_close(void *f) {
    sceIoClose(*(SceUID *)f);
    free(f);
}

int iw_main(int argc, char **argv);
static int s_argc;
static char **s_argv;
static void game_main(void *arg) {
    (void)arg;
    iw_main(s_argc, s_argv);
    sceKernelExitProcess(0);
}
/* the game runs on a thread of its own made on core 2 (the main thread's core cannot be chosen) */
int main(int argc, char **argv) {
    s_argc = argc;
    s_argv = argv;
    PlatThread *t = plat_thread_create("game", game_main, NULL, 2048, 0);
    sceKernelWaitThreadEnd(t->id, NULL, NULL);
    sceKernelExitProcess(0);
    return 0;
}

/* ------------------------------------------------------------------------------------------------ sound */
static int s_audio_port = -1;

int plat_audio_open(int rate, int grain) {
    s_audio_port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, grain, rate, SCE_AUDIO_OUT_MODE_STEREO);
    if (s_audio_port < 0) {
        rt_log("audio: sceAudioOutOpenPort failed (%08x)", s_audio_port);
        return -1;
    }
    int vol[2] = {SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB};
    sceAudioOutSetVolume(s_audio_port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vol);
    return 0;
}

void plat_audio_output(const int16_t *frames) {
    sceAudioOutOutput(s_audio_port, frames);
}

/* ---- IW_MEMSTATS=1: memcpy / memset / memmove calls counted by call site (the linker sends every call here,
   -Wl,--wrap): which code copies how much, as the profiler only sees the time inside SceLibKernel's copy. Every
   10 s the log has the sites with the most bytes and the most calls, as addresses in the ELF (iw-vita-N.elf: the
   load base taken off). Off: one test of a flag a call. ---- */
void *__real_memcpy(void *d, const void *s, size_t n);
void *__real_memset(void *d, int c, size_t n);
void *__real_memmove(void *d, const void *s, size_t n);
static int s_ms_on = -1;
#define MS_N 2048
static struct { uintptr_t ra; uint32_t kind, calls, small; uint64_t bytes; } s_ms[MS_N];
static void ms_count(uintptr_t ra, uint32_t kind, size_t n) {
    uint32_t h = (uint32_t)((ra >> 1) * 2654435761u) >> 21;   /* 11 bits */
    for (int k = 0; k < 16; k++) {
        uint32_t i = (h + (uint32_t)k) & (MS_N - 1);
        uintptr_t cur = s_ms[i].ra;
        if (cur == 0) {
            uintptr_t z = 0;
            if (!__atomic_compare_exchange_n(&s_ms[i].ra, &z, ra, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) && z != ra)
                continue;
            s_ms[i].kind = kind;
            cur = ra;
        }
        if (cur == ra) {
            s_ms[i].calls++;
            s_ms[i].bytes += n;
            if (n <= 64) s_ms[i].small++;
            return;
        }
    }
}
static int ms_on(void) {
    if (__builtin_expect(s_ms_on < 0, 0)) {
        const char *e = getenv("IW_MEMSTATS");
        s_ms_on = e && atoi(e) != 0;
    }
    return s_ms_on;
}
/* (small ones here: the library's copy is reached through a veneer and an import stub and sorts by size first, some
   tens of cycles before a byte moves, and the game's queue entries, the GS's draws and the VU1 kicks make a hundred
   thousand copies a second of 64 bytes or fewer) */
/* (their byte loops must stay loops: made into memcpy / memset calls, which the linker sends back here, they called
   themselves for ever: the clang build hung at its start) */
#ifdef __clang__
#define IW_NO_IDIOM __attribute__((no_builtin("memcpy", "memset", "memmove")))
#else
#define IW_NO_IDIOM __attribute__((optimize("no-tree-loop-distribute-patterns")))
#endif
IW_NO_IDIOM
void *__wrap_memcpy(void *d, const void *s, size_t n) {
    if (__builtin_expect(s_ms_on > 0, 0)) ms_count((uintptr_t)__builtin_return_address(0), 0, n);
    if (n <= 64) {
        uint8_t *dd = (uint8_t *)d;
        const uint8_t *ss = (const uint8_t *)s;
        for (; n >= 16; n -= 16, dd += 16, ss += 16)
            vst1q_u8(dd, vld1q_u8(ss));
        if (n >= 8) {
            vst1_u8(dd, vld1_u8(ss));
            dd += 8;
            ss += 8;
            n -= 8;
        }
        for (; n; n--)
            *dd++ = *ss++;
        return d;
    }
    return __real_memcpy(d, s, n);
}
IW_NO_IDIOM
void *__wrap_memset(void *d, int c, size_t n) {
    if (__builtin_expect(s_ms_on > 0, 0)) ms_count((uintptr_t)__builtin_return_address(0), 1, n);
    if (n <= 64) {
        uint8_t *dd = (uint8_t *)d;
        uint8x16_t v = vdupq_n_u8((uint8_t)c);
        for (; n >= 16; n -= 16, dd += 16)
            vst1q_u8(dd, v);
        for (; n; n--)
            *dd++ = (uint8_t)c;
        return d;
    }
    return __real_memset(d, c, n);
}
void *__wrap_memmove(void *d, const void *s, size_t n) {
    if (__builtin_expect(s_ms_on > 0, 0)) ms_count((uintptr_t)__builtin_return_address(0), 2, n);
    return __real_memmove(d, s, n);
}
extern int main(int, char **);
void plat_memstats_report(void) {   /* (kernel.c's perf report, every 5 s: logs every other time) */
    static unsigned n;
    if (!ms_on() || n++ % 2)
        return;
    uintptr_t base = (uintptr_t)&main;   /* (where main is: the sites' ELF addresses are theirs minus this plus main's there) */
    int idx[MS_N], m = 0;
    uint64_t tot = 0, totc = 0;
    for (int i = 0; i < MS_N; i++)
        if (s_ms[i].ra && s_ms[i].calls) { idx[m++] = i; tot += s_ms[i].bytes; totc += s_ms[i].calls; }
    /* the 16 with the most bytes, then the 8 with the most calls */
    char line[1400];
    int o = snprintf(line, sizeof line, "memstats: main %08x, %llu KB in %llu calls (10 s):", (unsigned)base,
                     (unsigned long long)(tot >> 10), (unsigned long long)totc);
    for (int pass = 0; pass < 2; pass++) {
        for (int k = 0; k < (pass ? 8 : 16) && k < m; k++) {
            int best = k;
            for (int j = k + 1; j < m; j++) {
                uint64_t a = pass ? s_ms[idx[j]].calls : s_ms[idx[j]].bytes, b = pass ? s_ms[idx[best]].calls : s_ms[idx[best]].bytes;
                if (a > b) best = j;
            }
            int t = idx[k]; idx[k] = idx[best]; idx[best] = t;
            const typeof(s_ms[0]) *e = &s_ms[idx[k]];
            if (o < (int)sizeof line - 80)
                o += snprintf(line + o, sizeof line - o, " %c%08x %lluK/%u(%u)", "cso"[e->kind], (unsigned)e->ra,
                              (unsigned long long)(e->bytes >> 10), e->calls, e->small);
        }
        rt_log("%s", line);
        o = snprintf(line, sizeof line, "memstats: by calls:");
    }
    memset(s_ms, 0, sizeof s_ms);
}
