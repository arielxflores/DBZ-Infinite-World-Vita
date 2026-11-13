/*
 * CRI ADX's IOP half (CRI_ADXI.IRX), high level: the music and voices.
 *
 * On the PS2 the EE decodes ADX to 16-bit PCM itself (one stream joint, "SJ", per channel) and CRI's IOP
 * module only plays it. The pieces, as the EE code (0x166000-0x174000, see re/cri_dtx.c) uses them:
 *   - DTR: moves decoded PCM from the EE SJ into free chunks of a per-channel buffer in IOP memory (SIF DMA;
 *     the chunks' addresses are IOP addresses, so the PCM lands in our stand-in IOP memory);
 *   - SJX: tells the IOP which chunks are now full; the IOP hands chunks back once played;
 *   - DTX: the carrier for both: a work buffer DMA'd to the IOP whole each server tick, answered by the IOP
 *     writing its reply into the EE copy of the buffer, with a sequence number in the last word;
 *   - PS2RNA: the IOP "renderer": one per playing sound, one or two channels, controlled by a list of
 *     commands (play, stop, pause, frequency, volume, pan) sent over a second DTX.
 * RPC server 0x90000200: 2 / 3 DTX create / destroy, 0x400 + n CRI's functions (SJX, PS2RNA, IOP SJs).
 * Here: the chunks queue per channel, the mixer (cri_mix, on the audio thread) plays them at the renderer's
 * frequency and returns them as it goes, and the DTX answers carry the returned chunks back.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"

uint8_t *iop_ram(void);

#define MAXQ 64
/* A chunk's PCM is copied here when it comes (up to COPIES of them a channel, 32 KB at most each) and the chunk goes
   back to the EE at once, as CRI's IOP module hands a chunk back once it has moved its PCM on into the sound chip's
   memory, not once it is heard. Handed back only once played, a stream whose IOP buffer is one chunk (the fights'
   music: 16 KB chunks, 85 ms each) waited a DTX round and the EE's refill after each one: ~10 chunks a second against
   the 11.7 it plays, the music stuttering (r147a-r152a: 130 underruns a period, 40.8k samples/s in). IW_CRI_COPY=0:
   handed back when played, as before. */
#define COPIES 2
#define COPY_MAX 32768u
typedef struct { uint32_t addr, len, pos; uint8_t *copy; int8_t slot, ret; } Chunk;
typedef struct {
    int used;
    uint32_t work;
    uint32_t ee_sjx;          /* the EE SJX record feeding this SJ (where its chunks go back) */
    Chunk q[MAXQ];
    int head, count;
    uint8_t *buf[COPIES];     /* the copies' room (made when first wanted) */
    uint64_t st_bytes, st_last;   /* (the log: PCM bytes in since the last report, when the last chunk came) */
    uint32_t st_cmin, st_cmax, st_wait;   /* (its chunks' sizes, the longest gap between two, us) */
    unsigned busy;            /* which of it holds a chunk not played yet */
} IopSj;
typedef struct { int used; uint32_t ee_sj, ee_sjx; int sj, lane; } Sjx;
typedef struct {
    int used, nch, active;
    int sj[2];
    int play, pause;
    uint32_t sfreq;
    int vol;                  /* 0..256 */
    int pan[2];               /* -15..15 */
    float phase;
    int primed;
    int16_t prev[2], cur[2];
    uint32_t underruns;       /* mixing grains that ran out of data (for the log) */
} Rna;
typedef struct { int used; uint32_t id, eewk, iopwk, wklen; } Dtx;
typedef struct { uint32_t ee_sjx, addr, len; } Ret;

#define H_SJ 0x00181000u
#define H_SJX 0x00182000u
#define H_RNA 0x00183000u
#define H_DTX 0x00184000u

static IopSj s_sj[32];
static Sjx s_sjx[32];
static Rna s_rna[16];
static Dtx s_dtx[16];
static Ret s_ret[1024];
static int s_nret;
static PlatMutex *s_lock;
static uint32_t s_out_rate = 48000;
static uint64_t s_frames_played, s_chunks_in;

static int slot(uint32_t h, uint32_t base, int n) {
    uint32_t i = h - base;
    return h >= base && i < (uint32_t)n ? (int)i : -1;
}

