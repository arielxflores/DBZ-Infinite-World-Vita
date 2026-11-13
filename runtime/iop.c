/*
 * The IOP, high level: instead of running the I/O processor and its modules, the EE library functions that
 * talk to it are replaced (tools/iwrecomp/hle.txt lists them) and their work is done here.
 *   SIF RPC        sceSifBindRpc / sceSifCallRpc: the servers below answer in C
 *   modules        sceSifLoadModule ...: accepted and logged (the servers they would start live here)
 *   IOP heap       a 2 MB stand-in for IOP memory
 *   CD / DVD       the cdvdfsv RPC servers (0x80000592-0x8000059c), on the disc image
 *   files          sceOpen / sceRead ... (cdrom0:, rom0:, host0:)
 *   sound          libsd remote and the game's own sound server: accepted, silent for now
 */
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"

#define A0 gpr(c, 4)
#define A1 gpr(c, 5)
#define A2 gpr(c, 6)
#define A3 gpr(c, 7)
#define T0 gpr(c, 8)
#define T1 gpr(c, 9)
#define T2 gpr(c, 10)
#define T3 gpr(c, 11)
#define HLE(name) void name(CPU *restrict c, uint8_t *restrict m)

static uint8_t *s_ioram;          /* stand-in for the IOP's 2 MB */
uint8_t *iop_ram(void) { return s_ioram; }
static uint32_t s_ioheap = 0x100000;

void iop_init(void) {
    s_ioram = calloc(1, 0x200000);
}

/* ------------------------------------------------------------------------------------------------ SIF RPC */

#define MAX_BINDS 64
static struct { uint32_t bd, server; } s_binds[MAX_BINDS];

static uint32_t bind_server(uint32_t bd) {
    for (int i = 0; i < MAX_BINDS; i++)
        if (s_binds[i].bd == bd)
            return s_binds[i].server;
    return 0;
}

HLE(hle_sceSifInitRpc) { (void)m; set_ret(c, 0); }
HLE(hle_sceSifInitCmd) { (void)m; set_ret(c, 0); }
HLE(hle_sceSifExitCmd) { (void)m; set_ret(c, 0); }

/* int sceSifBindRpc(sceSifClientData *bd, unsigned int request, unsigned int mode) */
HLE(hle_sceSifBindRpc) {
    (void)m;
    uint32_t bd = A0, server = A1;
    int slot = -1;
    for (int i = 0; i < MAX_BINDS; i++)
        if (s_binds[i].bd == bd || (!s_binds[i].bd && slot < 0)) {
            slot = i;
            if (s_binds[i].bd == bd)
                break;
        }
    if (slot >= 0) {
        s_binds[slot].bd = bd;
        s_binds[slot].server = server;
    }
    g_w32(bd + 0x10, server);           /* command */
    g_w32(bd + 0x24, 0x00100000u | (server & 0xFFFF)); /* serve: non-zero = bound */
    g_w32(bd + 0x0C, 0);                /* rpcd.mode */
    rt_log("SIF: bind %08x -> server %08x", bd, server);
    set_ret(c, 0);
}

static int cdvd_server(uint32_t server, uint32_t fno, uint8_t *send, uint32_t ssize, uint8_t *recv, uint32_t rsize);
static int sound_server(uint32_t server, uint32_t fno, uint8_t *send, uint32_t ssize, uint8_t *recv, uint32_t rsize);

/* int sceSifCallRpc(bd, fno, mode, send, ssize, receive, rsize, end_func, end_param) */
HLE(hle_sceSifCallRpc) {
    uint32_t bd = A0, fno = A1, mode = A2, send = A3, ssize = T0, recv = T1, rsize = T2, end_func = T3;
    uint32_t end_param = g_r32(gpr(c, 29));
    uint32_t server = bind_server(bd);
    uint8_t *sp = send ? gptr(send) : NULL;
    uint8_t *rp = recv ? gptr(recv) : NULL;
    if (rp && rsize)
        memset(rp, 0, rsize);
    int handled = 0;
    if ((server & 0xFFFFFFF0u) == 0x80000590u)
        handled = cdvd_server(server, fno, sp, ssize, rp, rsize);
    else
        handled = sound_server(server, fno, sp, ssize, rp, rsize);
    if (!handled) {
        char key[48];
        snprintf(key, sizeof key, "rpc%08x.%x", server, fno);
        rt_log_once(key, "SIF: call to server %08x function %u (send %u bytes, reply %u bytes) not handled",
                    server, fno, ssize, rsize);
    }
    LOGVV("SIF: call %08x.%u send %08x/%u recv %08x/%u mode %u", server, fno, send, ssize, recv, rsize, mode);
    if ((mode & 1) && end_func)
        kernel_queue_cb(end_func, end_param, 0, 0);
    (void)m;
    set_ret(c, 0);
}

