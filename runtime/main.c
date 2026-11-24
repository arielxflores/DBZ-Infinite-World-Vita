/* Start-up: memory, the game's executable, logging, the function table, and the first guest thread. */
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "rt.h"
#include "target.h"   /* generated: which executable the code was recompiled from */
#include "pc_debug.h"
#if defined(IW_PC_DEBUG) || defined(IW_DQPLAY_BUILD)
#include <stdio.h>
#include <unistd.h>
#endif

uint8_t *g_ram;
uint8_t g_spr[0x4000] __attribute__((aligned(64)));
uint8_t g_vu0mem[0x1000], g_vu0code[0x1000], g_vu1mem[0x4000], g_vu1code[0x4000];
int g_log_level = 1;

/* ------------------------------------------------------------------------------------------------ log */

static PlatMutex *s_log_mutex;

void rt_logv(const char *fmt, va_list ap) {
    char buf[1024];
    int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    if (n < 0)
        return;
    if (n > (int)sizeof(buf) - 2)
        n = sizeof(buf) - 2;
    if (n == 0 || buf[n - 1] != '\n')
        buf[n++] = '\n';
    if (s_log_mutex)
        plat_mutex_lock(s_log_mutex);
    plat_log_write(buf, (size_t)n);
    if (s_log_mutex)
        plat_mutex_unlock(s_log_mutex);
}

void rt_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    rt_logv(fmt, ap);
    va_end(ap);
}

void rt_fatal(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    rt_log("FATAL:");
    rt_logv(fmt, ap);
    va_end(ap);
    {
        void plat_log_flush(void);
        plat_log_flush();
    }
    plat_present_text();
    plat_sleep_us(3000000);
    exit(1);
}

#define ONCE_MAX 512
static uint32_t s_once_hash[ONCE_MAX];
static int s_once_n;

int rt_log_once(const char *key, const char *fmt, ...) {
    uint32_t h = 2166136261u;
    for (const char *p = key; *p; p++)
        h = (h ^ (uint8_t)*p) * 16777619u;
    for (int i = 0; i < s_once_n; i++)
        if (s_once_hash[i] == h)
            return 0;
    if (s_once_n < ONCE_MAX)
        s_once_hash[s_once_n++] = h;
    va_list ap;
    va_start(ap, fmt);
    rt_logv(fmt, ap);
    va_end(ap);
    return 1;
}

/* ------------------------------------------------------------------------------------------------ guest memory helpers */

uint8_t *gptr(uint32_t a) {
    if (a < IW_RAM_SIZE)
        return g_ram + a;
    uint32_t seg = a >> 28;
    if (seg == 2 || seg == 3 || seg == 8 || seg == 9 || seg == 0xA || seg == 0xB) {
        uint32_t o = a & 0x0FFFFFFF;
        if (o < IW_RAM_SIZE)
            return g_ram + o;
    }
    if ((a & 0xFFFFC000u) == 0x70000000u) {
        spr_touch();
        return g_spr + (a & 0x3FFF);
    }
    return NULL;
}

const char *gstr(uint32_t a) {
    uint8_t *p = gptr(a);
    return p ? (const char *)p : NULL;
}

uint32_t g_r32(uint32_t a) {
    uint8_t *p = gptr(a);
    if (!p)
        return io_r32(a);
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

void g_w32(uint32_t a, uint32_t v) {
    uint8_t *p = gptr(a);
    if (!p) {
        io_w32(a, v);
        return;
    }
    memcpy(p, &v, 4);
}

int rt_strncpy_from_guest(char *dst, uint32_t src, int n) {
    int i = 0;
    for (; i < n - 1; i++) {
        uint8_t *p = gptr(src + i);
        if (!p || !*p)
            break;
        dst[i] = (char)*p;
    }
    dst[i] = 0;
    return i;
}

/* ------------------------------------------------------------------------------------------------ function table */

extern const uint32_t iw_fn_count;
extern const uint32_t iw_fn_addr[];
extern const GuestFn iw_fn_ptr[];
extern const char *const iw_fn_name[];

#define TEXT_LO 0x00100000u
#define TEXT_HI IW_TEXT_HI
static GuestFn *s_direct;   /* (addr - TEXT_LO) / 4 -> function */

static int fn_index(uint32_t a) {
    int lo = 0, hi = (int)iw_fn_count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (iw_fn_addr[mid] == a)
            return mid;
        if (iw_fn_addr[mid] < a)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return -1;
}

static void fn_table_init(void) {
    s_direct = calloc((TEXT_HI - TEXT_LO) / 4, sizeof(GuestFn));
    for (uint32_t i = 0; i < iw_fn_count; i++) {
        uint32_t a = iw_fn_addr[i];
        if (a >= TEXT_LO && a < TEXT_HI)
            s_direct[(a - TEXT_LO) / 4] = iw_fn_ptr[i];
    }
}

GuestFn guest_fn(uint32_t a) {
    if (a >= TEXT_LO && a < TEXT_HI && !(a & 3))
        return s_direct[(a - TEXT_LO) / 4];
    return NULL;
}

const char *guest_fn_name(uint32_t a) {
    int lo = 0, hi = (int)iw_fn_count - 1, best = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (iw_fn_addr[mid] <= a) {
            best = mid;
            lo = mid + 1;
        } else
            hi = mid - 1;
    }
    return best >= 0 ? iw_fn_name[best] : "?";
}

