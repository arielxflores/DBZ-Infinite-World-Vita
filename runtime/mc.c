/*
 * libmc, high level: memory card 1 is a folder (<data>/mc0), card 2 is absent. Every command finishes at once;
 * sceMcSync hands back its result.
 */
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "rt.h"

#define A0 gpr(c, 4)
#define A1 gpr(c, 5)
#define A2 gpr(c, 6)
#define A3 gpr(c, 7)
#define T0 gpr(c, 8)
#define T1 gpr(c, 9)
#define HLE(name) void name(CPU *restrict c, uint8_t *restrict m)

static int s_cmd, s_result, s_pending;
static FILE *s_fd[16];
static uint32_t s_rd[16], s_wr[16], s_rdn[16], s_wrn[16];   /* bytes read / written, calls (logged at close) */
static char s_cwd[256] = "/";

static void done(CPU *c, int cmd, int result) {
    static const char *nm[20] = {"?", "getinfo", "open", "close", "seek", "read", "write", "?", "?", "?", "flush", "mkdir",
                                 "chdir", "getdir", "setfileinfo", "delete", "format", "unformat", "getentspace", "rename"};
    if (cmd != 1 && cmd != 5 && cmd != 6 && cmd != 4)   /* (getinfo: asked every frame; reads, writes and seeks: their
                                                           totals at close) */
        rt_log("mc: %s -> %d", cmd < 20 ? nm[cmd] : "?", result);
    s_cmd = cmd;
    s_result = result;
    s_pending = 1;
    set_ret(c, 0);
}

/* the card's folder under the data folder: mc0, or IW_MC's (a test run with a card of its own, e.g. empty) */
static const char *mc_dir(void) {
    const char *e = getenv("IW_MC");
    return e && *e ? e : "mc0";
}

static void host_path(char *out, size_t n, const char *name) {
    char p[256];
    if (name[0] == '/')
        snprintf(p, sizeof p, "%s", name);
    else
        snprintf(p, sizeof p, "%s%s%s", s_cwd, s_cwd[strlen(s_cwd) - 1] == '/' ? "" : "/", name);
    snprintf(out, n, "%s/%s%s", plat_data_dir(), mc_dir(), p);
}

static void ensure_root(void) {
    char p[512];
    snprintf(p, sizeof p, "%s/%s", plat_data_dir(), mc_dir());
    mkdir(p, 0777);
}

HLE(hle_sceMcInit) { (void)m; ensure_root(); set_ret(c, 0); }
HLE(hle_sceMcEnd) { (void)m; set_ret(c, 0); }
HLE(hle_sceMcChangeThreadPriority) { (void)m; set_ret(c, 0); }
HLE(hle_sceMcGetSlotMax) { (void)m; set_ret(c, 1); }

/* sceMcGetInfo(port, slot, *type, *free, *format) */
HLE(hle_sceMcGetInfo) {
    (void)m;
    int port = (int)A0;
    if (port != 0) {
        if (A2) g_w32(A2, 0);
        done(c, 1, -10);
        return;
    }
    if (A2) g_w32(A2, 2);       /* PS2 card */
    if (A3) g_w32(A3, 7000);    /* free clusters */
    if (T0) g_w32(T0, 1);       /* formatted */
    done(c, 1, 0);
}

/* sceMcOpen(port, slot, name, mode) */
HLE(hle_sceMcOpen) {
    (void)m;
    char name[256], path[512];
    rt_strncpy_from_guest(name, A2, sizeof name);
    if (A0 != 0) {
        done(c, 2, -10);
        return;
    }
    host_path(path, sizeof path, name);
    int mode = (int)A3;
    int fd = -1;
    for (int i = 0; i < 16; i++)
        if (!s_fd[i]) {
            fd = i;
            break;
        }
    if (fd < 0) {
        done(c, 2, -7);
        return;
    }
    FILE *f = NULL;
    if (mode & 0x200) {   /* create */
        f = fopen(path, "r+b");
        if (!f)
            f = fopen(path, "w+b");
    } else
        f = fopen(path, (mode & 2) ? "r+b" : "rb");
    if (!f) {
        rt_log("mc: open %s (mode %x): no such file", name, mode);
        done(c, 2, -4);
        return;
    }
    s_fd[fd] = f;
    rt_log("mc: open %s (mode %x) -> %d", name, mode, fd);
    done(c, 2, fd);
}

