/*
 * The game's sound effects: AMSOUND.IRX (RPC server 0x11) over Sony's CSL modules (MODHSYN: SPU2 synthesizer,
 * MODSESQ: SE sequencer, MODSEIN: SE messages, MODMIDI), high level.
 *
 * What the driver does on the IOP (from its code, tools/ams notes):
 *   - sound banks: an HD (header: Vers, Head, Prog, Sset, Smpl, Vagi, Setb chunks) in IOP memory and a BD (the
 *     VAG ADPCM samples) in SPU2 memory, per HSyn port (16). The BD is streamed through two 32 KB IOP buffers
 *     (RPC 0x17 start, 0x18 first chunk, 0x1a next chunk ready, 0x19 status); a port can share another's bank (0x1b).
 *   - SE sequences: an SQ (Vers, Sequ, Sesq, Sesg chunks) per SE bank (7), loaded with RPC 4 / 5, played by
 *     RPC 7 (bank, set, sequence); RPC 8 stops; 9 / b / d set a bank's volume / pan / speed.
 *   - SE messages: RPC 0xf sends one SE note (SEIn port 0..5 -> HSyn port 9..14): set, timbre, index, velocity,
 *     pan, pitch, with an id; velocity 0 stops it.
 *   - HSyn in SE mode: Setb[set] -> timbre -> entry for the index -> Smpl -> Vagi -> the VAG in the BD; the voice
 *     gets the sample's ADSR, pitch, volume and pan.
 * Here: the same data is kept (the HD / SQ copied out of our stand-in IOP memory, the BD in a 2 MB SPU memory),
 * and a small synthesizer plays the voices on the audio thread (ams_mix).
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"

uint8_t *iop_ram(void);

#define NPORT 16
#define NBANK 7
#define SPU_BYTES (2u << 20)
#define HD_IOP(p) (0x020000u + (uint32_t)(p) * 0x4000u)
#define SQ_IOP(b) (0x060000u + (uint32_t)(b) * 0x8000u)
#define STREAM0 0x0A0000u
#define STREAM1 0x0A8000u

static uint8_t *s_spu;                 /* SPU2 memory: the BDs */
static uint32_t s_spuaddr[NPORT];      /* where each port's BD goes */
typedef struct {
    uint8_t *hd;                       /* a copy of the HD */
    uint32_t hdsize, base;             /* base: the BD's place in SPU memory */
} Bank;
static Bank s_port[NPORT];             /* the bank each HSyn port plays from */
static struct { uint8_t *hd; uint32_t hdsize; } s_slot[NPORT];   /* the HD loaded through each port's stream */
static struct { uint8_t *sq; uint32_t size; int port; uint8_t idport[32][2]; int vol, pan, speed; } s_sq[NBANK];
static struct { int port; uint32_t hdsize, total, off, hdaddr; int32_t status; } s_st = {-1, 0, 0, 0, 0, -1};
static uint16_t s_master = 0x3fff;
static PlatMutex *s_lock;
static int s_dump = -1;

static void dump_file(const char *kind, int n, const uint8_t *p, uint32_t len) {
    if (s_dump < 0)
        s_dump = getenv("IW_AMS_DUMP") != NULL;
    if (!s_dump || !p)
        return;
    char name[64];
    snprintf(name, sizeof name, "ams_%s_%d.bin", kind, n);
    FILE *f = fopen(name, "wb");
    if (f) {
        fwrite(p, 1, len, f);
        fclose(f);
    }
}

static void ams_init(void) {
    if (s_spu)
        return;
    s_spu = calloc(1, SPU_BYTES);
    s_lock = plat_mutex_create();
    for (int p = 0; p < NPORT; p++)
        s_spuaddr[p] = (uint32_t)p * 0x1cff8u + 0x5010u;
    for (int b = 0; b < NBANK; b++) {
        s_sq[b].port = b;
        memset(s_sq[b].idport, 0xff, sizeof s_sq[b].idport);
        s_sq[b].vol = 0x7f;
        s_sq[b].pan = 0x40;
        s_sq[b].speed = 1000;
    }
}

static uint8_t *iop_copy(uint32_t addr, uint32_t len) {
    if (addr + len > 0x200000u || !len)
        return NULL;
    uint8_t *p = malloc(len);
    if (p)
        memcpy(p, iop_ram() + addr, len);
    return p;
}

static void spu_write(uint32_t dst, uint32_t src_iop, uint32_t n) {
    if (dst >= SPU_BYTES)
        return;
    if (dst + n > SPU_BYTES)
        n = SPU_BYTES - dst;
    if (src_iop + n <= 0x200000u)
        memcpy(s_spu + dst, iop_ram() + src_iop, n);
}

static void stop_port(int port);