void iw_call(CPU *c, uint8_t *m, uint32_t target, uint32_t from) {
    GuestFn f = guest_fn(target);
    if (IW_LIKELY(f != NULL)) {
        if (IW_UNLIKELY(from == 0x14023cu)) {   /* (0x140200: the game's task list, tasks.c) */
            extern void task_call(CPU *c, uint8_t *m, uint32_t target, GuestFn f);
            task_call(c, m, target, f);
            return;
        }
        f(c, m);
        return;
    }
    char key[32];
    snprintf(key, sizeof key, "call%08x", target);
    if (rt_log_once(key, "indirect call/jump to %08x (from %08x in %s): no recompiled code there", target, from,
                    guest_fn_name(from)))
        rt_log("  registers: a0 %08x a1 %08x a2 %08x a3 %08x v0 %08x v1 %08x ra %08x sp %08x", c->r[4].w[0], c->r[5].w[0],
               c->r[6].w[0], c->r[7].w[0], c->r[2].w[0], c->r[3].w[0], c->r[31].w[0], c->r[29].w[0]);
    set_ret(c, 0);
}

uint32_t guest_call(CPU *c, uint32_t fn, int nargs, const uint32_t *args) {
    static const int argreg[8] = {4, 5, 6, 7, 8, 9, 10, 11};
    for (int i = 0; i < nargs && i < 8; i++) {
        c->r[argreg[i]].w[0] = args[i];
        c->r[argreg[i]].w[1] = (uint32_t)((int32_t)args[i] >> 31);
    }
    c->r[31].d[0] = 0;
    GuestFn f = guest_fn(fn);
    if (!f) {
        rt_log("guest_call: no function at %08x", fn);
        return 0;
    }
    f(c, g_ram);
    return c->r[2].w[0];
}

/* ------------------------------------------------------------------------------------------------ the executable */

static int load_elf_image(const uint8_t *elf, size_t size, uint32_t *entry) {
    if (size < 52 || memcmp(elf, "\177ELF", 4) != 0)
        return -1;
    uint32_t phoff, e_entry;
    uint16_t phnum, phentsize;
    memcpy(&e_entry, elf + 24, 4);
    memcpy(&phoff, elf + 28, 4);
    memcpy(&phentsize, elf + 42, 2);
    memcpy(&phnum, elf + 44, 2);
    for (int i = 0; i < phnum; i++) {
        const uint8_t *ph = elf + phoff + (size_t)i * phentsize;
        uint32_t type, off, vaddr, filesz, memsz;
        memcpy(&type, ph, 4);
        memcpy(&off, ph + 4, 4);
        memcpy(&vaddr, ph + 8, 4);
        memcpy(&filesz, ph + 16, 4);
        memcpy(&memsz, ph + 20, 4);
        if (type != 1 || vaddr >= IW_RAM_SIZE)
            continue;
        if (off + (size_t)filesz <= size)
            memcpy(g_ram + vaddr, elf + off, filesz);
        if (memsz > filesz)
            memset(g_ram + vaddr + filesz, 0, memsz - filesz);
        rt_log("ELF: segment %08x size %x (file %x)", vaddr, memsz, filesz);
        {   /* (gs.c: where the executable's own data lies, its packet templates among it) */
            extern uint32_t g_elf_lo, g_elf_hi;
            if (memsz && (!g_elf_hi || vaddr < g_elf_lo)) g_elf_lo = vaddr;
            if (vaddr + memsz > g_elf_hi) g_elf_hi = vaddr + memsz;
        }
    }
    *entry = e_entry;
    return 0;
}

static uint8_t *read_file(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)n);
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) {
        free(b);
        b = NULL;
    }
    fclose(f);
    *size = (size_t)n;
    return b;
}

#define BOOT_ELF IW_BOOT_ELF

