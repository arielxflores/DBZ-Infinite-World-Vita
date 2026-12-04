/*
 * VIF0 / VIF1: the commands in a DMA stream. First version: the stream is followed (so that data and commands
 * stay in step across transfers), DIRECT / DIRECTHL go to the GS, UNPACK and MPG fill VU memory; VU programs
 * (MSCAL ...) are counted but not run yet.
 */
#include <string.h>
#include "rt.h"
#include "pc_debug.h"

typedef struct Vif {
    int unit;
    uint32_t cmd;        /* command waiting for data, or 0 */
    uint32_t need;       /* words still to come for it */
    uint32_t got;
    uint32_t addr;       /* UNPACK / MPG destination */
    uint32_t cl, wl, num_left;
    uint32_t buf[4096 * 4 + 4];
    uint32_t mscal;
    uint32_t row[4], col[4], mask, mode;
    uint32_t base, ofst, top, tops, itop;
} Vif;

static Vif s_vif[2] = {{.unit = 0}, {.unit = 1}};

static uint32_t unpack_words(uint32_t cmd, uint32_t num, uint32_t cl, uint32_t wl) {
    uint32_t vn = (cmd >> 26) & 3, vl = (cmd >> 24) & 3;
    if (num == 0)
        num = 256;
    /* with CL < WL ("filling") fewer data than vectors are read */
    uint32_t n = num;
    if (wl > cl && cl) {
        uint32_t full = num / wl, rest = num % wl;
        n = full * cl + (rest < cl ? rest : cl);
    }
    uint32_t bits = (32u >> vl) * (vn + 1);
    if (vn == 3 && vl == 3)
        bits = 16;
    return (n * bits + 31) / 32;
}

static void do_unpack(Vif *v, uint32_t cmd, const uint32_t *d) {
    uint8_t *mem = v->unit ? g_vu1mem : g_vu0mem;
    uint32_t memsize = v->unit ? 0x4000 : 0x1000;
    uint32_t num = (cmd >> 16) & 0xFF;
    if (num == 0)
        num = 256;
    uint32_t addr = (cmd & 0x3FF) * 16;
    if (cmd & 0x8000)
        addr += v->unit ? v->tops * 16 : 0;
    int usn = (cmd >> 14) & 1;
    uint32_t vn = (cmd >> 26) & 3, vl = (cmd >> 24) & 3;
    const uint8_t *src = (const uint8_t *)d;
    uint32_t cl = v->cl ? v->cl : 1, wl = v->wl ? v->wl : 1;
    uint32_t cycle = 0;
    for (uint32_t i = 0; i < num; i++) {
        uint32_t out[4] = {0, 0, 0, 0};
        int fill = (wl > cl) && (cycle >= cl);
        if (!fill) {
            uint32_t comps = vn + 1;
            for (uint32_t k = 0; k < (vn == 3 && vl == 3 ? 1 : comps); k++) {
                uint32_t x;
                if (vn == 3 && vl == 3) {   /* V4-5 */
                    uint16_t h;
                    memcpy(&h, src, 2);
                    src += 2;
                    out[0] = (h & 0x1F) << 3;
                    out[1] = ((h >> 5) & 0x1F) << 3;
                    out[2] = ((h >> 10) & 0x1F) << 3;
                    out[3] = ((h >> 15) & 1) << 7;
                    break;
                }
                if (vl == 0) { memcpy(&x, src, 4); src += 4; }
                else if (vl == 1) { uint16_t h; memcpy(&h, src, 2); src += 2; x = usn ? h : (uint32_t)(int32_t)(int16_t)h; }
                else { uint8_t b = *src++; x = usn ? b : (uint32_t)(int32_t)(int8_t)b; }
                out[k] = x;
            }
            if (vn == 0)
                out[1] = out[2] = out[3] = out[0];
        }
        if (addr + 16 <= memsize)
            memcpy(mem + addr, out, 16);
        addr = (addr + 16) & (memsize - 1);
        cycle++;
        if (cycle >= wl) {
            if (cl > wl)
                addr = (addr + (cl - wl) * 16) & (memsize - 1);
            cycle = 0;
        }
    }
}