/* a streamed bank has arrived: the port plays it */
static void stream_done(void) {
    int p = s_st.port;
    for (int q = 0; q < NPORT; q++)   /* (ports sharing the old bank lose it, as on the IOP: the game binds them again) */
        if (s_port[q].hd && s_port[q].hd == s_slot[p].hd) {
            stop_port(q);
            s_port[q].hd = NULL;
        }
    free(s_slot[p].hd);
    s_slot[p].hd = iop_copy(s_st.hdaddr ? s_st.hdaddr : HD_IOP(p), s_st.hdsize);
    s_slot[p].hdsize = s_st.hdsize;
    stop_port(p);
    s_port[p].hd = s_slot[p].hd;
    s_port[p].hdsize = s_slot[p].hdsize;
    s_port[p].base = s_spuaddr[p];
    dump_file("hd", p, s_slot[p].hd, s_slot[p].hdsize);
    dump_file("bd", p, s_spu + s_spuaddr[p], s_st.total);
    rt_log("AMSOUND: bank on port %d: HD %u bytes, BD %u bytes at SPU %06x", p, s_st.hdsize, s_st.total, s_spuaddr[p]);
    s_st.port = -1;
    s_st.status = -1;
}

int ams_rpc(uint32_t fno, const uint8_t *send, uint32_t ssize, uint8_t *recv, uint32_t rsize);
int ams_play_se(int bank, int set, int seq);
void ams_stop_se(int bank, int handle);
int ams_note(int port, uint32_t id, int set, int timbre, int index, int vel, int pan, int pitch);
static void note_ctl(int port, uint32_t id, int timbre, int index, int type, int ms, int value);

int ams_rpc(uint32_t fno, const uint8_t *send, uint32_t ssize, uint8_t *recv, uint32_t rsize) {
    int32_t a[16] = {0};
    uint32_t ret[4] = {0};
    ams_init();
    if (send)
        memcpy(a, send, ssize < sizeof a ? ssize : sizeof a);
    plat_mutex_lock(s_lock);
    switch (fno) {
    case 1: rt_log("AMSOUND: init"); break;
    case 3:   /* the ports' BD addresses in SPU memory */
        for (int p = 0; p < NPORT; p++)
            s_spuaddr[p] = (uint32_t)a[p] + 0x5010u;
        break;
    case 4:   /* room for an SQ */
        if ((uint32_t)a[0] < NBANK && (uint32_t)a[1] <= 0x8000u) {
            s_sq[a[0]].port = a[0];
            ret[0] = SQ_IOP(a[0]);
        } else {
            rt_log("AMSOUND: SQ %d of %u bytes: no room", a[0], (uint32_t)a[1]);
            ret[0] = 0xffffffffu;
        }
        break;
    case 5:   /* the SQ is there */
        if ((uint32_t)a[0] < NBANK) {
            int b = a[0];
            ams_stop_se(b, -1);
            free(s_sq[b].sq);
            s_sq[b].sq = iop_copy((uint32_t)a[3], (uint32_t)a[1]);
            s_sq[b].size = (uint32_t)a[1];
            s_sq[b].vol = 0x7f;
            s_sq[b].pan = 0x40;
            s_sq[b].speed = 1000;
            dump_file("sq", b, s_sq[b].sq, s_sq[b].size);
        }
        break;
    case 6:   /* SE bank, set -> HSyn port */
        if ((uint32_t)a[0] < NBANK) {
            int port = a[2] == -1 ? 0xff : a[2], free_i = -1;
            for (int i = 0; i < 32; i++) {
                if (s_sq[a[0]].idport[i][0] == (uint8_t)a[1] && s_sq[a[0]].idport[i][1] != 0xff) {
                    s_sq[a[0]].idport[i][1] = (uint8_t)port;
                    free_i = -2;
                    break;
                }
                if (free_i == -1 && s_sq[a[0]].idport[i][1] == 0xff)
                    free_i = i;
            }
            if (free_i >= 0) {
                s_sq[a[0]].idport[free_i][0] = (uint8_t)a[1];
                s_sq[a[0]].idport[free_i][1] = (uint8_t)port;
            }
        }
        break;
    case 7: ret[0] = (uint32_t)ams_play_se(a[0], a[1], a[2]); break;
    case 8: ams_stop_se(a[0], a[1]); break;
    case 9: case 0xb: case 0xd: case 0xe:
        for (int b = 0; b < NBANK; b++)
            if (a[0] == -1 || a[0] == b) {
                if (fno == 9) s_sq[b].vol = a[2] & 0xff;
                else if (fno == 0xb) s_sq[b].pan = a[2] & 0xff;
                else s_sq[b].speed = a[2] & 0xffff;
            }
        break;
    case 0xa: ret[0] = (uint32_t)a[0] < NBANK ? (uint32_t)s_sq[a[0]].vol : 0; break;
    case 0xc: ret[0] = (uint32_t)a[0] < NBANK ? (uint32_t)(int8_t)s_sq[a[0]].pan : 0; break;
    case 0xf:   /* one SE note through SEIn: port, id, set... */
        ams_note(9 + a[0], (uint32_t)a[1], 0, a[2] & 0x7f, a[3] & 0x7f, a[4] & 0x7f, a[5] & 0xff, a[6]);
        break;
    case 0x10: note_ctl(9 + a[0], (uint32_t)a[1], a[2] & 0x7f, a[3] & 0x7f, a[6], a[4], a[5]); break;   /* bend */
    case 0x23: note_ctl(9 + a[0], (uint32_t)a[1], a[2] & 0x7f, a[3] & 0x7f, 7, a[4], a[5]); break;      /* velocity */
    case 0x24: note_ctl(9 + a[0], (uint32_t)a[1], a[2] & 0x7f, a[3] & 0x7f, a[6], a[4], a[5]); break;   /* pan */
    case 0x17:   /* a streamed bank: room for its HD, the two stream buffers */
        if ((uint32_t)a[0] < NPORT && (uint32_t)a[1] <= 0x4000u && s_st.port < 0) {
            stop_port(a[0]);
            s_st.hdsize = (uint32_t)a[1];
            ret[0] = HD_IOP(a[0]);
            ret[1] = STREAM0;
            ret[2] = STREAM1;
        } else {
            rt_log("AMSOUND: streamed bank on port %d (HD %u bytes) refused", a[0], (uint32_t)a[1]);
            ret[0] = 0xffffffffu;
        }
        break;
    case 0x18:   /* the first chunk is in buffer 0 */
        ret[0] = 0;
        if ((uint32_t)a[0] < NPORT && s_st.port < 0) {
            uint32_t n = (uint32_t)a[2] < 0x8000u ? (uint32_t)a[2] : 0x8000u;
            s_st.port = a[0];
            s_st.total = (uint32_t)a[2];
            s_st.hdaddr = (uint32_t)a[5];
            spu_write(s_spuaddr[a[0]], STREAM0, n);
            s_st.off = n;
            s_st.status = 0;
            ret[0] = 1;
            if (s_st.off >= s_st.total)
                stream_done();
        }
        break;
    case 0x19: ret[0] = (uint32_t)s_st.status; break;
    case 0x1a:   /* the next chunk is in buffer a[0] */
        if (s_st.port >= 0) {
            uint32_t n = (uint32_t)a[1];
            if (n > 0x8000u) n = 0x8000u;
            spu_write(s_spuaddr[s_st.port] + s_st.off, a[0] ? STREAM1 : STREAM0, n);
            s_st.off += n;
            s_st.status = a[0];
            if (s_st.off >= s_st.total)
                stream_done();
        }
        break;
    case 0x1b:   /* port a[1] plays the bank streamed through port a[0] */
        if ((uint32_t)a[0] < NPORT && (uint32_t)a[1] < NPORT) {
            stop_port(a[1]);
            s_port[a[1]].hd = s_slot[a[0]].hd;
            s_port[a[1]].hdsize = s_slot[a[0]].hdsize;
            s_port[a[1]].base = s_spuaddr[a[0]];
        }
        break;
    case 0x1d: s_master = (uint16_t)a[0]; break;
    case 0x21:   /* all sound off on a port (-1: all) */
        for (int p = 0; p < NPORT; p++)
            if (a[0] == -1 || a[0] == p)
                stop_port(p);
        break;
    default: {
        char key[32];
        snprintf(key, sizeof key, "ams%x", fno);
        rt_log_once(key, "AMSOUND: function %x (%08x %08x %08x %08x %08x %08x %08x)", fno, a[0], a[1], a[2], a[3], a[4],
                    a[5], a[6]);
        break;
    }
    }
    plat_mutex_unlock(s_lock);
    if (recv && rsize)
        memcpy(recv, ret, rsize < sizeof ret ? rsize : sizeof ret);
    return 1;
}