/* a folder's entries into the log; the first .iso in it that is an ISO 9660 image becomes the disc */
typedef struct { const char *dir; char found[64][160]; int n; } DiscSearch;
static int disc_entry(const char *name, uint64_t size, int is_dir, void *u) {
    DiscSearch *s = u;
    rt_log("  %s/%s%s (%llu bytes)", s->dir, name, is_dir ? "/" : "", (unsigned long long)size);
    size_t l = strlen(name);
    if (!is_dir && l > 4 && s->n < 64 && (!strcasecmp(name + l - 4, ".iso") || !strcasecmp(name + l - 4, ".bin")))
        snprintf(s->found[s->n++], sizeof s->found[0], "%s", name);
    return 0;
}
static int disc_search(const char *dir) {
    static DiscSearch s;
    s.dir = dir;
    s.n = 0;
    if (plat_list_dir(dir, disc_entry, &s) < 0) {
        rt_log("  (%s cannot be read)", dir);
        return 0;
    }
    for (int i = 0; i < s.n; i++) {
        char p[256];
        snprintf(p, sizeof p, "%s%s%s", dir, dir[strlen(dir) - 1] == ':' ? "" : "/", s.found[i]);
        if (cd_open_image(p) == 0)
            return 1;
        rt_log("  %s: not usable", p);
    }
    return 0;
}

int iw_main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    plat_init();
    s_log_mutex = plat_mutex_create();
    const char *lvl = getenv("IW_LOG");
    if (lvl)
        g_log_level = atoi(lvl);
    rt_log("=== Infinite World (recompiled) new run ===");
    {
        void plat_startup_report(void);
        plat_startup_report();
    }
    g_ram = plat_alloc_ram(IW_RAM_SIZE);
    if (!g_ram)
        rt_fatal("cannot allocate 32 MB of main memory");
    memset(g_ram, 0, IW_RAM_SIZE);
    fn_table_init();
    rt_log("%u recompiled functions", iw_fn_count);

    char path[512];
    /* the disc image: <data>/disc.iso */
    snprintf(path, sizeof path, "%s/disc.iso", plat_data_dir());
    int have_disc = cd_open_image(path) == 0;
    if (!have_disc) {
        /* not there under that name: what the folders hold, and any .iso in them */
        static const char *dirs[] = {NULL,
#ifdef PLATFORM_VITA
                                     "ux0:data", "ux0:", "ux0:iso",
#endif
        };
        dirs[0] = plat_data_dir();
        rt_log("no disc image at %s", path);
        for (size_t i = 0; i < sizeof dirs / sizeof dirs[0] && !have_disc; i++)
            have_disc = disc_search(dirs[i]);
        if (!have_disc)
            rt_log("no disc image found: the game will stop at its first disc read");
    }

    uint8_t *elf = NULL;
    size_t elf_size = 0;
    uint32_t lsn, fsize;
    if (have_disc && cd_find_file("\\" BOOT_ELF ";1", &lsn, &fsize) == 0) {
        elf = malloc((fsize + 2047) & ~2047u);
        if (cd_read_sectors(lsn, (fsize + 2047) / 2048, elf) != 0) {
            free(elf);
            elf = NULL;
        }
        elf_size = fsize;
        if (elf)
            rt_log("executable read from the disc (%u bytes)", fsize);
    }
    if (!elf) {
        snprintf(path, sizeof path, "%s/" BOOT_ELF, plat_data_dir());
        elf = read_file(path, &elf_size);
        if (elf)
            rt_log("executable read from %s", path);
    }
    if (!elf)
        rt_fatal("cannot find the game's executable (" BOOT_ELF ") on a disc image or in %s", plat_data_dir());
    uint32_t entry = 0;
    if (load_elf_image(elf, elf_size, &entry) != 0)
        rt_fatal("the executable is not an ELF file");
    free(elf);
    /* the recompiled code is for this exact executable: check a few words of it */
    static const uint32_t check[][2] = {{0x00100008, 0x70000c28}, {0x001001c8, 0x0000000c}, {IW_CHECK_ADDR, IW_CHECK_WORD}};
    for (int i = 0; i < 3; i++)
        if (g_r32(check[i][0]) != check[i][1])
            rt_fatal("this is not the executable the code was recompiled from (word at %08x)", check[i][0]);

    hw_init();
    ipu_init();
    gs_init();
    iop_init();
#ifndef PLATFORM_VITA
    if (getenv("IW_SELFTEST")) {
        void selftest_run(void);
        selftest_run();
        return 0;
    }
#if defined(IW_PC_DEBUG) || defined(IW_DQPLAY_BUILD)
    if (getenv("IW_DQPLAY")) {   /* (gs.c: the draw thread's recorded work replayed, instead of the game) */
        int gs_dqplay(void);
        int r = gs_dqplay();
        fflush(NULL);
        _exit(r);
    }
#endif
#endif
    audio_init();
    kernel_init();
    rt_log("entry %08x", entry);
    kernel_start_main(entry);
    return 0;
}
