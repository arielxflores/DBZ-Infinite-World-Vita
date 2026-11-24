/* The disc: an ISO 9660 image (2048-byte sectors), with path lookup. */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"

static void *s_iso;
static PlatMutex *s_lock;
static char s_iso_path[512];   /* (to open it again: cd_read_sectors) */
static uint32_t s_root_lsn, s_root_size;

volatile uint32_t g_cd_reads, g_cd_sectors;   /* (the perf report's disc line) */
volatile uint64_t g_cd_us, g_cd_max_us;
int cd_read_sectors(uint32_t lsn, uint32_t count, void *dst) {
    if (!s_iso)
        return -1;
    {   /* (build 206: into main memory, once the draw thread is done with what is there: gs.c gs_ram_will_write) */
        extern uint8_t *g_ram;
        void gs_ram_will_write(uint32_t off, uint32_t bytes);
        const uint8_t *d = (const uint8_t *)dst;
        if (g_ram && d >= g_ram && d < g_ram + IW_RAM_SIZE)
            gs_ram_will_write((uint32_t)(d - g_ram), count * 2048u);
    }
    plat_mutex_lock(s_lock);
    uint64_t t0 = rt_now_us();
    int ok = plat_file_pread(s_iso, dst, (size_t)count * 2048, (uint64_t)lsn * 2048) == (long)count * 2048;
    /* A read that fails (the Vita back from its sleep with the memory card's files not ready yet, as the BT3 port
       found with its archive): the image opened again and the read tried again, three times, a quarter of a
       second apart, before the game is told */
    for (int k = 0; !ok && k < 3 && s_iso_path[0]; k++) {
        rt_log("disc: read of %u sectors at %u failed: the image opened again (%d)", count, lsn, k + 1);
        plat_sleep_us(250000);
        void *f = plat_file_open(s_iso_path);
        if (f) {
            plat_file_close(s_iso);
            s_iso = f;
        }
        ok = plat_file_pread(s_iso, dst, (size_t)count * 2048, (uint64_t)lsn * 2048) == (long)count * 2048;
    }
    uint64_t dt = rt_now_us() - t0;
    g_cd_reads++;
    g_cd_sectors += count;
    g_cd_us += dt;
    if (dt > g_cd_max_us) g_cd_max_us = dt;
    plat_mutex_unlock(s_lock);
    {   /* (gs.c's mirror: what it took for pictures' bytes there is the disc's new bytes now) */
        extern uint8_t *g_ram;
        void gs_imgset_forget(uint32_t off, uint32_t bytes);
        const uint8_t *d = (const uint8_t *)dst;
        if (g_ram && d >= g_ram && d < g_ram + IW_RAM_SIZE)
            gs_imgset_forget((uint32_t)(d - g_ram), count * 2048u);
    }
    if (!ok) {
        rt_log("disc: read of %u sectors at %u failed", count, lsn);
        return -1;
    }
    return 0;
}

int cd_open_image(const char *path) {
    s_iso = plat_file_open(path);
    if (!s_iso)
        return -1;
    s_lock = plat_mutex_create();
    s_iso_path[0] = 0;   /* (no retries while it is being checked: set once it is an ISO image)*/
    uint8_t pvd[2048];
    if (cd_read_sectors(16, 1, pvd) != 0 || memcmp(pvd + 1, "CD001", 5) != 0) {
        rt_log("disc: %s is not an ISO 9660 image", path);
        plat_file_close(s_iso);
        s_iso = NULL;
        return -1;
    }
    const uint8_t *root = pvd + 156;
    memcpy(&s_root_lsn, root + 2, 4);
    memcpy(&s_root_size, root + 10, 4);
    char vol[33];
    memcpy(vol, pvd + 40, 32);
    vol[32] = 0;
    rt_log("disc: %s, volume \"%s\"", path, vol);
    snprintf(s_iso_path, sizeof s_iso_path, "%s", path);
    return 0;
}

/* find one name in a directory */
static int dir_find(uint32_t lsn, uint32_t size, const char *name, uint32_t *out_lsn, uint32_t *out_size, int *is_dir) {
    uint8_t *buf = malloc((size + 2047) & ~2047u);
    if (!buf || cd_read_sectors(lsn, (size + 2047) / 2048, buf) != 0) {
        free(buf);
        return -1;
    }
    size_t nlen = strlen(name);
    uint32_t pos = 0;
    while (pos < size) {
        uint8_t len = buf[pos];
        if (len == 0) {
            pos = (pos + 2048) & ~2047u;
            continue;
        }
        uint8_t flen = buf[pos + 32];
        const char *fname = (const char *)buf + pos + 33;
        size_t cmp = flen;
        for (size_t k = 0; k < flen; k++)
            if (fname[k] == ';') {
                cmp = k;
                break;
            }
        if (cmp > 0 && fname[cmp - 1] == '.')
            cmp--;
        if (cmp == nlen) {
            size_t k = 0;
            while (k < nlen && toupper((unsigned char)fname[k]) == toupper((unsigned char)name[k]))
                k++;
            if (k == nlen) {
                memcpy(out_lsn, buf + pos + 2, 4);
                memcpy(out_size, buf + pos + 10, 4);
                *is_dir = (buf[pos + 25] & 2) != 0;
                free(buf);
                return 0;
            }
        }
        pos += len;
    }
    free(buf);
    return -1;
}

int cd_find_file(const char *path, uint32_t *lsn, uint32_t *size) {
    if (!s_iso)
        return -1;
    uint32_t cl = s_root_lsn, cs = s_root_size;
    char part[256];
    const char *p = path;
    while (*p == '\\' || *p == '/')
        p++;
    for (;;) {
        size_t n = 0;
        while (*p && *p != '\\' && *p != '/' && n < sizeof part - 1) {
            if (*p == ';')
                break;
            part[n++] = *p++;
        }
        part[n] = 0;
        while (*p == ';' || isdigit((unsigned char)*p))
            p++;
        int is_dir = 0;
        if (dir_find(cl, cs, part, &cl, &cs, &is_dir) != 0)
            return -1;
        while (*p == '\\' || *p == '/')
            p++;
        if (!*p) {
            *lsn = cl;
            *size = cs;
            return 0;
        }
        if (!is_dir)
            return -1;
    }
}