static int s_copy_on = -1;
static void chunk_back(IopSj *q, Chunk *c) {   /* (to the EE: its room free again) */
    if (!c->ret && s_nret < (int)(sizeof s_ret / sizeof s_ret[0])) {
        s_ret[s_nret++] = (Ret){q->ee_sjx, c->addr, c->len};
        c->ret = 1;
    }
}
static void chunk_done(IopSj *q, Chunk *c) {   /* played (or dropped): back if not yet, its copy's room free */
    chunk_back(q, c);
    if (c->slot >= 0)
        q->busy &= ~(1u << c->slot);
    c->copy = NULL;
    c->slot = -1;
}
/* the queued chunks not copied yet, copied while there is room, and handed back */
static void sj_pump(IopSj *q) {
    if (s_copy_on < 0)
        s_copy_on = !(getenv("IW_CRI_COPY") && atoi(getenv("IW_CRI_COPY")) == 0);
    if (!s_copy_on)
        return;
    const uint8_t *io = iop_ram();
    for (int k = 0; k < q->count; k++) {
        Chunk *c = &q->q[(q->head + k) % MAXQ];
        if (c->copy || c->ret || c->len > COPY_MAX)
            continue;
        int sl = 0;
        while (sl < COPIES && (q->busy & (1u << sl))) sl++;
        if (sl == COPIES)
            return;
        if (!q->buf[sl] && !(q->buf[sl] = malloc(COPY_MAX)))
            return;
        memcpy(q->buf[sl], io + c->addr, c->len);
        q->busy |= 1u << sl;
        c->copy = q->buf[sl];
        c->slot = (int8_t)sl;
        chunk_back(q, c);
    }
}

static void sj_return_all(int s) {
    IopSj *q = &s_sj[s];
    while (q->count) {
        chunk_done(q, &q->q[q->head]);
        q->head = (q->head + 1) % MAXQ;
        q->count--;
    }
}

static void rna_reset(Rna *r) {
    r->phase = 0;
    r->primed = 0;
    r->prev[0] = r->prev[1] = r->cur[0] = r->cur[1] = 0;
}

static void rna_flush(Rna *r) {
    for (int c = 0; c < r->nch; c++)
        if (r->sj[c] >= 0)
            sj_return_all(r->sj[c]);
    rna_reset(r);
}

/* ------------------------------------------------------------------------------------------------ RPC */

int cri_rpc(uint32_t fno, const uint8_t *send, uint32_t ssize, uint8_t *recv, uint32_t rsize) {
    uint32_t a[8] = {0}, ret[4] = {0};
    if (!s_lock)
        s_lock = plat_mutex_create();
    if (send)
        memcpy(a, send, ssize < sizeof a ? ssize : sizeof a);
    plat_mutex_lock(s_lock);
    switch (fno) {
    case 2: /* DTX create (id, EE work, IOP work, length) */
        for (int i = 0; i < 16; i++)
            if (!s_dtx[i].used) {
                s_dtx[i] = (Dtx){1, a[0], a[1], a[2], a[3]};
                ret[0] = H_DTX + i;
                break;
            }
        rt_log("CRI: DTX %u: EE %08x, IOP %06x, %x bytes", a[0], a[1], a[2], a[3]);
        break;
    case 3: { int i = slot(a[0], H_DTX, 16); if (i >= 0) s_dtx[i].used = 0; break; }
    case 0x400: /* SJX create (EE SJ, IOP SJ, lane, EE SJX record) */
        for (int i = 0; i < 32; i++)
            if (!s_sjx[i].used) {
                int sj = slot(a[1], H_SJ, 32);
                s_sjx[i] = (Sjx){1, a[0], a[3], sj, (int)a[2]};
                if (sj >= 0)
                    s_sj[sj].ee_sjx = a[3];
                ret[0] = H_SJX + i;
                break;
            }
        break;
    case 0x401: { int i = slot(a[0], H_SJX, 32); if (i >= 0) s_sjx[i].used = 0; break; }
    case 0x403: break;   /* SJX init */
    case 0x408: /* PS2RNA create (channels, mode, IOP SJ of each channel) */
        for (int i = 0; i < 16; i++)
            if (!s_rna[i].used) {
                Rna *r = &s_rna[i];
                memset(r, 0, sizeof *r);
                r->used = 1;
                r->nch = r->active = a[0] > 2 ? 2 : (int)a[0];
                r->sj[0] = slot(a[2], H_SJ, 32);
                r->sj[1] = slot(a[3], H_SJ, 32);
                r->sfreq = 48000;
                r->vol = 256;
                ret[0] = H_RNA + i;
                break;
            }
        break;
    case 0x409: { int i = slot(a[0], H_RNA, 16); if (i >= 0) { rna_flush(&s_rna[i]); s_rna[i].used = 0; } break; }
    case 0x40a: case 0x40b: break;   /* PS2RNA work area / end */
    case 0x40c: /* PS2RNA init (output frequency, ...): mode, the two outputs' states */
        rt_log("CRI: PS2RNA init, output %u Hz", a[0]);
        break;
    case 0x40d: case 0x40e: case 0x40f: case 0x410: case 0x411: case 0x412: break;   /* output states */
    case 0x422: /* IOP SJ create (mode, work, work size) */
        for (int i = 0; i < 32; i++)
            if (!s_sj[i].used) {
                memset(&s_sj[i], 0, sizeof s_sj[i]);
                s_sj[i].used = 1;
                s_sj[i].work = a[1];
                ret[0] = H_SJ + i;
                break;
            }
        break;
    case 0x423: { int i = slot(a[0], H_SJ, 32); if (i >= 0) { sj_return_all(i); s_sj[i].used = 0; } break; }
    default: {
        char key[32];
        snprintf(key, sizeof key, "cri%x", fno);
        rt_log_once(key, "CRI IOP function %x (args %08x %08x %08x %08x, %u bytes back): answered 0", fno, a[0], a[1],
                    a[2], a[3], rsize);
        break;
    }
    }
    plat_mutex_unlock(s_lock);
    if (recv && rsize)
        memcpy(recv, ret, rsize < sizeof ret ? rsize : sizeof ret);
    return 1;
}