HLE(hle_sceSifCheckStatRpc) { (void)m; set_ret(c, 0); }

/* SIF DMA from the EE to the IOP: sceSifSetDma(sceSifDmaData *sdd, int len) -> id */
HLE(hle_sceSifSetDma) {
    (void)m;
    uint32_t p = A0;
    int n = (int)A1;
    for (int i = 0; i < n; i++) {
        uint32_t src = g_r32(p + i * 16), dst = g_r32(p + i * 16 + 4), size = g_r32(p + i * 16 + 8);
        uint8_t *s = gptr(src);
        dst &= 0x1FFFFF;
        if (s && dst + size <= 0x200000) {
            memcpy(s_ioram + dst, s, size);
            cri_sif_dma(dst, size);
        }
    }
    set_ret(c, 1);
}

/* the game's SIF DMA helper (0x10fa50): (EE source, IOP destination, size, wait) -> 0 */
HLE(hle_sif_send) {
    (void)m;
    uint32_t src = A0, dst = A1 & 0x1FFFFF, size = A2;
    uint8_t *s = gptr(src);
    if (s && dst + size <= 0x200000) {
        memcpy(s_ioram + dst, s, size);
        cri_sif_dma(dst, size);
    }
    set_ret(c, 0);
}

HLE(hle_sceSifDmaStat) { (void)m; set_ret(c, (uint32_t)-1); }

/* ------------------------------------------------------------------------------------------------ IOP modules and heap */

/* _sceSifLoadModule(const char *path, int arglen, const char *args, int *modres, int fno) */
HLE(hle_sceSifLoadModule) {
    (void)m;
    char path[128];
    rt_strncpy_from_guest(path, A0, sizeof path);
    static int id = 1;
    rt_log("IOP: load module %s (stand-in)", path);
    if (A3)
        g_w32(A3, 0);
    set_ret(c, (uint32_t)(++id));
}

HLE(hle_sceSifLoadModuleBuffer) {
    (void)m;
    rt_log("IOP: load module from memory %08x (stand-in)", A0);
    set_ret(c, 2);
}

HLE(hle_sceSifRebootIop) {
    (void)m;
    char path[128];
    rt_strncpy_from_guest(path, A0, sizeof path);
    rt_log("IOP: reboot with %s", path);
    set_ret(c, 1);
}

HLE(hle_ret1) { (void)m; set_ret(c, 1); }
HLE(hle_ret0) { (void)m; set_ret(c, 0); }
HLE(hle_retm1) { (void)m; set_ret(c, (uint32_t)-1); }

HLE(hle_sceSifAllocIopHeap) {
    (void)m;
    uint32_t size = (A0 + 63) & ~63u;
    uint32_t a = s_ioheap;
    if (a + size > 0x1E0000) {
        rt_log("IOP heap: out of memory (%u bytes)", size);
        set_ret(c, 0);
        return;
    }
    s_ioheap += size;
    LOGV("IOP heap: %u bytes at %06x", size, a);
    set_ret(c, a);
}

/* sceSifLoadIopHeap(const char *path, void *addr) */
HLE(hle_sceSifLoadIopHeap) {
    (void)m;
    char path[128];
    rt_strncpy_from_guest(path, A0, sizeof path);
    uint32_t lsn, size;
    const char *p = strchr(path, ':');
    p = p ? p + 1 : path;
    uint32_t dst = A1 & 0x1FFFFF;
    if (cd_find_file(p, &lsn, &size) == 0 && dst + size <= 0x200000) {
        uint8_t *tmp = malloc((size + 2047) & ~2047u);
        if (tmp && cd_read_sectors(lsn, (size + 2047) / 2048, tmp) == 0)
            memcpy(s_ioram + dst, tmp, size);
        free(tmp);
        rt_log("IOP heap: loaded %s (%u bytes) at %06x", path, size, dst);
        set_ret(c, 0);
    } else {
        rt_log("IOP heap: cannot load %s", path);
        set_ret(c, (uint32_t)-1);
    }
}