/* ------------------------------------------------------------------ HD / SQ access */

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }

/* a chunk of a bank's HD by its offset in Head (0x14 Prog .. 0x20 Vagi, 0x24 Setb), checked */
static const uint8_t *hd_chunk(const Bank *b, uint32_t field) {
    if (!b->hd || b->hdsize < 0x50)
        return NULL;
    uint32_t o = rd32(b->hd + 0x10 + field);
    if (o == 0xffffffffu || o + 0x14 > b->hdsize)
        return NULL;
    return b->hd + o;
}

/* an entry of an offset table (count at +0x0c, offsets from the chunk at +0x10) */
static const uint8_t *hd_index(const Bank *b, const uint8_t *c, uint32_t i, uint32_t need) {
    if (!c || i > rd32(c + 0xc) || (size_t)(c - b->hd) + 0x14 + i * 4 > b->hdsize)
        return NULL;
    uint32_t o = rd32(c + 0x10 + i * 4);
    if (o == 0xffffffffu || (size_t)(c - b->hd) + o + need > b->hdsize)
        return NULL;
    return c + o;
}

/* SE mode: Setb[set] -> timbre -> the entry for the index (50 bytes: VAG, velocity curve, volume, pan, transpose,
   fine tune, exclusive group, priority, ADSR...) */
static const uint8_t *setb_entry(const Bank *b, int set, int timbre, int index) {
    const uint8_t *s = hd_chunk(b, 0x24), *p, *t;
    if (!s || !(p = hd_index(b, s, (uint32_t)set, 4)))
        return NULL;
    if ((uint32_t)timbre > rd32(p))
        return NULL;
    uint32_t to = rd32(p + 4 + (uint32_t)timbre * 4);
    if (to == 0xffffffffu || (size_t)(s - b->hd) + to + 8 > b->hdsize)
        return NULL;
    t = s + to;
    if (index < t[5] || index > t[6])
        return NULL;
    size_t e = (size_t)(t - b->hd) + rd32(t) + (size_t)t[4] * (size_t)(index - t[5]);
    if (e + 0x12 > b->hdsize)
        return NULL;
    return b->hd + e;
}