/* ------------------------------------------------------------------------------------------------ DTX traffic */

static void rna_command(const uint8_t *rec) {
    uint16_t cmd;
    uint32_t h, v1, v2;
    memcpy(&cmd, rec, 2);
    memcpy(&h, rec + 4, 4);
    memcpy(&v1, rec + 8, 4);
    memcpy(&v2, rec + 12, 4);
    int i = slot(h, H_RNA, 16);
    if (i < 0)
        return;
    Rna *r = &s_rna[i];
    switch (cmd) {
    case 2:   /* play / stop */
        if (!v1 && r->play)
            rna_flush(r);
        if (v1 && !r->play)
            rna_reset(r);
        r->play = v1 != 0;
        rt_log("CRI: renderer %d %s (%d channels, SJ %d %d)", i, v1 ? "plays" : "stops", r->active, r->sj[0], r->sj[1]);
        break;
    case 3: r->active = v1 < 1 ? 1 : v1 > (uint32_t)r->nch ? r->nch : (int)v1; break;
    case 4: r->sfreq = v1 ? v1 : 48000; break;
    case 5: r->vol = (int)v2; break;
    case 9: if (v1 < 2) r->pan[v1] = (int)v2; break;
    case 12: r->pause = v1 != 0; break;
    default: {
        char key[32];
        snprintf(key, sizeof key, "rnacmd%u", cmd);
        rt_log_once(key, "CRI: renderer command %u (%08x %08x) ignored", cmd, v1, v2);
        break;
    }
    }
}