/* ------------------------------------------------------------------------------------------------ CD / DVD (cdvdfsv) */

static int cdvd_server(uint32_t server, uint32_t fno, uint8_t *send, uint32_t ssize, uint8_t *recv, uint32_t rsize) {
    uint32_t args[80] = {0};
    if (send)
        memcpy(args, send, ssize < sizeof args ? ssize : sizeof args);
    uint32_t ret[8] = {0};
    int ok = 1;
    switch (server & 0xF) {
    case 2: /* init */
        ret[3] = 0xFF;
        rt_log("CD: init (mode %u)", args[0]);
        break;
    case 3: /* S commands */
        switch (fno) {
        case 0x01: { /* ReadClock: BCD */
            ret[0] = 1;
            uint8_t clk[8] = {0, 0x00, 0x00, 0x12, 0, 0x01, 0x01, 0x07};
            memcpy(&ret[1], clk, 8);
            break;
        }
        case 0x03: ret[0] = 0x14; break;   /* GetDiskType: PS2 DVD */
        case 0x04: ret[0] = 0; break;      /* GetError */
        case 0x05: ret[0] = 1; ret[1] = 0; break;   /* TrayReq */
        case 0x0C: ret[0] = 0x0A; break;   /* Status: paused */
        case 0x16: ret[0] = 1; break;      /* Break */
        case 0x22: ret[0] = 1; break;      /* MMode */
        case 0x27: ret[0] = 1; ret[1] = 0; ret[2] = 0; break;
        default: ok = 0; break;
        }
        break;
    case 5: /* N commands */
        switch (fno) {
        case 0x01: { /* Read(lsn, count, dst, mode) */
            uint32_t lsn = args[0], count = args[1], dst = args[2] & 0x1FFFFFFF;
            uint8_t *p = gptr(dst);
            if (p && dst + count * 2048 <= IW_RAM_SIZE)
                cd_read_sectors(lsn, count, p);
            else
                rt_log("CD: read %u sectors at %u to %08x: bad address", count, lsn, dst);
            LOGV("CD: read lsn %u count %u -> %08x", lsn, count, dst);
            ret[0] = 0;
            break;
        }
        case 0x0D: { /* read into IOP memory */
            uint32_t lsn = args[0], count = args[1], dst = args[2] & 0x1FFFFF;
            if (dst + count * 2048 <= 0x200000)
                cd_read_sectors(lsn, count, s_ioram + dst);
            ret[0] = 0;
            break;
        }
        case 0x04: ret[0] = 1; break;   /* GetToc */
        case 0x05: ret[0] = 1; break;   /* Seek */
        case 0x08: ret[0] = 1; break;   /* Pause */
        case 0x0E: ret[0] = 2; break;   /* NDiskReady */
        case 0x0F: { /* ReadChain: (lsn, count, dst) tuples */
            for (int k = 0; k < 64; k++) {
                uint32_t lsn = args[k * 3], count = args[k * 3 + 1], dst = args[k * 3 + 2];
                if (lsn == ~0u || count == ~0u || dst == ~0u)
                    break;
                uint8_t *p = gptr(dst & 0x1FFFFFFF);
                if (p)
                    cd_read_sectors(lsn, count, p);
            }
            break;
        }
        case 0x09: rt_log_once("cdstream", "CD: stream command %u", args[3]); ret[0] = 1; break;
        default: ok = 0; break;
        }
        break;
    case 7: { /* SearchFile */
        const char *path = (const char *)send + (ssize == 0x124 ? 0x20 : 0x24);
        char name[256];
        memcpy(name, path, 255);
        name[255] = 0;
        uint32_t lsn, size;
        if (cd_find_file(name, &lsn, &size) == 0) {
            ret[0] = 1;
            /* the EE's sceCdlFILE: at the start of the send buffer, and at the address the request carries */
            if (send) {
                memcpy(send, &lsn, 4);
                memcpy(send + 4, &size, 4);
            }
            uint32_t dest = 0;
            if (ssize >= 0x124)
                memcpy(&dest, send + ssize - 4, 4);
            uint8_t *dp = dest ? gptr(dest) : NULL;
            if (dp) {
                memcpy(dp, &lsn, 4);
                memcpy(dp + 4, &size, 4);
            }
            LOGV("CD: search %s -> lsn %u size %u", name, lsn, size);
        } else {
            ret[0] = 0;
            rt_log("CD: search %s: not on the disc", name);
        }
        break;
    }
    case 0xA: ret[0] = 1; break;
    case 0xC: ret[0] = 2; break;   /* DiskReady */
    default: ok = 0; break;
    }
    if (recv && rsize)
        memcpy(recv, ret, rsize < sizeof ret ? rsize : sizeof ret);
    return ok;
}