/* ------------------------------------------------------------------ voices (SPU2 voices: ADPCM, ADSR) */

typedef struct {
    int32_t level;
    int phase;                 /* 0 off, 1 attack, 2 decay, 3 sustain, 4 release */
    uint32_t counter, inc;
    int32_t step;
    int rate, dec, exp;
} Env;

typedef struct {
    int on;
    int port, seq;             /* seq: the playing sequence's slot (bank * 32 + slot), or -1 */
    uint32_t id, age;
    uint8_t set, timbre, index, excl, prio;
    uint32_t addr, loop;       /* the current ADPCM block, the loop start (SPU byte addresses) */
    int16_t dec[28];
    int pos;                   /* next sample in dec */
    int16_t s1, s2;            /* the ADPCM filter's history */
    int16_t cur, prev;
    int primed, end;           /* end: the block flags ended the sample */
    uint32_t frac, pitch;      /* 0x1000 = one sample per output frame (48 kHz) */
    int32_t voll, volr;        /* 0..0x3fff */
    uint8_t evol, ecurve, epan, raw;   /* the entry's volume, velocity curve, pan; raw: the message gave the pitch */
    uint32_t base;             /* the pitch before bends */
    struct { int32_t cur, step; int32_t n; } vel, pan, bend;   /* (16.16) velocity, pan, bend in 1/128 semitones,
                                                                  each with a slide of n more frames */
    uint16_t adsr1, adsr2;
    Env env;
} Voice;

#define NVOICE 40
static Voice s_v[NVOICE];
static uint32_t s_age;

static void env_set(Env *e, int rate, int dec, int exp) {
    e->rate = rate;
    e->dec = dec;
    e->exp = exp;
    e->counter = 0;
    e->inc = 0x8000;
    int32_t base = 7 - (rate & 3);
    e->step = dec ? ~base : base;
    if (rate < 44)
        e->step <<= 11 - (rate >> 2);
    else if (rate >= 48)
        e->inc = (rate >> 2) - 11 >= 16 ? 0 : 0x8000u >> ((rate >> 2) - 11);
}

static void env_tick(Env *e) {
    uint32_t inc = e->inc;
    int32_t step = e->step;
    if (e->exp) {
        if (e->dec)
            step = (step * e->level) >> 15;
        else if (e->level >= 0x6000) {
            if (e->rate < 40) step >>= 2;
            else if (e->rate >= 44) inc >>= 2;
            else { step >>= 1; inc >>= 1; }
        }
    }
    e->counter += inc;
    if (!(e->counter & 0x8000))
        return;
    e->counter = 0;
    int32_t l = e->level + step;
    e->level = l < 0 ? 0 : l > 0x7fff ? 0x7fff : l;
}

static void voice_env_phase(Voice *v, int phase) {
    v->env.phase = phase;
    switch (phase) {
    case 1: env_set(&v->env, (v->adsr1 >> 8) & 0x7f, 0, v->adsr1 >> 15); break;
    case 2: env_set(&v->env, ((v->adsr1 >> 4) & 0xf) << 2, 1, 1); break;
    case 3: env_set(&v->env, (v->adsr2 >> 6) & 0x7f, (v->adsr2 >> 14) & 1, v->adsr2 >> 15); break;
    case 4: env_set(&v->env, (v->adsr2 & 0x1f) << 2, 1, (v->adsr2 >> 5) & 1); break;
    default: break;
    }
}

static void voice_release(Voice *v) {
    if (v->on && v->env.phase != 4)
        voice_env_phase(v, 4);
}

/* the next ADPCM block into dec */
static void voice_block(Voice *v) {
    static const int f0[5] = {0, 60, 115, 98, 122}, f1[5] = {0, 0, -52, -55, -60};
    if (v->addr + 16 > SPU_BYTES) {
        v->on = 0;
        return;
    }
    const uint8_t *b = s_spu + v->addr;
    int shift = b[0] & 15, filt = (b[0] >> 4) & 7, flags = b[1];
    if (shift > 12) shift = 9;
    if (filt > 4) filt = 4;
    if (flags & 4)
        v->loop = v->addr;
    for (int i = 0; i < 28; i++) {
        int nib = (b[2 + i / 2] >> ((i & 1) * 4)) & 15;
        int32_t s = (int32_t)(int16_t)(nib << 12) >> shift;
        s += (v->s1 * f0[filt] + v->s2 * f1[filt] + 32) >> 6;
        s = s < -32768 ? -32768 : s > 32767 ? 32767 : s;
        v->s2 = v->s1;
        v->s1 = (int16_t)s;
        v->dec[i] = (int16_t)s;
    }
    v->pos = 0;
    if (flags & 1) {   /* the sample's end: loop, or stop */
        v->addr = v->loop;
        if (!(flags & 2))
            v->end = 1;
    } else {
        v->addr += 16;
    }
}