/* the EE's sceSifSetDma just put `size` bytes at IOP address `dst` */
void cri_sif_dma(uint32_t dst, uint32_t size) {
    if (!s_lock)
        return;
    uint8_t *io = iop_ram();
    plat_mutex_lock(s_lock);
    for (int d = 0; d < 16; d++) {
        Dtx *x = &s_dtx[d];
        if (!x->used || x->iopwk != dst || size < x->wklen)
            continue;
        const uint8_t *p = io + x->iopwk;
        uint32_t n, seq;
        memcpy(&n, p, 4);
        memcpy(&seq, p + x->wklen - 4, 4);
        uint32_t maxrec = (x->wklen - 0x50) / 16;
        if (n > maxrec)
            n = maxrec;
        uint8_t *eew = gptr(x->eewk);
        if (!eew)
            break;
        if (x->id == 0) {
            /* SJX: chunks now full of PCM: {0, lane, -, IOP SJX handle, address, length} */
            for (uint32_t k = 0; k < n; k++) {
                const uint8_t *rec = p + 16 + k * 16;
                uint32_t h, addr, len;
                memcpy(&h, rec + 4, 4);
                memcpy(&addr, rec + 8, 4);
                memcpy(&len, rec + 12, 4);
                int s = slot(h, H_SJX, 32);
                int sj = s >= 0 ? s_sjx[s].sj : -1;
                if (sj < 0 || !len)
                    continue;
                IopSj *q = &s_sj[sj];
                addr &= 0x1FFFFF;
                if (q->count < MAXQ && addr + len <= 0x200000) {
                    q->q[(q->head + q->count) % MAXQ] = (Chunk){addr, len, 0, NULL, -1, 0};
                    q->count++;
                    sj_pump(q);
                    s_chunks_in++;
                    {   /* (the log's stream line) */
                        uint64_t now = rt_now_us();
                        if (q->st_last && now - q->st_last > q->st_wait)
                            q->st_wait = (uint32_t)(now - q->st_last);
                        q->st_last = now;
                        q->st_bytes += len;
                        if (!q->st_cmin || len < q->st_cmin) q->st_cmin = len;
                        if (len > q->st_cmax) q->st_cmax = len;
                    }
                } else if (s_nret < (int)(sizeof s_ret / sizeof s_ret[0])) {
                    s_ret[s_nret++] = (Ret){s_sjx[s].ee_sjx, addr, len};   /* no room: back unplayed */
                }
            }
            /* answer: the chunks played since, back to the free lane of their EE SJ */
            uint32_t m = (uint32_t)s_nret < maxrec ? (uint32_t)s_nret : maxrec;
            memset(eew, 0, 16);
            for (uint32_t k = 0; k < m; k++) {
                uint8_t *rec = eew + 16 + k * 16;
                memset(rec, 0, 4);
                memcpy(rec + 4, &s_ret[k].ee_sjx, 4);
                memcpy(rec + 8, &s_ret[k].addr, 4);
                memcpy(rec + 12, &s_ret[k].len, 4);
            }
            memcpy(eew, &m, 4);
            memmove(s_ret, s_ret + m, (size_t)(s_nret - (int)m) * sizeof s_ret[0]);
            s_nret -= (int)m;
        } else if (x->id == 1) {
            /* PS2RNA commands: {command, -, renderer, value, value} */
            for (uint32_t k = 0; k < n; k++)
                rna_command(p + 16 + k * 16);
            memset(eew, 0, 16);
        } else {
            char key[24];
            snprintf(key, sizeof key, "dtx%u", x->id);
            rt_log_once(key, "CRI: traffic on DTX %u not understood", x->id);
            memset(eew, 0, 16);
        }
        seq++;
        memcpy(eew + x->wklen - 4, &seq, 4);
        static uint32_t exchanges;
        if (++exchanges % 1000 == 1)
            rt_log("CRI: %u DTX exchanges, %llu chunks in, %llu frames mixed", exchanges,
                   (unsigned long long)s_chunks_in, (unsigned long long)s_frames_played);
        break;
    }
    plat_mutex_unlock(s_lock);
}

/* ------------------------------------------------------------------------------------------------ mixer */

static int sj_has(int s) { return s >= 0 && s_sj[s].count > 0; }

static int16_t sj_next(int s, const uint8_t *io) {
    IopSj *q = &s_sj[s];
    Chunk *c = &q->q[q->head];
    int16_t v;
    memcpy(&v, (c->copy ? c->copy : io + c->addr) + c->pos, 2);
    c->pos += 2;
    if (c->pos >= c->len) {
        chunk_done(q, c);
        q->head = (q->head + 1) % MAXQ;
        q->count--;
        sj_pump(q);
    }
    return v;
}

/* (the source at the output rate, primed, its phase 0: each output frame takes one sample of each channel and plays
   the one before it (prev), as the general loop does with these values (prev + (cur - prev) * 0 is prev exactly).
   Runs inside the channels' current chunks without sj_has / sj_next for each sample; the chunks' ends through them.
   The host's audio thread spent a third of the GS thread's instructions mixing, and on the Vita the two share a
   core. Returns the frames done (the rest, from an underrun on, as the general loop would) */