/* ------------------------------------------------------------------------------------------------ sound and others: silent for now */

/* The game's own sound driver (AMSOUND.IRX with Sony's MODHSYN / MODSESQ under it), server 0x11: sound banks
   and streamed data are uploaded by SIF DMA into IOP memory the driver names, then registered; commands
   (function 3, 64 bytes) play the effects. Not played yet: the upload hand-shakes are answered so that the
   game's loader (0x13e7c0) moves on, and the traffic is logged. */
#define AMS_BANK 0x010000u      /* below the stand-in IOP heap */
#define AMS_STREAM0 0x1E0000u
#define AMS_STREAM1 0x1E8000u
static int amsound_server(uint32_t fno, const uint8_t *send, uint32_t ssize, uint8_t *recv, uint32_t rsize) {
    static int32_t status = -1;
    static uint32_t total, got;
    uint32_t a[16] = {0}, ret[4] = {0};
    if (send)
        memcpy(a, send, ssize < sizeof a ? ssize : sizeof a);
    switch (fno) {
    case 1: rt_log("AMSOUND: init"); break;
    case 3: {
        char key[32];
        snprintf(key, sizeof key, "ams3_%x", a[0]);
        rt_log_once(key, "AMSOUND: command %08x %08x %08x %08x %08x %08x %08x %08x", a[0], a[1], a[2], a[3], a[4], a[5],
                    a[6], a[7]);
        break;
    }
    case 4: case 0x11:   /* upload a bank: {?, size, EE source, -} -> IOP address */
        ret[0] = AMS_BANK;
        rt_log("AMSOUND: bank upload (function %x): %08x, %u bytes from %08x", fno, a[0], a[1], a[2]);
        break;
    case 5: case 0x12: rt_log("AMSOUND: bank registered (function %x): %08x %08x %08x %08x", fno, a[0], a[1], a[2], a[3]); break;
    case 0x17:   /* upload in two parts, the second streamed through two buffers */
        ret[0] = AMS_BANK;
        ret[1] = AMS_STREAM0;
        ret[2] = AMS_STREAM1;
        rt_log("AMSOUND: streamed upload: %08x, %u + %u bytes from %08x / %08x", a[0], a[1], a[2], a[3], a[4]);
        break;
    case 0x18: total = a[2]; got = total < 0x8000 ? total : 0x8000; status = got >= total ? -1 : 0; break;
    case 0x1a: got += a[1]; status = got >= total ? -1 : (int32_t)a[0]; break;
    case 0x19: ret[0] = (uint32_t)status; break;
    default: {
        char key[32];
        snprintf(key, sizeof key, "ams%x", fno);
        rt_log_once(key, "AMSOUND: function %x (%08x %08x %08x %08x)", fno, a[0], a[1], a[2], a[3]);
        break;
    }
    }
    if (recv && rsize)
        memcpy(recv, ret, rsize < sizeof ret ? rsize : sizeof ret);
    return 1;
}

static int sound_server(uint32_t server, uint32_t fno, uint8_t *send, uint32_t ssize, uint8_t *recv, uint32_t rsize) {
    if (server == 0x11)
        return amsound_server(fno, send, ssize, recv, rsize);
    if (server == 0x90000200)
        return cri_rpc(fno, send, ssize, recv, rsize);   /* CRI ADX (cri.c) */
    (void)fno;
    return 0;
}

HLE(hle_sceSdRemoteInit) { (void)m; set_ret(c, 0); }
HLE(hle_sceSdRemote) { (void)m; set_ret(c, 0); }
HLE(hle_sceSdTransToIOP) { (void)m; set_ret(c, 0); }