static int16_t voice_next(Voice *v) {
    if (v->pos >= 28) {
        if (v->end) {   /* (the SPU: the end without repeat silences the voice) */
            v->env.level = 0;
            v->on = 0;
            return 0;
        }
        voice_block(v);
    }
    return v->dec[v->pos++];
}

static void stop_port(int port) {
    for (int i = 0; i < NVOICE; i++)
        if (s_v[i].on && s_v[i].port == port)
            s_v[i].on = 0;
}

static int velcurve(int vel, int curve) {
    int c = curve & 15;
    if (c > 9) c = 0;
    if (c >= 6) c -= 6;
    if (vel <= 0) vel = 1;
#define SQ(x) ((x) * (x) / 127 ? (x) * (x) / 127 : 1)
    switch (c) {
    case 1: return 0x80 - vel;
    case 2: return SQ(vel);
    case 3: return 0x80 - SQ(vel);
    case 4: return 0x80 - SQ(0x80 - vel);
    case 5: return SQ(0x80 - vel);
    default: return vel;
    }
#undef SQ
}

/* the voice's SPU volumes and pitch from its velocity, pan and bend (MODHSYN, SE mode: volume = entry volume x
   velocity curve, the channel's volume and expression at 0x80; balance from the message's pan moved by the entry's) */
static void voice_levels(Voice *v) {
    int vol = v->evol * velcurve(v->vel.cur >> 16, v->ecurve);
    int p = (v->pan.cur >> 16) + (int)v->epan - 0x40, l = 0x80, r = 0x80;
    p = p < 0 ? 0 : p > 0x7f ? 0x7f : p;
    int d = p - 0x40;
    if (d > 0) l = d >= 0x3f ? 0 : (0x3f - d) * 0x80 / 0x3f;
    else if (d < 0) r = d < -0x3e ? 0 : (p - 1) * 0x80 / 0x3f;
    v->voll = vol * l >> 7;
    v->volr = vol * r >> 7;
    if (v->voll > 0x3fff) v->voll = 0x3fff;
    if (v->volr > 0x3fff) v->volr = 0x3fff;
    uint32_t pt = v->base;
    if (v->bend.cur && !v->raw)
        pt = (uint32_t)((double)pt * pow(2.0, (double)v->bend.cur / 65536.0 / 1536.0) + 0.5);
    v->pitch = pt > 0x3fff ? 0x3fff : pt;
}

static void slide(int32_t *cur, int32_t *step, int32_t *n, int target, int ms) {
    int32_t frames = ms > 0 ? ms * 48 : 0;
    if (frames <= 0) {
        *cur = target << 16;
        *n = 0;
    } else {
        *step = (int32_t)(((int64_t)(target << 16) - *cur) / frames);
        *n = frames;
    }
}

/* the 0xb0 messages to sounding notes (SEIn, SE sequences): 7 velocity, 0xc / 0xd pan, 0xe / 0xf bend (cents, up /
   down), over a time in ms */
static void note_ctl(int port, uint32_t id, int timbre, int index, int type, int ms, int value) {
    for (int i = 0; i < NVOICE; i++) {
        Voice *v = &s_v[i];
        if (!v->on || v->port != port || v->id != id || v->timbre != timbre || v->index != index)
            continue;
        if (type == 7) slide(&v->vel.cur, &v->vel.step, &v->vel.n, value & 0x7f, ms);
        else if (type == 0xc || type == 0xd) slide(&v->pan.cur, &v->pan.step, &v->pan.n, value & 0xff, ms);
        else if (type == 0xe || type == 0xf) {
            int b = (int)((int16_t)value) * 128 / 100;
            slide(&v->bend.cur, &v->bend.step, &v->bend.n, type == 0xf ? -b : b, ms);
        }
        voice_levels(v);
    }
}