static int cri_mix_unit(Rna *r, int32_t *acc, int frames, const uint8_t *io, const float *gl, const float *gr) {
    int nch = r->active, f = 0;
    while (f < frames) {
        int run = frames - f;
        for (int c = 0; c < nch; c++) {
            if (!sj_has(r->sj[c]))
                return f;   /* (the general loop's underrun: from this frame) */
            IopSj *q = &s_sj[r->sj[c]];
            Chunk *ck = &q->q[q->head];
            int left = ck->len > ck->pos ? (int)((ck->len - ck->pos) / 2u) : 1;
            if (left < 1) left = 1;
            if (left < run) run = left;
        }
        int n = run - 1;   /* (frames whose samples lie inside every channel's chunk, short of its last one) */
        if (n > 0) {
            for (int c = 0; c < nch; c++) {
                IopSj *q = &s_sj[r->sj[c]];
                Chunk *ck = &q->q[q->head];
                const uint8_t *src = (ck->copy ? ck->copy : io + ck->addr) + ck->pos;
                int16_t prev = r->cur[c], last = r->prev[c];
                float g0 = gl[c], g1 = gr[c];
                int32_t *a = acc + f * 2;
                for (int k = 0; k < n; k++) {
                    int16_t v;
                    memcpy(&v, src + 2 * k, 2);
                    float sm = (float)prev;
                    a[2 * k] += (int32_t)(sm * g0);
                    a[2 * k + 1] += (int32_t)(sm * g1);
                    last = prev;
                    prev = v;
                }
                ck->pos += 2u * (uint32_t)n;
                r->prev[c] = last;
                r->cur[c] = prev;
            }
            f += n;
        }
        /* one frame as the general loop does it (a chunk may end with it) */
        for (int c = 0; c < nch; c++) {
            r->prev[c] = r->cur[c];
            r->cur[c] = sj_next(r->sj[c], io);
        }
        for (int c = 0; c < nch; c++) {
            float sm = (float)r->prev[c];
            acc[f * 2] += (int32_t)(sm * gl[c]);
            acc[f * 2 + 1] += (int32_t)(sm * gr[c]);
        }
        f++;
    }
    return f;
}

/* adds `frames` stereo frames at the output rate to acc */
static int s_cri_fast = -1;
static uint64_t s_fast_frames;   /* (the check's log: frames mixed the fast way) */
static void cri_mix_locked(int32_t *acc, int frames, int fast);
void cri_mix(int32_t *acc, int frames) {
    if (!s_lock)
        return;
    if (s_cri_fast < 0)
        s_cri_fast = !(getenv("IW_CRI_FAST") && atoi(getenv("IW_CRI_FAST")) == 0);
    plat_mutex_lock(s_lock);
#ifndef PLATFORM_VITA
    static int chk = -1;
    if (chk < 0) chk = getenv("IW_CRI_CHECK") != NULL;
    if (chk && s_cri_fast && frames <= 4096) {   /* (PC: both ways from the same state, compared) */
        static IopSj sj0[32], sj1[32];
        static Rna rn0[16], rn1[16];
        static Ret rt0[1024], rt1[1024];
        static int32_t a0[8192], a1[8192];
        static uint64_t n_, bad;
        int nr0 = s_nret, nr1;
        memcpy(sj0, s_sj, sizeof s_sj); memcpy(rn0, s_rna, sizeof s_rna); memcpy(rt0, s_ret, sizeof s_ret);
        memcpy(a0, acc, (size_t)frames * 8);
        cri_mix_locked(a0, frames, 0);
        memcpy(sj1, s_sj, sizeof s_sj); memcpy(rn1, s_rna, sizeof s_rna); memcpy(rt1, s_ret, sizeof s_ret); nr1 = s_nret;
        memcpy(s_sj, sj0, sizeof s_sj); memcpy(s_rna, rn0, sizeof s_rna); memcpy(s_ret, rt0, sizeof s_ret); s_nret = nr0;
        memcpy(a1, acc, (size_t)frames * 8);
        cri_mix_locked(acc, frames, 1);
        n_++;
        if (memcmp(acc, a0, (size_t)frames * 8) || memcmp(s_sj, sj1, sizeof s_sj) || memcmp(s_rna, rn1, sizeof s_rna) || s_nret != nr1 ||
            memcmp(s_ret, rt1, sizeof s_ret)) {
            if (bad++ < 20) rt_log("cri mix check: the fast mix differs (call %llu, %d frames)", (unsigned long long)n_, frames);
        }
        if ((n_ & 4095) == 0) rt_log("cri mix check: %llu calls, %llu differ, %llu frames the fast way", (unsigned long long)n_, (unsigned long long)bad,
                                     (unsigned long long)s_fast_frames);
        plat_mutex_unlock(s_lock);
        return;
    }
#endif
    cri_mix_locked(acc, frames, s_cri_fast);
    plat_mutex_unlock(s_lock);
}
static void cri_mix_locked(int32_t *acc, int frames, int fast) {
    const uint8_t *io = iop_ram();
    for (int i = 0; i < 16; i++) {
        Rna *r = &s_rna[i];
        if (!r->used || !r->play || r->pause || r->active < 1)
            continue;
        int nch = r->active;
        float step = (float)r->sfreq / (float)s_out_rate;
        float g = (float)r->vol / 256.0f;
        float gl[2], gr[2];
        for (int c = 0; c < nch; c++) {
            int p = nch == 1 ? 0 : r->pan[c];
            float ang = (float)(p + 15) / 30.0f * 1.5707963f;
            gl[c] = cosf(ang) * g;
            gr[c] = sinf(ang) * g;
            if (nch == 1) { gl[c] = gr[c] = g; }
        }
        int f0 = 0;
        if (fast && r->primed && r->phase == 1.0f && step == 1.0f && nch <= 2) {
            /* (at the output rate: the loop below leaves phase at 1.0 after each frame) */
            f0 = cri_mix_unit(r, acc, frames, io, gl, gr);
            s_fast_frames += (uint64_t)f0;
            r->phase = 1.0f;
            if (f0 < frames)
                goto underrun;
            continue;
        }
        for (int f = f0; f < frames; f++) {
            while (!r->primed || r->phase >= 1.0f) {
                int ok = 1;
                for (int c = 0; c < nch; c++)
                    ok &= sj_has(r->sj[c]);
                if (!ok)
                    goto underrun;
                for (int c = 0; c < nch; c++) {
                    r->prev[c] = r->cur[c];
                    r->cur[c] = sj_next(r->sj[c], io);
                }
                if (!r->primed) {
                    r->primed = 1;
                    r->phase = 0;
                    for (int c = 0; c < nch; c++)
                        r->prev[c] = r->cur[c];
                } else {
                    r->phase -= 1.0f;
                }
            }
            for (int c = 0; c < nch; c++) {
                float s = (float)r->prev[c] + ((float)r->cur[c] - (float)r->prev[c]) * r->phase;
                acc[f * 2] += (int32_t)(s * gl[c]);
                acc[f * 2 + 1] += (int32_t)(s * gr[c]);
            }
            r->phase += step;
        }
        continue;
underrun:
        r->underruns++;
    }
    s_frames_played += (uint64_t)frames;
}