HLE(hle_sceMcClose) {
    (void)m;
    int fd = (int)A0;
    if (fd >= 0 && fd < 16 && s_fd[fd]) {
        rt_log("mc: close %d: %u bytes read in %u, %u written in %u, %ld bytes long", fd, s_rd[fd], s_rdn[fd], s_wr[fd],
               s_wrn[fd], (fseek(s_fd[fd], 0, SEEK_END), ftell(s_fd[fd])));
        s_rd[fd] = s_wr[fd] = s_rdn[fd] = s_wrn[fd] = 0;
        fclose(s_fd[fd]);
        s_fd[fd] = NULL;
        done(c, 3, 0);
    } else
        done(c, 3, -4);
}

HLE(hle_sceMcSeek) {
    (void)m;
    int fd = (int)A0;
    if (fd < 0 || fd >= 16 || !s_fd[fd]) {
        done(c, 4, -4);
        return;
    }
    fseek(s_fd[fd], (int32_t)A1, (int)A2);
    done(c, 4, (int)ftell(s_fd[fd]));
}

HLE(hle_sceMcRead) {
    (void)m;
    int fd = (int)A0;
    uint8_t *p = gptr(A1);
    if (fd < 0 || fd >= 16 || !s_fd[fd] || !p) {
        done(c, 5, -4);
        return;
    }
    int n = (int)fread(p, 1, A2, s_fd[fd]);
    s_rd[fd] += (uint32_t)n;
    s_rdn[fd]++;
    if (n != (int)A2)
        rt_log("mc: read %d: %u bytes asked, %d read", fd, A2, n);
    done(c, 5, n);
}

HLE(hle_sceMcWrite) {
    (void)m;
    int fd = (int)A0;
    uint8_t *p = gptr(A1);
    if (fd < 0 || fd >= 16 || !s_fd[fd] || !p) {
        done(c, 6, -4);
        return;
    }
    int n = (int)fwrite(p, 1, A2, s_fd[fd]);
    fflush(s_fd[fd]);
    s_wr[fd] += (uint32_t)(n > 0 ? n : 0);
    s_wrn[fd]++;
    if (n != (int)A2)
        rt_log("mc: write %d: %u bytes asked, %d written", fd, A2, n);
    done(c, 6, n);
}

HLE(hle_sceMcFlush) { (void)m; done(c, 10, 0); }

HLE(hle_sceMcMkdir) {
    (void)m;
    char name[256], path[512];
    rt_strncpy_from_guest(name, A2, sizeof name);
    host_path(path, sizeof path, name);
    rt_log("mc: mkdir %s", name);
    struct stat st;
    if (stat(path, &st) == 0) {
        done(c, 11, -4);   /* exists */
        return;
    }
    done(c, 11, mkdir(path, 0777) == 0 ? 0 : -4);
}

HLE(hle_sceMcChdir) {
    (void)m;
    char name[256];
    rt_strncpy_from_guest(name, A2, sizeof name);
    rt_log("mc: chdir %s", name);
    if (A3) {
        uint8_t *p = gptr(A3);
        if (p) strcpy((char *)p, s_cwd);
    }
    if (name[0] == '/')
        snprintf(s_cwd, sizeof s_cwd, "%s", name);
    else if (strcmp(name, "..") == 0) {
        char *s = strrchr(s_cwd, '/');
        if (s && s != s_cwd) *s = 0; else strcpy(s_cwd, "/");
    } else if (strcmp(name, ".") != 0) {
        size_t l = strlen(s_cwd);
        snprintf(s_cwd + l, sizeof s_cwd - l, "%s%s", s_cwd[l - 1] == '/' ? "" : "/", name);
    }
    done(c, 12, 0);
}

static int match(const char *pat, const char *s) {
    if (*pat == 0) return *s == 0;
    if (*pat == '*') return match(pat + 1, s) || (*s && match(pat, s + 1));
    if (*pat == '?') return *s && match(pat + 1, s + 1);
    return *pat == *s && match(pat + 1, s + 1);
}