/* an SE note on an HSyn port in SE mode (MODHSYN: the 0x90 / 0xa0 message) */
static int note_on(int port, int seq, uint32_t id, int set, int timbre, int index, int vel, int pan, int pitch) {
    if ((uint32_t)port >= NPORT)
        return -1;
    const Bank *b = &s_port[port];
    const uint8_t *e = setb_entry(b, set, timbre, index);
    if (!e)
        return -1;
    const uint8_t *vg = hd_index(b, hd_chunk(b, 0x20), rd16(e), 8);
    if (!vg || rd32(vg) == 0xffffffffu)
        return -1;
    uint32_t start = b->base + rd32(vg), rate = rd16(vg + 4);
    if (start >= SPU_BYTES || !rate)
        return -1;
    if (e[7])   /* an exclusive group: the port's other notes of the group stop */
        for (int i = 0; i < NVOICE; i++)
            if (s_v[i].on && s_v[i].port == port && s_v[i].excl == e[7])
                voice_release(&s_v[i]);
    /* a free voice, else the quietest of the oldest */
    int best = -1;
    for (int i = 0; i < NVOICE && best < 0; i++)
        if (!s_v[i].on)
            best = i;
    if (best < 0) {
        uint32_t oldest = 0xffffffffu;
        for (int i = 0; i < NVOICE; i++) {
            uint32_t k = s_v[i].age - (s_v[i].env.phase == 4 ? 0x40000000u : 0);
            if (s_v[i].prio <= e[9] && k < oldest) {
                oldest = k;
                best = i;
            }
        }
        if (best < 0)
            return -1;
    }
    Voice *v = &s_v[best];
    memset(v, 0, sizeof *v);
    v->on = 1;
    v->port = port;
    v->seq = seq;
    v->id = id;
    v->age = ++s_age;
    v->set = (uint8_t)set;
    v->timbre = (uint8_t)timbre;
    v->index = (uint8_t)index;
    v->excl = e[7];
    v->prio = e[9];
    v->addr = v->loop = start;
    v->pos = 28;
    v->adsr1 = rd16(e + 0xe);
    v->adsr2 = rd16(e + 0x10);
    /* pitch: the message's own (a raw SPU pitch), or the VAG's rate moved by the entry's transpose and fine tune */
    if (pitch > 0) {
        v->base = (uint32_t)pitch;
        v->raw = 1;
    } else {
        double semis = (double)(int8_t)e[5] + (double)(int8_t)e[6] / 128.0;
        v->base = (uint32_t)(4096.0 * (double)rate / 48000.0 * pow(2.0, semis / 12.0) + 0.5);
    }
    v->evol = e[3];
    v->ecurve = e[2];
    v->epan = e[4];
    v->vel.cur = (vel & 0x7f) << 16;
    v->pan.cur = (pan & 0xff) << 16;
    voice_levels(v);
    voice_env_phase(v, 1);
    return best;
}

/* the 0xa0 message with velocity 0: the port's notes with this id (and timbre / index) are released */
static void note_off(int port, uint32_t id, int timbre, int index) {
    for (int i = 0; i < NVOICE; i++) {
        Voice *v = &s_v[i];
        if (v->on && v->port == port && v->id == id && v->timbre == timbre && v->index == index)
            voice_release(v);
    }
}

int ams_note(int port, uint32_t id, int set, int timbre, int index, int vel, int pan, int pitch) {
    if (vel == 0) {
        note_off(port, id, timbre, index);
        return 0;
    }
    return note_on(port, -1, id, set, timbre, index, vel, pan, pitch < 0 ? 0 : pitch);
}

/* ------------------------------------------------------------------ SE sequences (MODSESQ) */

typedef struct {
    int on;
    int set, seq;
    const uint8_t *sq, *base, *p, *end;    /* the SQ, the sequence's record, where it reads, the SQ's end */
    uint32_t tick, next;
    uint64_t acc;
    int vol, pan, speed;       /* the sequence's */
    int svol, span, sspeed;    /* its set's */
    uint8_t loop[8][2];
} Seq;
static Seq s_seq[NBANK][32];

static uint32_t varlen(Seq *q) {
    uint32_t v = 0;
    for (int i = 0; i < 4 && q->p < q->end; i++) {
        uint8_t c = *q->p++;
        v = v << 7 | (c & 0x7f);
        if (!(c & 0x80))
            break;
    }
    return v;
}

static void skip_varlen(Seq *q) {
    while (q->p < q->end && (*q->p++ & 0x80)) {
    }
}

static int seq_port(int bank, int set) {
    for (int i = 0; i < 32; i++)
        if (s_sq[bank].idport[i][1] != 0xff && s_sq[bank].idport[i][0] == (uint8_t)set)
            return s_sq[bank].idport[i][1];
    return s_sq[bank].port;
}

static void seq_voices_off(int bank, int slot, int hard) {
    for (int i = 0; i < NVOICE; i++)
        if (s_v[i].on && s_v[i].seq == bank * 32 + slot) {
            if (hard) s_v[i].on = 0;
            else voice_release(&s_v[i]);
        }
}