void cri_set_out_rate(uint32_t rate) { s_out_rate = rate; }

/* "cri: rna0 play 2ch 48000Hz SJ3 5/64 SJ4 0/64 underruns 12 | 36 chunks in, 4 waiting to go back" (the log) */
int cri_report(char *buf, int n) {
    if (!s_lock)
        return 0;
    static uint64_t chunks0, t0;
    uint64_t now = rt_now_us();
    double secs = t0 && now > t0 ? (double)(now - t0) / 1e6 : 0.0;
    t0 = now;
    plat_mutex_lock(s_lock);
    int k = snprintf(buf, n, "cri:");
    for (int i = 0; i < 16 && k < n - 96; i++) {
        Rna *r = &s_rna[i];
        if (!r->used)
            continue;
        k += snprintf(buf + k, n - k, " rna%d %s%s %dch %uHz", i, r->play ? "play" : "stop", r->pause ? " paused" : "",
                      r->active, r->sfreq);
        for (int c = 0; c < r->nch; c++)
            k += snprintf(buf + k, n - k, " SJ%d %d", r->sj[c], r->sj[c] >= 0 ? s_sj[r->sj[c]].count : -1);
        k += snprintf(buf + k, n - k, " underruns %u", r->underruns);
        r->underruns = 0;
        if (r->sj[0] >= 0 && secs > 0.0 && k < n - 80) {   /* (its first channel's stream: samples in, chunk sizes, gaps) */
            IopSj *q = &s_sj[r->sj[0]];
            k += snprintf(buf + k, n - k, " (%.0f samples/s in, chunks %u-%u bytes, longest wait %.0f ms)", (double)q->st_bytes / 2.0 / secs,
                          q->st_cmin, q->st_cmax, (double)q->st_wait / 1000.0);
            q->st_bytes = 0;
            q->st_cmin = q->st_cmax = q->st_wait = 0;
        }
        k += snprintf(buf + k, n - k, " |");
    }
    k += snprintf(buf + k, n - k, " %llu chunks in (+%llu), %d waiting to go back", (unsigned long long)s_chunks_in,
                  (unsigned long long)(s_chunks_in - chunks0), s_nret);
    chunks0 = s_chunks_in;
    plat_mutex_unlock(s_lock);
    return k;
}