/* ------------------------------------------------------------------------------------------------ files (fileio) */

typedef struct GFile {
    int used;
    int kind;       /* 1 disc, 2 rom string, 3 host file */
    uint32_t lsn, size, pos;
    const char *rom;
    FILE *host;
} GFile;
static GFile s_files[32];

static int file_alloc(void) {
    for (int i = 3; i < 32; i++)
        if (!s_files[i].used)
            return i;
    return -1;
}

/* int sceOpen(const char *name, int flags) */
HLE(hle_sceOpen) {
    (void)m;
    char name[256];
    rt_strncpy_from_guest(name, A0, sizeof name);
    int fd = file_alloc();
    if (fd < 0) {
        set_ret(c, (uint32_t)-1);
        return;
    }
    GFile *f = &s_files[fd];
    memset(f, 0, sizeof *f);
    if (!strncmp(name, "cdrom0:", 7) || !strncmp(name, "cdrom:", 6)) {
        const char *p = strchr(name, ':') + 1;
        if (cd_find_file(p, &f->lsn, &f->size) == 0) {
            f->used = 1;
            f->kind = 1;
        }
    } else if (!strncmp(name, "rom0:ROMVER", 11)) {
        f->used = 1;
        f->kind = 2;
        f->rom = "0220EC20060210\n";
        f->size = (uint32_t)strlen(f->rom);
    } else if (!strncmp(name, "host0:", 6) || !strncmp(name, "host:", 5)) {
        char path[512];
        snprintf(path, sizeof path, "%s/host/%s", plat_data_dir(), strchr(name, ':') + 1);
        f->host = fopen(path, (A1 & 3) ? "r+b" : "rb");
        if (f->host) {
            f->used = 1;
            f->kind = 3;
        }
    }
    if (!f->used) {
        rt_log("file: open %s (flags %x): not found", name, A1);
        set_ret(c, (uint32_t)-1);
        return;
    }
    LOGV("file: open %s -> %d (%u bytes)", name, fd, f->size);
    set_ret(c, (uint32_t)fd);
}

HLE(hle_sceClose) {
    (void)m;
    int fd = (int)A0;
    if (fd > 2 && fd < 32 && s_files[fd].used) {
        if (s_files[fd].host)
            fclose(s_files[fd].host);
        s_files[fd].used = 0;
        set_ret(c, 0);
    } else
        set_ret(c, (uint32_t)-1);
}

/* int sceRead(int fd, void *buf, int n) */
HLE(hle_sceRead) {
    (void)m;
    int fd = (int)A0;
    uint32_t dst = A1, n = A2;
    if (fd <= 2 || fd >= 32 || !s_files[fd].used) {
        set_ret(c, (uint32_t)-1);
        return;
    }
    GFile *f = &s_files[fd];
    uint8_t *p = gptr(dst);
    if (!p) {
        set_ret(c, (uint32_t)-1);
        return;
    }
    if (f->kind == 3) {
        set_ret(c, (uint32_t)fread(p, 1, n, f->host));
        return;
    }
    if (f->pos >= f->size)
        n = 0;
    else if (n > f->size - f->pos)
        n = f->size - f->pos;
    if (f->kind == 2) {
        memcpy(p, f->rom + f->pos, n);
    } else if (n) {
        uint32_t first = f->pos / 2048, last = (f->pos + n - 1) / 2048;
        uint8_t *tmp = malloc((size_t)(last - first + 1) * 2048);
        if (tmp && cd_read_sectors(f->lsn + first, last - first + 1, tmp) == 0)
            memcpy(p, tmp + (f->pos - first * 2048), n);
        free(tmp);
    }
    f->pos += n;
    set_ret(c, n);
}

HLE(hle_sceWrite) {
    (void)m;
    int fd = (int)A0;
    if (fd == 1 || fd == 2) {
        char buf[512];
        uint32_t n = A2 < sizeof buf - 1 ? A2 : sizeof buf - 1;
        uint8_t *p = gptr(A1);
        if (p) {
            memcpy(buf, p, n);
            buf[n] = 0;
            while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
                buf[--n] = 0;
            if (n)
                rt_log("tty: %s", buf);
        }
        set_ret(c, A2);
        return;
    }
    if (fd > 2 && fd < 32 && s_files[fd].used && s_files[fd].kind == 3) {
        set_ret(c, (uint32_t)fwrite(gptr(A1), 1, A2, s_files[fd].host));
        return;
    }
    set_ret(c, (uint32_t)-1);
}