/* one sequence's due events (MODSESQ's player): 1 while it plays on */
static int seq_events(int bank, int slot) {
    Seq *q = &s_seq[bank][slot];
    const uint8_t *Q = q->sq + rd32(q->sq + 0x28);   /* (Sesq: the SQ's own volume and pan at 0x14 / 0x15) */
    int sqvol = Q[0x14], sqpan = Q[0x15];
    while (q->next <= q->tick) {
        if (q->p >= q->end)
            return 0;
        uint8_t st = *q->p++;
        if (!(st & 0x80))
            return 0;
        switch (st & 0xf0) {
        case 0x90: case 0xa0: {
            if (q->p + 3 > q->end) return 0;
            int b1 = q->p[0], b2 = q->p[1], v = q->p[2];
            q->p += 3;
            int vel = v * s_sq[bank].vol * sqvol / 0x3f01 * q->svol * q->vol / 0x3f01;
            if (vel > 0x7f) vel = 0x7f;
            int pan = 0x40 + s_sq[bank].pan + sqpan + q->span + q->pan - 0x100;
            pan = pan > 0x7f ? 0x7f : pan < 0 ? 0 : pan;
            int port = seq_port(bank, q->set);
            if (port != 0xff) {
                if ((st & 0xf0) == 0xa0 && v == 0)
                    note_off(port, 0xf1000000u | (uint32_t)(bank * 32 + slot), b1, b2);
                else
                    note_on(port, bank * 32 + slot, 0xf1000000u | (uint32_t)(bank * 32 + slot), st & 15, b1, b2, vel, pan, 0);
            }
            break;
        }
        case 0xb0: {   /* controllers: velocity, pan and bend slides followed, the others' lengths */
            if (q->p + 3 > q->end) return 0;
            int b1 = q->p[0], b2 = q->p[1], type = q->p[2];
            q->p += 3;
            switch (type) {
            case 7: case 0xc: case 0xd: {
                uint32_t ms = varlen(q);
                if (q->p >= q->end) return 0;
                int val = *q->p++, port = seq_port(bank, q->set);
                if (type == 7) {
                    val = val * s_sq[bank].vol * sqvol / 0x3f01 * q->svol * q->vol / 0x3f01;
                    if (val > 0x7f) val = 0x7f;
                }
                if (port != 0xff)
                    note_ctl(port, 0xf1000000u | (uint32_t)(bank * 32 + slot), b1, b2, type, (int)ms, val);
                break;
            }
            case 0xe: case 0xf: {
                uint32_t ms = varlen(q);
                if (q->p + 2 > q->end) return 0;
                int val = q->p[0] | q->p[1] << 8, port = seq_port(bank, q->set);
                q->p += 2;
                if (port != 0xff)
                    note_ctl(port, 0xf1000000u | (uint32_t)(bank * 32 + slot), b1, b2, type, (int)ms, val);
                break;
            }
            case 0: case 1: skip_varlen(q); q->p += 1; break;
            case 2: break;
            case 3: case 4: skip_varlen(q); q->p += 2; break;
            case 5: case 0x20: case 0x21: q->p += 1; break;
            case 6: case 0xa: case 0xb: skip_varlen(q); skip_varlen(q); break;
            case 0x10: case 0x11: q->p += 2; break;
            case 0x12: case 0x22: skip_varlen(q); break;
            default: rt_log_once("sesqb", "AMSOUND: SE sequence controller %02x", type); return 0;
            }
            break;
        }
        case 0xc0: {
            if (q->p >= q->end) return 0;
            int type = *q->p;
            if (type == 0 || type == 1) {   /* loop: id, target (16-bit), count (0: forever) */
                if (q->p + 5 > q->end) return 0;
                int lid = q->p[1], target = q->p[2] | q->p[3] << 8, count = q->p[4], jump = 1;
                q->p += 5;
                uint8_t *l = NULL;
                for (int i = 0; i < 8 && !l; i++)
                    if (q->loop[i][0] == lid && q->loop[i][1] != 0xff) l = q->loop[i];
                if (l) {
                    if (l[1] != 0 && --l[1] == 0) {
                        l[0] = l[1] = 0xff;
                        jump = 0;
                    }
                } else {
                    for (int i = 0; i < 8 && !l; i++)
                        if (q->loop[i][1] == 0xff) l = q->loop[i];
                    if (l) { l[0] = (uint8_t)lid; l[1] = (uint8_t)count; }
                }
                if (jump) {
                    q->p = q->base + target;
                    if (type == 1)
                        continue;   /* (no time follows) */
                }
            } else if (type == 0x1f) {   /* notes off: timbre, index */
                if (q->p + 3 > q->end) return 0;
                int port = seq_port(bank, q->set);
                if (port != 0xff)
                    note_off(port, 0xf1000000u | (uint32_t)(bank * 32 + slot), q->p[1], q->p[2]);
                q->p += 3;
            } else if (type == 0x10) q->p += 7;
            else if (type == 0x13) q->p += 5;
            else if (type == 0x20 || type == 0x30) q->p += 3;
            else if (type == 0x31) { q->p += 1; skip_varlen(q); q->p += 2; }
            else if (type == 0x7f) q->p += 1;
            else if (type == 0x11 || type == 0x12) q->p += 3;
            else { rt_log_once("sesqc", "AMSOUND: SE sequence command c0 %02x", type); return 0; }
            break;
        }
        case 0xf0:
            if (st == 0xff)
                return 0;   /* the end: its notes play out */
            break;
        default:
            rt_log_once("sesqs", "AMSOUND: SE sequence status %02x", st);
            return 0;
        }
        q->next += varlen(q);
    }
    return 1;
}