/* sceMcGetDir(port, slot, name, mode, maxent, table) */
HLE(hle_sceMcGetDir) {
    (void)m;
    char name[256], dir[256], pat[256], path[512];
    rt_strncpy_from_guest(name, A2, sizeof name);
    int maxent = (int)T0;
    uint32_t table = T1;
    if (A0 != 0) {
        done(c, 13, -10);
        return;
    }
    char *slash = strrchr(name, '/');
    if (slash) {
        size_t dl = (size_t)(slash - name);
        memcpy(dir, name, dl);
        dir[dl] = 0;
        snprintf(pat, sizeof pat, "%s", slash + 1);
    } else {
        dir[0] = 0;
        snprintf(pat, sizeof pat, "%s", name);
    }
    host_path(path, sizeof path, dir[0] ? dir : (name[0] == '/' ? "/" : "."));
    DIR *d = opendir(path);
    int n = 0;
    if (d) {
        /* (build 232) a PS2 card's folder lists "." and ".." first, as the PC's readdir has them; the Vita's
           (sceIoDread) has neither, and the game's Load Game found 3 entries for its folder where it expects 5: it
           did nothing (r232d). Below a folder they are given here first, readdir's own left out. */
        int sub = dir[0] && strcmp(dir, "/") != 0;
        for (int k = 0; sub && k < 2 && n < maxent; k++) {
            const char *dn = k ? ".." : ".";
            if (!match(pat, dn))
                continue;
            uint8_t ent[64];
            memset(ent, 0, sizeof ent);
            uint16_t attr = 0x8427;
            memcpy(ent + 20, &attr, 2);
            strncpy((char *)ent + 32, dn, 31);
            uint8_t *tp = gptr(table + (uint32_t)n * 64);
            if (tp)
                memcpy(tp, ent, 64);
            n++;
        }
        struct dirent *e;
        while ((e = readdir(d)) && n < maxent) {
            if (sub && (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")))
                continue;
            if (!match(pat, e->d_name))
                continue;
            char full[768];
            snprintf(full, sizeof full, "%s/%s", path, e->d_name);
            struct stat st;
            if (stat(full, &st) != 0)
                continue;
            uint8_t ent[64];
            memset(ent, 0, sizeof ent);
            uint32_t size = (uint32_t)st.st_size;
            uint16_t attr = S_ISDIR(st.st_mode) ? 0x8427 : 0x8497;
            memcpy(ent + 16, &size, 4);
            memcpy(ent + 20, &attr, 2);
            strncpy((char *)ent + 32, e->d_name, 31);
            uint8_t *tp = gptr(table + (uint32_t)n * 64);
            if (tp)
                memcpy(tp, ent, 64);
            n++;
        }
        closedir(d);
    }
    rt_log("mc: getdir %s (%d at most) -> %d", name, maxent, n);
    done(c, 13, n);
}

HLE(hle_sceMcSetFileInfo) { (void)m; done(c, 14, 0); }

HLE(hle_sceMcDelete) {
    (void)m;
    char name[256], path[512];
    rt_strncpy_from_guest(name, A2, sizeof name);
    host_path(path, sizeof path, name);
    rt_log("mc: delete %s", name);
    int r = remove(path);
    done(c, 15, r == 0 ? 0 : -4);
}

HLE(hle_sceMcFormat) { (void)m; ensure_root(); done(c, 16, 0); }
HLE(hle_sceMcUnformat) { (void)m; done(c, 17, 0); }
HLE(hle_sceMcGetEntSpace) { (void)m; done(c, 18, 1000); }
HLE(hle_sceMcRename) {
    (void)m;
    char a[256], b[256], pa[512], pb[512];
    rt_strncpy_from_guest(a, A2, sizeof a);
    rt_strncpy_from_guest(b, A3, sizeof b);
    host_path(pa, sizeof pa, a);
    host_path(pb, sizeof pb, b);
    done(c, 19, rename(pa, pb) == 0 ? 0 : -4);
}

/* sceMcSync(mode, *cmd, *result): 1 finished, -1 nothing to wait for */
HLE(hle_sceMcSync) {
    (void)m;
    if (!s_pending) {
        set_ret(c, (uint32_t)-1);
        return;
    }
    if (A1) g_w32(A1, (uint32_t)s_cmd);
    if (A2) g_w32(A2, (uint32_t)s_result);
    s_pending = 0;
    set_ret(c, 1);
}