/* int sceLseek(int fd, int offset, int whence) */
HLE(hle_sceLseek) {
    (void)m;
    int fd = (int)A0;
    int32_t off = (int32_t)A1;
    int wh = (int)A2;
    if (fd <= 2 || fd >= 32 || !s_files[fd].used) {
        set_ret(c, (uint32_t)-1);
        return;
    }
    GFile *f = &s_files[fd];
    if (f->kind == 3) {
        fseek(f->host, off, wh);
        set_ret(c, (uint32_t)ftell(f->host));
        return;
    }
    int64_t np = wh == 0 ? off : wh == 1 ? (int64_t)f->pos + off : (int64_t)f->size + off;
    if (np < 0)
        np = 0;
    f->pos = (uint32_t)np;
    set_ret(c, f->pos);
}

HLE(hle_sceIoctl) { (void)m; set_ret(c, 0); }

/* newlib's write / read (printf goes through write) */
HLE(hle_write) { hle_sceWrite(c, m); }
HLE(hle_read) { (void)m; set_ret(c, 0); }

/* debug channels: nobody listening */
HLE(hle_sceDeci2Open) { (void)m; set_ret(c, (uint32_t)-1); }

/* ------------------------------------------------------------------------------------------------ guest printf */

/* a small printf over the guest's argument registers (integers a1-t3, then the stack; enough for messages) */
static void guest_format(CPU *c, uint32_t fmt_addr, int first_reg, char *out, size_t n) {
    static const int regs[] = {4, 5, 6, 7, 8, 9, 10, 11};
    int ai = first_reg;
    uint32_t stack = gpr(c, 29);
    int si = 0;
    char fmt[256];
    rt_strncpy_from_guest(fmt, fmt_addr, sizeof fmt);
    size_t o = 0;
    for (const char *p = fmt; *p && o < n - 1; p++) {
        if (*p != '%') {
            out[o++] = *p;
            continue;
        }
        char spec[16];
        int k = 0;
        spec[k++] = *p++;
        while (*p && strchr("-+ #0123456789.lh", *p) && k < 12)
            spec[k++] = *p++;
        if (!*p)
            break;
        char conv = *p;
        uint32_t v = ai < 8 ? gpr(c, regs[ai]) : g_r32(stack + 4 * si++);
        ai++;
        char tmp[300];
        int kk = k;
        /* drop l / h modifiers: everything is 32-bit here */
        int w = 0;
        for (int q = 0; q < kk; q++)
            if (spec[q] != 'l' && spec[q] != 'h')
                spec[w++] = spec[q];
        spec[w++] = conv;
        spec[w] = 0;
        if (conv == 's') {
            char s[256];
            rt_strncpy_from_guest(s, v, sizeof s);
            snprintf(tmp, sizeof tmp, spec, s);
        } else if (conv == 'c' || conv == 'd' || conv == 'i' || conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o') {
            snprintf(tmp, sizeof tmp, spec, v);
        } else if (conv == 'p') {
            snprintf(tmp, sizeof tmp, "%08x", v);
        } else if (conv == '%') {
            strcpy(tmp, "%");
            ai--;
        } else if (conv == 'f' || conv == 'g' || conv == 'e') {
            strcpy(tmp, "<float>");
        } else {
            snprintf(tmp, sizeof tmp, "%%%c", conv);
        }
        size_t l = strlen(tmp);
        if (o + l >= n)
            l = n - 1 - o;
        memcpy(out + o, tmp, l);
        o += l;
    }
    out[o] = 0;
    while (o > 0 && (out[o - 1] == '\n' || out[o - 1] == '\r'))
        out[--o] = 0;
}

HLE(hle_printf) {
    (void)m;
    char buf[512];
    guest_format(c, gpr(c, 4), 1, buf, sizeof buf);
    rt_log("game: %s", buf);
    set_ret(c, (uint32_t)strlen(buf));
}

HLE(hle_cri_error) {
    (void)m;
    char buf[512];
    guest_format(c, gpr(c, 4), 1, buf, sizeof buf);
    rt_log("CRI: %s", buf);
    set_ret(c, 0);
}