static void finish(Vif *v) {
    uint32_t cmd = v->cmd;
    uint32_t op = (cmd >> 24) & 0x7F;
    if (op == 0x50 || op == 0x51) {   /* DIRECT / DIRECTHL */
        gs_gif_packet((const uint8_t *)v->buf, v->got / 4, 2);
    } else if (op == 0x4A) {          /* MPG */
        uint8_t *code = v->unit ? g_vu1code : g_vu0code;
        uint32_t size = v->unit ? 0x4000 : 0x1000;
        uint32_t addr = (cmd & 0xFFFF) * 8;
        if (addr + v->got * 4 <= size)
            memcpy(code + addr, v->buf, v->got * 4);
    } else if (op >= 0x60) {          /* UNPACK */
        do_unpack(v, cmd, v->buf);
    } else if (op == 0x30) {
        memcpy(v->row, v->buf, 16);
    } else if (op == 0x31) {
        memcpy(v->col, v->buf, 16);
    } else if (op == 0x20) {
        v->mask = v->buf[0];
    }
    v->cmd = 0;
}

static void vif_words(Vif *v, const uint32_t *w, uint32_t n) {
    uint32_t i = 0;
    while (i < n) {
        if (v->cmd) {
            uint32_t take = n - i < v->need ? n - i : v->need;
            if (v->got + take <= sizeof v->buf / 4)
                memcpy(v->buf + v->got, w + i, take * 4);
            v->got += take;
            v->need -= take;
            i += take;
            if (!v->need)
                finish(v);
            continue;
        }
        uint32_t cmd = w[i++];
        uint32_t op = (cmd >> 24) & 0x7F;
        uint32_t imm = cmd & 0xFFFF;
        uint32_t num = (cmd >> 16) & 0xFF;
        switch (op) {
        case 0x00: break;                                   /* NOP */
        case 0x01: v->cl = imm & 0xFF; v->wl = (imm >> 8) & 0xFF; break;   /* STCYCL */
        case 0x02: v->ofst = imm & 0x3FF; break;            /* OFFSET */
        case 0x03: v->base = imm & 0x3FF; v->tops = v->base; break;   /* BASE */
        case 0x04: v->itop = imm & 0x3FF; break;            /* ITOP */
        case 0x05: v->mode = imm & 3; break;                /* STMOD */
        case 0x06: case 0x07: case 0x10: case 0x11: case 0x13: break;   /* MSKPATH3 MARK FLUSHE FLUSH FLUSHA */
        case 0x14: case 0x15: case 0x17:                    /* MSCAL MSCALF MSCNT */
            v->mscal++;
            if (v->unit == 0)
                rt_log_once("vif0mscal", "VIF0 starts a VU0 microprogram at %04x (not run)", imm * 8);
            break;
        case 0x20: v->cmd = cmd; v->need = 1; v->got = 0; break;           /* STMASK */
        case 0x30: case 0x31: v->cmd = cmd; v->need = 4; v->got = 0; break;   /* STROW STCOL */
        case 0x4A: v->cmd = cmd; v->need = (num ? num : 256) * 2; v->got = 0; break;   /* MPG */
        case 0x50: case 0x51: v->cmd = cmd; v->need = (imm ? imm : 65536) * 4; v->got = 0; break;
        default:
            if (op >= 0x60) {
                v->cmd = cmd;
                v->need = unpack_words(cmd, num, v->cl, v->wl);
                v->got = 0;
                if (!v->need)
                    finish(v);
            } else
                rt_log_once("vifcmd", "VIF%d: unknown command %08x", v->unit, cmd);
            break;
        }
    }
}

int gs_ref_vif1(const uint32_t *w, uint32_t n);
#ifdef IW_PC_DEBUG
extern void hw_chain_put(uint32_t step, uint32_t tadr, uint64_t tag, const uint8_t *tp, const uint8_t *dp, uint32_t chcr, int ch, int drop, int mix);   /* (hw.c, build 260: the tags' ring) */
#endif
uint32_t vif1_transfer(const uint32_t *data, uint32_t qwc) {
#ifdef IW_PC_DEBUG
    {   /* (build 260, PC: in the tags' ring too, tag address fffffff1) */
        extern volatile uint32_t g_task_steps;
        hw_chain_put(g_task_steps, 0xfffffff1u, qwc, NULL, (const uint8_t *)data, 0, 1, 0, 0);
    }
#endif
    if (gs_ref_vif1(data, qwc ? qwc * 4 : 2))
        return 0;
    vif_words(&s_vif[1], data, qwc ? qwc * 4 : 2);
    return 0;
}

uint32_t vif0_transfer(const uint32_t *data, uint32_t qwc) {
    vif_words(&s_vif[0], data, qwc ? qwc * 4 : 2);
    return 0;
}