int ams_play_se(int bank, int set, int seq) {
    if ((uint32_t)bank >= NBANK || !s_sq[bank].sq || s_sq[bank].size < 0x40)
        return -1;
    const uint8_t *sq = s_sq[bank].sq;
    uint32_t size = s_sq[bank].size, qo = rd32(sq + 0x28);
    if (qo == 0xffffffffu || qo + 0x18 > size)
        return -1;
    const uint8_t *Q = sq + qo;
    if ((uint32_t)set > rd32(Q + 0xc))
        return -1;
    uint32_t tab = qo + 0x10 + rd32(Q + 0x10);
    if (tab + (uint32_t)set * 4 + 4 > size)
        return -1;
    uint32_t so = rd32(sq + tab + (uint32_t)set * 4);
    if (so == 0xffffffffu || qo + so + 12 > size)
        return -1;
    const uint8_t *P = Q + so;
    if ((uint32_t)seq > rd32(P))
        return -1;
    uint32_t st = qo + so + 4 + rd32(P + 4);
    if (st + (uint32_t)seq * 4 + 4 > size)
        return -1;
    uint32_t off = rd32(sq + st + (uint32_t)seq * 4);
    if (off == 0xffffffffu || qo + off + 16 > size)
        return -1;
    const uint8_t *S = Q + off;
    if (rd32(S) == 0xffffffffu || qo + off + rd32(S) >= size)
        return -1;
    int slot = -1;
    for (int i = 0; i < 32 && slot < 0; i++)
        if (!s_seq[bank][i].on)
            slot = i;
    if (slot < 0)
        return -1;
    seq_voices_off(bank, slot, 1);
    Seq *q = &s_seq[bank][slot];
    memset(q, 0, sizeof *q);
    q->on = 1;
    q->set = set;
    q->seq = seq;
    q->sq = sq;
    q->base = S;
    q->p = S + rd32(S);
    q->end = sq + size;
    q->vol = S[4];
    q->pan = S[5];
    q->speed = rd16(S + 6);
    q->svol = P[8];
    q->span = P[9];
    q->sspeed = rd16(P + 10);
    memset(q->loop, 0xff, sizeof q->loop);
    q->next = varlen(q);
    if (!seq_events(bank, slot))
        q->on = 0;
    return slot;
}

void ams_stop_se(int bank, int handle) {
    for (int b = 0; b < NBANK; b++) {
        if (bank != -1 && bank != b)
            continue;
        for (int i = 0; i < 32; i++)
            if (handle < 0 || handle == i) {
                if (s_seq[b][i].on || handle >= 0)
                    seq_voices_off(b, i, 0);
                s_seq[b][i].on = 0;
            }
    }
}

/* ------------------------------------------------------------------ the mix (audio thread) */

void ams_mix(int32_t *acc, int frames) {
    if (!s_lock)
        return;
    plat_mutex_lock(s_lock);
    /* the sequences: 1000 ticks a second at speed 1000 (MODSESQ's tick on AMSOUND's 4.17 ms timer) */
    for (int b = 0; b < NBANK; b++)
        for (int i = 0; i < 32; i++) {
            Seq *q = &s_seq[b][i];
            if (!q->on)
                continue;
            const uint8_t *Q = q->sq + rd32(q->sq + 0x28);
            double rate = 1000.0 * (q->speed / 1000.0) * (q->speed / 1000.0) * (q->sspeed / 1000.0) * (q->sspeed / 1000.0) *
                          (rd16(Q + 0x16) / 1000.0) * (s_sq[b].speed / 1000.0);
            q->acc += (uint64_t)((double)frames * rate * 65536.0);
            while (q->on && q->acc >= 48000ull * 65536ull) {
                q->acc -= 48000ull * 65536ull;
                q->tick++;
                if (!seq_events(b, i))
                    q->on = 0;
            }
        }
    int master = s_master;
    for (int i = 0; i < NVOICE; i++) {
        Voice *v = &s_v[i];
        if (!v->on)
            continue;
        if (v->vel.n > 0 || v->pan.n > 0 || v->bend.n > 0) {   /* slides, a grain at a time (MODHSYN: 240 times a second) */
            int32_t *c[3] = {&v->vel.cur, &v->pan.cur, &v->bend.cur}, *st[3] = {&v->vel.step, &v->pan.step, &v->bend.step};
            int32_t *nn[3] = {&v->vel.n, &v->pan.n, &v->bend.n};
            for (int k = 0; k < 3; k++)
                if (*nn[k] > 0) {
                    int32_t m = *nn[k] < frames ? *nn[k] : frames;
                    *c[k] += *st[k] * m;
                    *nn[k] -= m;
                }
            voice_levels(v);
        }
        int32_t gl = v->voll * master >> 14, gr = v->volr * master >> 14;
        for (int f = 0; f < frames && v->on; f++) {
            while (!v->primed || v->frac >= 0x1000) {
                v->prev = v->cur;
                v->cur = voice_next(v);
                if (!v->primed) { v->primed = 1; v->prev = v->cur; v->frac = 0; }
                else v->frac -= 0x1000;
                if (!v->on) break;
            }
            if (!v->on) break;
            int32_t s = v->prev + (((int32_t)v->cur - v->prev) * (int32_t)v->frac >> 12);
            s = s * v->env.level >> 15;
            acc[f * 2] += s * gl >> 14;
            acc[f * 2 + 1] += s * gr >> 14;
            v->frac += v->pitch;
            /* the envelope */
            env_tick(&v->env);
            if (v->env.phase == 1 && v->env.level >= 0x7fff) voice_env_phase(v, 2);
            else if (v->env.phase == 2 && v->env.level <= (int32_t)(((v->adsr1 & 15) + 1) * 0x800)) voice_env_phase(v, 3);
            else if ((v->env.phase == 4 || (v->env.phase == 3 && v->env.dec)) && v->env.level <= 0) v->on = 0;
        }
    }
    plat_mutex_unlock(s_lock);
}
