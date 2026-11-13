/*
 * IPU: the EE's MPEG-2 macroblock decoder, behind the game's movies (Sony's libmpeg under CRI Sofdec).
 *
 * The decoder runs on a host thread of its own, as the real unit runs beside the EE: a command written to
 * IPU_CMD is executed there, reading the bit stream from the input FIFO (fed by DMA channel 4, "to IPU", or by
 * writes to the FIFO register) and writing its output to the output FIFO (drained by DMA channel 3, "from
 * IPU"). When the stream runs dry the command waits, BUSY stays set and IPU_BP shows the FIFO empty, which is
 * how libmpeg knows to start the next DMA; that is the real unit's behaviour, so the game's own decoding loop
 * (motion compensation, picture handling) runs unchanged on the recompiled EE code.
 *
 * Commands: BCLR IDEC BDEC VDEC FDEC SETIQ SETVQ CSC PACK SETTH. VLC tables: ISO/IEC 13818-2 Annex B.
 */
#include <setjmp.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "rt.h"

/* ------------------------------------------------------------------------------------------------ state */

#define INQ 10            /* 2 qwords inside the decoder + the 8-qword FIFO */
#define OUTQ 8

static PlatMutex *M;
static PlatCond *C_dec, *C_guest;
static uint8_t s_in[INQ + 1][16];   /* linear: qword 0 is the oldest; the rest stay zero (bits past the end read 0) */
static int s_in_head, s_in_n;
static uint32_t s_bp;                      /* bit position in the first queued qword */
static uint8_t s_out[OUTQ][16];
static int s_out_head, s_out_n;
static uint32_t s_cmd, s_cmd_valid, s_busy, s_data, s_gen, s_starved;
static uint32_t s_ctrl;                    /* the writable fields: IDP AS IVF QST MP1 PCT */
static uint32_t s_ecd, s_scd, s_cbp;
static uint8_t s_iq[64], s_niq[64];        /* raster order */
static uint16_t s_vqclut[16];
static uint32_t s_th0, s_th1;
static int s_dcpred[3];
static jmp_buf s_abort;
static uint32_t s_complete;                /* DMA channels to signal once M is released */
/* who waits (a condition variable signalled with nobody waiting still costs a system call on the Vita, and woke the
   idle decoder thread for nothing at every command, DMA start and FIFO access) */
static int s_dec_waiting, s_idle_waiting, s_guest_waiting;
#define wake_dec() do { if (s_dec_waiting || (s_idle_waiting && s_cmd_valid)) plat_cond_broadcast(C_dec); } while (0)
#define wake_guest() do { if (s_guest_waiting) plat_cond_broadcast(C_guest); } while (0)
/* for the log: commands run (by kind), qwords in and out, waits for input, guest polls that waited */
static uint32_t s_n_cmd[16], s_n_in, s_n_out, s_n_starve, s_n_poll, s_n_dma3, s_n_dma4;
static int s_idct_ref;   /* IW_IPU_IDCT_REF=1 */
static int s_inline_ok = 1;   /* IW_IPU_THREAD=1: every command on the decoder thread (as before) */
static uint32_t s_n_inline;
static uint64_t s_inline_us;   /* time in the commands run at once (estimated from one in 16) */

static struct { int active, chain, end; uint32_t chcr, madr, qwc, tadr; } d3;
static struct { int active; uint32_t chcr, madr, qwc; } d4;

/* A command runs at once on the guest's thread when it can (the real unit takes microseconds; a hand-over to
   the decoder thread and back costs more than the work: a movie issues thousands of commands a picture). If it
   would have to wait - for input, or for room in the output FIFO - it is undone and given to the decoder
   thread instead, which waits as the unit does. */
static int s_inline;
static jmp_buf s_inline_jb;
typedef struct {
    uint8_t in[INQ + 1][16], out[OUTQ][16];
    int in_head, in_n, out_head, out_n, dcpred[3];
    uint32_t bp, data, ecd, scd, cbp, complete;
    typeof(d3) d3s;
    typeof(d4) d4s;
} Snap;

static const uint8_t s_zigzag[64] = {0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48,
    41, 34, 27, 20, 13, 6, 7, 14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52,
    45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};
static const uint8_t s_altscan[64] = {0, 8, 16, 24, 1, 9, 2, 10, 17, 25, 32, 40, 48, 56, 57, 49, 41, 33, 26, 18, 3,
    11, 4, 12, 19, 27, 34, 42, 50, 58, 35, 43, 51, 59, 20, 28, 5, 13, 6, 14, 21, 29, 36, 44, 52, 60, 37, 45, 53, 61,
    22, 30, 7, 15, 23, 31, 38, 46, 54, 62, 39, 47, 55, 63};
static const uint8_t s_default_iq[64] = {8, 16, 19, 22, 26, 27, 29, 34, 16, 16, 22, 24, 27, 29, 34, 37, 19, 22, 26,
    27, 29, 34, 34, 38, 22, 22, 26, 27, 29, 34, 37, 40, 22, 26, 27, 29, 32, 35, 40, 48, 26, 27, 29, 32, 35, 40, 48,
    58, 26, 27, 29, 34, 38, 46, 56, 69, 27, 29, 35, 38, 46, 56, 69, 83};
static const uint8_t s_qscale_nl[32] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 14, 16, 18, 20, 22, 24, 28, 32, 36, 40,
    44, 48, 52, 56, 64, 72, 80, 88, 96, 104, 112};

/* ------------------------------------------------------------------------------------------------ VLC tables */

/* B-14 / B-15 (code, length without the sign bit), with run and level per entry; then escape, EOB */
static const uint16_t s_b14[113][2] = {
    {0x3, 2}, {0x4, 4}, {0x5, 5}, {0x6, 7}, {0x26, 8}, {0x21, 8}, {0xa, 10}, {0x1d, 12}, {0x18, 12}, {0x13, 12},
    {0x10, 12}, {0x1a, 13}, {0x19, 13}, {0x18, 13}, {0x17, 13}, {0x1f, 14}, {0x1e, 14}, {0x1d, 14}, {0x1c, 14},
    {0x1b, 14}, {0x1a, 14}, {0x19, 14}, {0x18, 14}, {0x17, 14}, {0x16, 14}, {0x15, 14}, {0x14, 14}, {0x13, 14},
    {0x12, 14}, {0x11, 14}, {0x10, 14}, {0x18, 15}, {0x17, 15}, {0x16, 15}, {0x15, 15}, {0x14, 15}, {0x13, 15},
    {0x12, 15}, {0x11, 15}, {0x10, 15}, {0x3, 3}, {0x6, 6}, {0x25, 8}, {0xc, 10}, {0x1b, 12}, {0x16, 13},
    {0x15, 13}, {0x1f, 15}, {0x1e, 15}, {0x1d, 15}, {0x1c, 15}, {0x1b, 15}, {0x1a, 15}, {0x19, 15}, {0x13, 16},
    {0x12, 16}, {0x11, 16}, {0x10, 16}, {0x5, 4}, {0x4, 7}, {0xb, 10}, {0x14, 12}, {0x14, 13}, {0x7, 5}, {0x24, 8},
    {0x1c, 12}, {0x13, 13}, {0x6, 5}, {0xf, 10}, {0x12, 12}, {0x7, 6}, {0x9, 10}, {0x12, 13}, {0x5, 6}, {0x1e, 12},
    {0x14, 16}, {0x4, 6}, {0x15, 12}, {0x7, 7}, {0x11, 12}, {0x5, 7}, {0x11, 13}, {0x27, 8}, {0x10, 13}, {0x23, 8},
    {0x1a, 16}, {0x22, 8}, {0x19, 16}, {0x20, 8}, {0x18, 16}, {0xe, 10}, {0x17, 16}, {0xd, 10}, {0x16, 16},
    {0x8, 10}, {0x15, 16}, {0x1f, 12}, {0x1a, 12}, {0x19, 12}, {0x17, 12}, {0x16, 12}, {0x1f, 13}, {0x1e, 13},
    {0x1d, 13}, {0x1c, 13}, {0x1b, 13}, {0x1f, 16}, {0x1e, 16}, {0x1d, 16}, {0x1c, 16}, {0x1b, 16}, {0x1, 6},
    {0x2, 2}};
static const uint16_t s_b15[113][2] = {
    {0x02, 2}, {0x06, 3}, {0x07, 4}, {0x1c, 5}, {0x1d, 5}, {0x05, 6}, {0x04, 6}, {0x7b, 7}, {0x7c, 7}, {0x23, 8},
    {0x22, 8}, {0xfa, 8}, {0xfb, 8}, {0xfe, 8}, {0xff, 8}, {0x1f, 14}, {0x1e, 14}, {0x1d, 14}, {0x1c, 14},
    {0x1b, 14}, {0x1a, 14}, {0x19, 14}, {0x18, 14}, {0x17, 14}, {0x16, 14}, {0x15, 14}, {0x14, 14}, {0x13, 14},
    {0x12, 14}, {0x11, 14}, {0x10, 14}, {0x18, 15}, {0x17, 15}, {0x16, 15}, {0x15, 15}, {0x14, 15}, {0x13, 15},
    {0x12, 15}, {0x11, 15}, {0x10, 15}, {0x02, 3}, {0x06, 5}, {0x79, 7}, {0x27, 8}, {0x20, 8}, {0x16, 13},
    {0x15, 13}, {0x1f, 15}, {0x1e, 15}, {0x1d, 15}, {0x1c, 15}, {0x1b, 15}, {0x1a, 15}, {0x19, 15}, {0x13, 16},
    {0x12, 16}, {0x11, 16}, {0x10, 16}, {0x05, 5}, {0x07, 7}, {0xfc, 8}, {0x0c, 10}, {0x14, 13}, {0x07, 5},
    {0x26, 8}, {0x1c, 12}, {0x13, 13}, {0x06, 6}, {0xfd, 8}, {0x12, 12}, {0x07, 6}, {0x04, 9}, {0x12, 13},
    {0x06, 7}, {0x1e, 12}, {0x14, 16}, {0x04, 7}, {0x15, 12}, {0x05, 7}, {0x11, 12}, {0x78, 7}, {0x11, 13},
    {0x7a, 7}, {0x10, 13}, {0x21, 8}, {0x1a, 16}, {0x25, 8}, {0x19, 16}, {0x24, 8}, {0x18, 16}, {0x05, 9},
    {0x17, 16}, {0x07, 9}, {0x16, 16}, {0x0d, 10}, {0x15, 16}, {0x1f, 12}, {0x1a, 12}, {0x19, 12}, {0x17, 12},
    {0x16, 12}, {0x1f, 13}, {0x1e, 13}, {0x1d, 13}, {0x1c, 13}, {0x1b, 13}, {0x1f, 16}, {0x1e, 16}, {0x1d, 16},
    {0x1c, 16}, {0x1b, 16}, {0x01, 6}, {0x06, 4}};
static const int8_t s_rl_level[111] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22,
    23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13,
    14, 15, 16, 17, 18, 1, 2, 3, 4, 5, 1, 2, 3, 4, 1, 2, 3, 1, 2, 3, 1, 2, 3, 1, 2, 1, 2, 1, 2, 1, 2, 1, 2, 1, 2, 1, 2,
    1, 2, 1, 2, 1, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
static const int8_t s_rl_run[111] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 3, 3,
    3, 3, 4, 4, 4, 5, 5, 5, 6, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13, 14, 14, 15, 15, 16, 16, 17,
    18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31};

static const uint8_t s_mbai[35][2] = {{0x1, 1}, {0x3, 3}, {0x2, 3}, {0x3, 4}, {0x2, 4}, {0x3, 5}, {0x2, 5}, {0x7, 7},
    {0x6, 7}, {0xb, 8}, {0xa, 8}, {0x9, 8}, {0x8, 8}, {0x7, 8}, {0x6, 8}, {0x17, 10}, {0x16, 10}, {0x15, 10},
    {0x14, 10}, {0x13, 10}, {0x12, 10}, {0x23, 11}, {0x22, 11}, {0x21, 11}, {0x20, 11}, {0x1f, 11}, {0x1e, 11},
    {0x1d, 11}, {0x1c, 11}, {0x1b, 11}, {0x1a, 11}, {0x19, 11}, {0x18, 11}, {0x8, 11}, {0xf, 11}};
static const uint8_t s_cbp_tab[64][2] = {{0x1, 9}, {0xb, 5}, {0x9, 5}, {0xd, 6}, {0xd, 4}, {0x17, 7}, {0x13, 7},
    {0x1f, 8}, {0xc, 4}, {0x16, 7}, {0x12, 7}, {0x1e, 8}, {0x13, 5}, {0x1b, 8}, {0x17, 8}, {0x13, 8}, {0xb, 4},
    {0x15, 7}, {0x11, 7}, {0x1d, 8}, {0x11, 5}, {0x19, 8}, {0x15, 8}, {0x11, 8}, {0xf, 6}, {0xf, 8}, {0xd, 8},
    {0x3, 9}, {0xf, 5}, {0xb, 8}, {0x7, 8}, {0x7, 9}, {0xa, 4}, {0x14, 7}, {0x10, 7}, {0x1c, 8}, {0xe, 6}, {0xe, 8},
    {0xc, 8}, {0x2, 9}, {0x10, 5}, {0x18, 8}, {0x14, 8}, {0x10, 8}, {0xe, 5}, {0xa, 8}, {0x6, 8}, {0x6, 9},
    {0x12, 5}, {0x1a, 8}, {0x16, 8}, {0x12, 8}, {0xd, 5}, {0x9, 8}, {0x5, 8}, {0x5, 9}, {0xc, 5}, {0x8, 8},
    {0x4, 8}, {0x4, 9}, {0x7, 3}, {0xa, 5}, {0x8, 5}, {0xc, 6}};
static const uint8_t s_mv[17][2] = {{0x1, 1}, {0x1, 2}, {0x1, 3}, {0x1, 4}, {0x3, 6}, {0x5, 7}, {0x4, 7}, {0x3, 7},
    {0xb, 9}, {0xa, 9}, {0x9, 9}, {0x11, 10}, {0x10, 10}, {0xf, 10}, {0xe, 10}, {0xd, 10}, {0xc, 10}};
static const uint16_t s_dclum[12][2] = {{0x4, 3}, {0x0, 2}, {0x1, 2}, {0x5, 3}, {0x6, 3}, {0xe, 4}, {0x1e, 5},
    {0x3e, 6}, {0x7e, 7}, {0xfe, 8}, {0x1fe, 9}, {0x1ff, 9}};
static const uint16_t s_dcchr[12][2] = {{0x0, 2}, {0x1, 2}, {0x2, 2}, {0x6, 3}, {0xe, 4}, {0x1e, 5}, {0x3e, 6},
    {0x7e, 7}, {0xfe, 8}, {0x1fe, 9}, {0x3fe, 10}, {0x3ff, 10}};
/* macroblock_type, I / P / B / D pictures: (code, length, flags) */
static const uint8_t s_mbt_i[2][3] = {{0x1, 1, 0x01}, {0x1, 2, 0x11}};
static const uint8_t s_mbt_p[7][3] = {{0x1, 1, 0x0A}, {0x1, 2, 0x02}, {0x1, 3, 0x08}, {0x3, 5, 0x01},
    {0x2, 5, 0x1A}, {0x1, 5, 0x12}, {0x1, 6, 0x11}};
static const uint8_t s_mbt_b[11][3] = {{0x2, 2, 0x0C}, {0x3, 2, 0x0E}, {0x2, 3, 0x04}, {0x3, 3, 0x06},
    {0x2, 4, 0x08}, {0x3, 4, 0x0A}, {0x3, 5, 0x01}, {0x2, 5, 0x1E}, {0x3, 6, 0x1A}, {0x2, 6, 0x16}, {0x1, 6, 0x11}};

/* one look-up table per code: indexed by the next 16 bits, entry = value << 8 | length (0 = no code) */
typedef struct { uint32_t *t; } Vlc;
static Vlc v_b14, v_b15, v_mbai, v_cbp, v_mv, v_dclum, v_dcchr, v_mbt[5];

static void vlc_add(Vlc *v, uint32_t code, int len, uint32_t value) {
    uint32_t first = code << (16 - len), n = 1u << (16 - len);
    for (uint32_t i = 0; i < n; i++)
        v->t[first + i] = value << 8 | (uint32_t)len;
}

static void vlc_new(Vlc *v) { v->t = calloc(65536, sizeof(uint32_t)); }

static void tables_init(void) {
    vlc_new(&v_b14);
    vlc_new(&v_b15);
    for (int i = 0; i < 113; i++) {
        uint32_t val = i < 111 ? (uint32_t)(s_rl_run[i] << 8 | s_rl_level[i]) : i == 111 ? 0xFFFE : 0xFFFF;
        vlc_add(&v_b14, s_b14[i][0], s_b14[i][1], val);
        vlc_add(&v_b15, s_b15[i][0], s_b15[i][1], val);
    }
    vlc_new(&v_mbai);
    for (int i = 0; i < 35; i++)
        vlc_add(&v_mbai, s_mbai[i][0], s_mbai[i][1], i < 33 ? (uint32_t)i + 1 : i == 33 ? 0x23 : 0x22);
    vlc_new(&v_cbp);
    for (int i = 0; i < 64; i++)
        vlc_add(&v_cbp, s_cbp_tab[i][0], s_cbp_tab[i][1], (uint32_t)i);
    vlc_new(&v_mv);
    for (int i = 0; i < 17; i++)
        vlc_add(&v_mv, s_mv[i][0], s_mv[i][1], (uint32_t)i);
    vlc_new(&v_dclum);
    vlc_new(&v_dcchr);
    for (int i = 0; i < 12; i++) {
        vlc_add(&v_dclum, s_dclum[i][0], s_dclum[i][1], (uint32_t)i);
        vlc_add(&v_dcchr, s_dcchr[i][0], s_dcchr[i][1], (uint32_t)i);
    }
    for (int k = 0; k < 5; k++)
        vlc_new(&v_mbt[k]);
    for (int i = 0; i < 2; i++)
        vlc_add(&v_mbt[1], s_mbt_i[i][0], s_mbt_i[i][1], s_mbt_i[i][2]);
    for (int i = 0; i < 7; i++)
        vlc_add(&v_mbt[2], s_mbt_p[i][0], s_mbt_p[i][1], s_mbt_p[i][2]);
    for (int i = 0; i < 11; i++)
        vlc_add(&v_mbt[3], s_mbt_b[i][0], s_mbt_b[i][1], s_mbt_b[i][2]);
    vlc_add(&v_mbt[4], 1, 1, 0x01);   /* D pictures (MPEG-1) */
    for (int i = 0; i < 64; i++) {
        s_iq[s_zigzag[i]] = s_default_iq[s_zigzag[i]];
        s_niq[i] = 16;
    }
    memcpy(s_iq, s_default_iq, 64);
}

/* ------------------------------------------------------------------------------------------------ DMA */

static uint8_t *ram_qw(uint32_t addr) {
    if (addr & 0x80000000u) {
        spr_touch();
        return g_spr + (addr & 0x3FF0);
    }
    addr &= 0x01FFFFF0u;
    return g_ram + addr;
}

/* channel 4 (to the IPU; "d3" here is the input side): the next qwords into the input queue (M held) */
static void d3_fill(void) {
    while (s_in_n < INQ && d3.active) {
        if (d3.qwc == 0) {
            if (!d3.chain || d3.end) {
                d3.active = 0;
                s_complete |= 1u << 3;
                break;
            }
            /* source chain: the next tag */
            uint64_t tag;
            memcpy(&tag, ram_qw(d3.tadr), 8);
            uint32_t qwc = (uint32_t)tag & 0xFFFF, id = (uint32_t)(tag >> 28) & 7, addr = (uint32_t)(tag >> 32);
            switch (id) {
            case 0: d3.madr = addr; d3.end = 1; break;                                         /* refe */
            case 1: d3.madr = d3.tadr + 16; d3.tadr = d3.madr + qwc * 16; break;                /* cnt */
            case 2: d3.madr = d3.tadr + 16; d3.tadr = addr; break;                              /* next */
            case 3: case 4: d3.madr = addr; d3.tadr += 16; break;                               /* ref refs */
            default: d3.madr = d3.tadr + 16; d3.end = 1; break;                                 /* end */
            }
            if ((tag >> 31) & 1 && (d3.chcr & 0x80))
                d3.end = 1;
            d3.qwc = qwc;
            d3.chcr = (d3.chcr & 0xFFFF) | (uint32_t)(tag >> 16 & 0xFFFF0000u);
            continue;
        }
        memcpy(s_in[s_in_n], ram_qw(d3.madr), 16);
        s_in_n++;
        s_n_in++;
        d3.madr += 16;
        d3.qwc--;
        if (d3.qwc == 0 && (!d3.chain || d3.end)) {
            d3.active = 0;
            s_complete |= 1u << 3;
        }
    }
}

/* channel 3 (from the IPU; "d4" here is the output side): the output queue into memory (M held) */
static void d4_drain(void) {
    while (s_out_n && d4.active && d4.qwc) {
        memcpy(ram_qw(d4.madr), s_out[s_out_head], 16);
        s_out_head = (s_out_head + 1) % OUTQ;
        s_out_n--;
        s_n_out++;
        d4.madr += 16;
        if (--d4.qwc == 0) {
            d4.active = 0;
            s_complete |= 1u << 4;
        }
    }
}

void dma_done(int ch);   /* hw.c */

static void flush_complete(void) {
    uint32_t c = s_complete;
    s_complete = 0;
    if (c & 8)
        dma_done(4);   /* the input side done: channel 4, to the IPU */
    if (c & 16)
        dma_done(3);   /* the output side done: channel 3, from the IPU */
}

static void unlock_flush(void) {
    plat_mutex_unlock(M);
    flush_complete();
}

/* ------------------------------------------------------------------------------------------------ bits (decoder thread, M held) */

static void snap_take(Snap *n) {
    memcpy(n->in, s_in, sizeof s_in); memcpy(n->out, s_out, sizeof s_out);
    n->in_head = s_in_head; n->in_n = s_in_n; n->out_head = s_out_head; n->out_n = s_out_n;
    memcpy(n->dcpred, s_dcpred, sizeof s_dcpred);
    n->bp = s_bp; n->data = s_data; n->ecd = s_ecd; n->scd = s_scd; n->cbp = s_cbp; n->complete = s_complete;
    n->d3s = d3; n->d4s = d4;
}
static void snap_restore(const Snap *n) {
    memcpy(s_in, n->in, sizeof s_in); memcpy(s_out, n->out, sizeof s_out);
    s_in_head = n->in_head; s_in_n = n->in_n; s_out_head = n->out_head; s_out_n = n->out_n;
    memcpy(s_dcpred, n->dcpred, sizeof s_dcpred);
    s_bp = n->bp; s_data = n->data; s_ecd = n->ecd; s_scd = n->scd; s_cbp = n->cbp; s_complete = n->complete;
    d3 = n->d3s; d4 = n->d4s;
}

static void wait_dec(void) {
    if (s_inline)
        longjmp(s_inline_jb, 1);   /* on the guest's thread: undo, the decoder thread takes it */
    uint32_t gen = s_gen;
    s_dec_waiting = 1;
    plat_cond_wait(C_dec, M);
    s_dec_waiting = 0;
    if (s_gen != gen)
        longjmp(s_abort, 1);
}

static inline int avail(void) { return s_in_n * 128 - (int)s_bp; }

static void need_slow(int n) {
    d3_fill();
    while (avail() < n) {
        if (s_inline)
            longjmp(s_inline_jb, 1);
        s_starved = 1;
        s_n_starve++;
        if (s_complete) {
            plat_mutex_unlock(M);
            flush_complete();
            plat_mutex_lock(M);
        }
        wake_guest();
        wait_dec();
        d3_fill();
    }
    s_starved = 0;
}

/* (the bit reader's common case inline: a call per field was a good part of a movie's decoding) */
static inline __attribute__((always_inline)) void need(int n) {
    if (avail() < n)
        need_slow(n);
}

static inline uint32_t peek32_nowait(void) {
    uint64_t v;
    memcpy(&v, &s_in[0][0] + (s_bp >> 3), 8);   /* (s_bp < 128: within the first two qwords and the zero tail) */
    v = __builtin_bswap64(v);
    return (uint32_t)(v >> (32 - (s_bp & 7)));
}

static inline uint32_t peek(int n) {
    need(n);
    return peek32_nowait() >> (32 - n);
}

static void skip_qwords(void) {
    while (s_bp >= 128) {
        s_bp -= 128;
        s_in_n--;
        memmove(s_in[0], s_in[1], (size_t)s_in_n * 16);
        memset(s_in[s_in_n], 0, 16);
    }
    d3_fill();
}

static inline __attribute__((always_inline)) void skip(int n) {
    need(n);
    s_bp += (uint32_t)n;
    if (s_bp >= 128)
        skip_qwords();
}

static inline uint32_t getbits(int n) {
    if (n == 0)
        return 0;
    uint32_t v = peek(n);
    skip(n);
    return v;
}

/* a VLC symbol; *len gets its length; -1 = no such code */
static int vlc(const Vlc *v, int *len) {
    need(1);
    for (;;) {
        uint32_t e = v->t[peek32_nowait() >> 16];   /* bits past the end of the queue read as 0 */
        int l = (int)(e & 0xFF);
        if (e && l <= avail()) {
            *len = l;
            skip(l);
            return (int)(e >> 8);
        }
        if (avail() >= 16)
            return -1;            /* no code starts with these bits */
        need(avail() + 1);        /* the code may continue past what has arrived: wait for more */
    }
}

/* ------------------------------------------------------------------------------------------------ output */

static void out_push(const void *data, int nqw) {
    const uint8_t *p = data;
    for (int i = 0; i < nqw; i++) {
        d4_drain();
        while (s_out_n >= OUTQ) {
            wake_guest();
            wait_dec();
            d4_drain();
        }
        memcpy(s_out[(s_out_head + s_out_n) % OUTQ], p + i * 16, 16);
        s_out_n++;
    }
    d4_drain();
}

/* ------------------------------------------------------------------------------------------------ blocks */

#define IDP ((s_ctrl >> 16) & 3)
#define AS ((s_ctrl >> 20) & 1)
#define IVF ((s_ctrl >> 21) & 1)
#define QST ((s_ctrl >> 22) & 1)
#define MP1 ((s_ctrl >> 23) & 1)
#define PCT ((s_ctrl >> 24) & 7)

static uint32_t s_cur_cmd;
static int s_trace;   /* IW_IPU_TRACE: the IPU's own side too */
/* IW_IPU_DUMP: the input queue at the start of each of the last commands, dumped at the first decode error */
static struct { uint32_t cmd, bp, n; uint8_t q[INQ][16]; } s_hist[64];
static int s_hist_i;
static void hist_record(uint32_t c) {
    static int on = -1;
    if (on < 0) on = getenv("IW_IPU_DUMP") != NULL;
    if (!on) return;
    int k = s_hist_i++ & 63;
    s_hist[k].cmd = c; s_hist[k].bp = s_bp; s_hist[k].n = (uint32_t)s_in_n;
    for (int i = 0; i < s_in_n; i++) memcpy(s_hist[k].q[i], s_in[(s_in_head + i) % INQ], 16);
}
/* (for a debugger: the command history and the input queue now, to a file) */
void ipu_debug_dump(const char *path) {
    FILE *f = fopen(path, "wb");
    for (int j = 0; f && j < 64; j++) {
        int k = (s_hist_i + j) & 63;
        fprintf(f, "cmd %08x bp %u n %u :", s_hist[k].cmd, s_hist[k].bp, s_hist[k].n);
        for (uint32_t i = 0; i < s_hist[k].n; i++)
            for (int b = 0; b < 16; b++) fprintf(f, "%02x", s_hist[k].q[i][b]);
        fprintf(f, "\n");
    }
    if (f) {
        fprintf(f, "now bp %u n %u :", s_bp, s_in_n);
        for (int i = 0; i < s_in_n; i++)
            for (int b = 0; b < 16; b++) fprintf(f, "%02x", s_in[(s_in_head + i) % INQ][b]);
        fprintf(f, "\n");
        fclose(f);
    }
}

static void error_at(int line) {
    s_ecd = 1;
    static int n;
    if (n++ < 20)
        rt_log("IPU: decode error (ipu.c:%d) in command %08x, ctrl %08x", line, s_cur_cmd, s_ctrl);
    if (n == 1 && getenv("IW_IPU_DUMP")) {
        FILE *f = fopen(getenv("IW_IPU_DUMP"), "wb");
        for (int j = 0; f && j < 64; j++) {
            int k = (s_hist_i + j) & 63;
            fprintf(f, "cmd %08x bp %u n %u :", s_hist[k].cmd, s_hist[k].bp, s_hist[k].n);
            for (uint32_t i = 0; i < s_hist[k].n; i++)
                for (int b = 0; b < 16; b++) fprintf(f, "%02x", s_hist[k].q[i][b]);
            fprintf(f, "\n");
        }
        if (f) {
            fprintf(f, "now bp %u n %u :", s_bp, s_in_n);
            for (int i = 0; i < s_in_n; i++)
                for (int b = 0; b < 16; b++) fprintf(f, "%02x", s_in[(s_in_head + i) % INQ][b]);
            fprintf(f, "\n");
            fclose(f);
        }
    }
}
#define error() error_at(__LINE__)

/* the coefficients of one block, dequantised, in raster order; 0 = ok */
static int block(int16_t out[64], int intra, int cc, int qscale) {
    int coef[64];
    memset(coef, 0, sizeof coef);
    const uint8_t *scan = AS ? s_altscan : s_zigzag;
    const uint8_t *w = intra ? s_iq : s_niq;
    int i, len, sum = 0;
    if (intra) {
        int size = vlc(cc ? &v_dcchr : &v_dclum, &len), diff = 0;
        if (size < 0) { error(); return -1; }
        if (size) {
            int bits = (int)getbits(size);
            diff = bits < (1 << (size - 1)) ? bits + 1 - (1 << size) : bits;
        }
        s_dcpred[cc] += diff;
        coef[0] = s_dcpred[cc] << (3 - IDP);
        sum = coef[0];
        i = 0;
    } else {
        i = -1;
        /* the first coefficient: "1s" is run 0, level 1 */
        if (peek(1)) {
            skip(1);
            int s = (int)getbits(1);
            int v = ((2 + 1) * w[0] * qscale) / 32;   /* level 1 */
            if (MP1)
                v = (v - 1) | 1;
            coef[0] = s ? -v : v;
            sum += coef[0];
            i = 0;
        }
    }
    const Vlc *tab = intra && IVF ? &v_b15 : &v_b14;
    for (;;) {
        int sym = vlc(tab, &len);
        if (sym < 0) { error(); return -1; }
        if (sym == 0xFFFF)   /* end of block */
            break;
        int run, level;
        if (sym == 0xFFFE) { /* escape */
            run = (int)getbits(6);
            if (MP1) {
                int b = (int)getbits(8);
                if (b == 0) level = (int)getbits(8);
                else if (b == 128) level = (int)getbits(8) - 256;
                else level = (int8_t)b;
            } else {
                level = (int)getbits(12);
                if (level & 0x800) level -= 4096;
            }
            if (!level) { error(); return -1; }
        } else {
            run = sym >> 8;
            level = (int)getbits(1) ? -(sym & 0xFF) : (sym & 0xFF);
        }
        i += run + 1;
        if (i > 63) { error(); return -1; }
        int pos = scan[i];
        int a = level < 0 ? -level : level, v;
        if (intra)
            v = (a * w[pos] * qscale * 2) / 32;
        else
            v = ((2 * a + 1) * w[pos] * qscale) / 32;
        if (MP1 && v)
            v = (v - 1) | 1;   /* oddification */
        if (v > 2047 + (level < 0)) v = 2047 + (level < 0);
        coef[pos] = level < 0 ? -v : v;
        sum += coef[pos];
    }
    if (intra && coef[0] > 2047) coef[0] = 2047;
    if (!MP1 && !(sum & 1))
        coef[63] ^= 1;   /* mismatch control */
    for (int k = 0; k < 64; k++)
        out[k] = (int16_t)coef[k];
    return 0;
}

/* 8x8 inverse DCT (Chen-Wang integer version, as in the MPEG reference software) */
#define W1 2841
#define W2 2676
#define W3 2408
#define W5 1609
#define W6 1108
#define W7 565

static inline int iclp(int v) { return v < -256 ? -256 : v > 255 ? 255 : v; }

static void idct_row(int16_t *b) {
    int x0, x1, x2, x3, x4, x5, x6, x7, x8;
    if (!((x1 = b[4] << 11) | (x2 = b[6]) | (x3 = b[2]) | (x4 = b[1]) | (x5 = b[7]) | (x6 = b[5]) | (x7 = b[3]))) {
        b[0] = b[1] = b[2] = b[3] = b[4] = b[5] = b[6] = b[7] = (int16_t)(b[0] << 3);
        return;
    }
    x0 = (b[0] << 11) + 128;
    x8 = W7 * (x4 + x5); x4 = x8 + (W1 - W7) * x4; x5 = x8 - (W1 + W7) * x5;
    x8 = W3 * (x6 + x7); x6 = x8 - (W3 - W5) * x6; x7 = x8 - (W3 + W5) * x7;
    x8 = x0 + x1; x0 -= x1;
    x1 = W6 * (x3 + x2); x2 = x1 - (W2 + W6) * x2; x3 = x1 + (W2 - W6) * x3;
    x1 = x4 + x6; x4 -= x6; x6 = x5 + x7; x5 -= x7;
    x7 = x8 + x3; x8 -= x3; x3 = x0 + x2; x0 -= x2;
    x2 = (181 * (x4 + x5) + 128) >> 8; x4 = (181 * (x4 - x5) + 128) >> 8;
    b[0] = (int16_t)((x7 + x1) >> 8); b[1] = (int16_t)((x3 + x2) >> 8); b[2] = (int16_t)((x0 + x4) >> 8);
    b[3] = (int16_t)((x8 + x6) >> 8); b[4] = (int16_t)((x8 - x6) >> 8); b[5] = (int16_t)((x0 - x4) >> 8);
    b[6] = (int16_t)((x3 - x2) >> 8); b[7] = (int16_t)((x7 - x1) >> 8);
}

static void idct_col(int16_t *b) {
    int x0, x1, x2, x3, x4, x5, x6, x7, x8;
    if (!((x1 = (b[8 * 4] << 8)) | (x2 = b[8 * 6]) | (x3 = b[8 * 2]) | (x4 = b[8 * 1]) | (x5 = b[8 * 7]) |
          (x6 = b[8 * 5]) | (x7 = b[8 * 3]))) {
        int v = iclp((b[0] + 32) >> 6);
        for (int k = 0; k < 8; k++)
            b[8 * k] = (int16_t)v;
        return;
    }
    x0 = (b[8 * 0] << 8) + 8192;
    x8 = W7 * (x4 + x5) + 4; x4 = (x8 + (W1 - W7) * x4) >> 3; x5 = (x8 - (W1 + W7) * x5) >> 3;
    x8 = W3 * (x6 + x7) + 4; x6 = (x8 - (W3 - W5) * x6) >> 3; x7 = (x8 - (W3 + W5) * x7) >> 3;
    x8 = x0 + x1; x0 -= x1;
    x1 = W6 * (x3 + x2) + 4; x2 = (x1 - (W2 + W6) * x2) >> 3; x3 = (x1 + (W2 - W6) * x3) >> 3;
    x1 = x4 + x6; x4 -= x6; x6 = x5 + x7; x5 -= x7;
    x7 = x8 + x3; x8 -= x3; x3 = x0 + x2; x0 -= x2;
    x2 = (181 * (x4 + x5) + 128) >> 8; x4 = (181 * (x4 - x5) + 128) >> 8;
    b[8 * 0] = (int16_t)iclp((x7 + x1) >> 14); b[8 * 1] = (int16_t)iclp((x3 + x2) >> 14);
    b[8 * 2] = (int16_t)iclp((x0 + x4) >> 14); b[8 * 3] = (int16_t)iclp((x8 + x6) >> 14);
    b[8 * 4] = (int16_t)iclp((x8 - x6) >> 14); b[8 * 5] = (int16_t)iclp((x0 - x4) >> 14);
    b[8 * 6] = (int16_t)iclp((x3 - x2) >> 14); b[8 * 7] = (int16_t)iclp((x7 - x1) >> 14);
}

/* The same two passes written over all eight columns at once (no shortcut for blocks with only a DC term: the
   full formula gives the same numbers there), so that the compiler vectorises them - NEON on the Vita; the row
   pass runs on the transposed block. Results equal idct_row / idct_col exactly. */
static inline __attribute__((always_inline)) void idct_rows_t(int16_t *t) {   /* t: the block transposed */
    for (int c = 0; c < 8; c++) {
        int x0, x1, x2, x3, x4, x5, x6, x7, x8;
        x1 = t[8 * 4 + c] << 11; x2 = t[8 * 6 + c]; x3 = t[8 * 2 + c]; x4 = t[8 * 1 + c];
        x5 = t[8 * 7 + c]; x6 = t[8 * 5 + c]; x7 = t[8 * 3 + c];
        x0 = (t[c] << 11) + 128;
        x8 = W7 * (x4 + x5); x4 = x8 + (W1 - W7) * x4; x5 = x8 - (W1 + W7) * x5;
        x8 = W3 * (x6 + x7); x6 = x8 - (W3 - W5) * x6; x7 = x8 - (W3 + W5) * x7;
        x8 = x0 + x1; x0 -= x1;
        x1 = W6 * (x3 + x2); x2 = x1 - (W2 + W6) * x2; x3 = x1 + (W2 - W6) * x3;
        x1 = x4 + x6; x4 -= x6; x6 = x5 + x7; x5 -= x7;
        x7 = x8 + x3; x8 -= x3; x3 = x0 + x2; x0 -= x2;
        x2 = (181 * (x4 + x5) + 128) >> 8; x4 = (181 * (x4 - x5) + 128) >> 8;
        t[8 * 0 + c] = (int16_t)((x7 + x1) >> 8); t[8 * 1 + c] = (int16_t)((x3 + x2) >> 8);
        t[8 * 2 + c] = (int16_t)((x0 + x4) >> 8); t[8 * 3 + c] = (int16_t)((x8 + x6) >> 8);
        t[8 * 4 + c] = (int16_t)((x8 - x6) >> 8); t[8 * 5 + c] = (int16_t)((x0 - x4) >> 8);
        t[8 * 6 + c] = (int16_t)((x3 - x2) >> 8); t[8 * 7 + c] = (int16_t)((x7 - x1) >> 8);
    }
}

static inline __attribute__((always_inline)) void idct_cols(int16_t *b) {
    for (int c = 0; c < 8; c++) {
        int x0, x1, x2, x3, x4, x5, x6, x7, x8;
        x1 = b[8 * 4 + c] << 8; x2 = b[8 * 6 + c]; x3 = b[8 * 2 + c]; x4 = b[8 * 1 + c];
        x5 = b[8 * 7 + c]; x6 = b[8 * 5 + c]; x7 = b[8 * 3 + c];
        x0 = (b[c] << 8) + 8192;
        x8 = W7 * (x4 + x5) + 4; x4 = (x8 + (W1 - W7) * x4) >> 3; x5 = (x8 - (W1 + W7) * x5) >> 3;
        x8 = W3 * (x6 + x7) + 4; x6 = (x8 - (W3 - W5) * x6) >> 3; x7 = (x8 - (W3 + W5) * x7) >> 3;
        x8 = x0 + x1; x0 -= x1;
        x1 = W6 * (x3 + x2) + 4; x2 = (x1 - (W2 + W6) * x2) >> 3; x3 = (x1 + (W2 - W6) * x3) >> 3;
        x1 = x4 + x6; x4 -= x6; x6 = x5 + x7; x5 -= x7;
        x7 = x8 + x3; x8 -= x3; x3 = x0 + x2; x0 -= x2;
        x2 = (181 * (x4 + x5) + 128) >> 8; x4 = (181 * (x4 - x5) + 128) >> 8;
        int o[8] = {(x7 + x1) >> 14, (x3 + x2) >> 14, (x0 + x4) >> 14, (x8 + x6) >> 14,
                    (x8 - x6) >> 14, (x0 - x4) >> 14, (x3 - x2) >> 14, (x7 - x1) >> 14};
        for (int k = 0; k < 8; k++)
            b[8 * k + c] = (int16_t)(o[k] < -256 ? -256 : o[k] > 255 ? 255 : o[k]);
    }
}

static void idct(int16_t *b) {
    if (s_idct_ref) {   /* IW_IPU_IDCT_REF: the scalar reference (for checking) */
        for (int r = 0; r < 8; r++)
            idct_row(b + r * 8);
        for (int c = 0; c < 8; c++)
            idct_col(b + c);
        return;
    }
    int16_t t[64];
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 8; j++)
            t[j * 8 + i] = b[i * 8 + j];
    idct_rows_t(t);
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 8; j++)
            b[j * 8 + i] = t[i * 8 + j];
    idct_cols(b);
}

/* a macroblock of 6 blocks into raw16 (Y 16x16, Cb 8x8, Cr 8x8); 0 = ok */
static int macroblock(int16_t mb[384], int intra, int cbp, int dct_field, int qscale) {
    int16_t blk[64];
    memset(mb, 0, 384 * sizeof(int16_t));
    for (int b = 0; b < 6; b++) {
        if (!intra && !(cbp & (1 << (5 - b))))
            continue;
        if (block(blk, intra, b < 4 ? 0 : b - 3, qscale))
            return -1;
        idct(blk);
        if (b < 4) {
            int x0 = (b & 1) * 8;
            for (int r = 0; r < 8; r++) {
                int y = dct_field ? (b >> 1) + 2 * r : (b >> 1) * 8 + r;
                memcpy(&mb[y * 16 + x0], &blk[r * 8], 16);
            }
        } else {
            memcpy(&mb[256 + (b - 4) * 64], blk, 128);
        }
    }
    return 0;
}

static int qscale_of(uint32_t qsc) { return QST ? s_qscale_nl[qsc & 31] : (int)(qsc & 31) * 2; }

static void dc_reset(void) { s_dcpred[0] = s_dcpred[1] = s_dcpred[2] = 1 << (7 + IDP); }

/* ------------------------------------------------------------------------------------------------ colour space conversion */

static const int s_dither[4][4] = {{-4, 0, -3, 1}, {2, -2, 3, -1}, {-3, 1, -4, 0}, {3, -1, 2, -2}};

static inline int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

/* raw8 macroblock (Y 256, Cb 64, Cr 64) -> rgb32 (1024 bytes) or rgb16 (512 bytes) */
static int csc(const uint8_t *raw, uint8_t *out, int rgb16, int dither) {
    const int th0 = (int)s_th0, th1 = (int)s_th1;
    for (int y = 0; y < 16; y++) {
        /* a row at a time in simple loops (NEON on the Vita: the compiler vectorises these) */
        int16_t cb[16], cr[16], R[16], G[16], B[16], A[16];
        const uint8_t *Y = raw + y * 16, *cbr = raw + 256 + (y >> 1) * 8, *crr = raw + 320 + (y >> 1) * 8;
        for (int x = 0; x < 16; x++) {
            cb[x] = (int16_t)(cbr[x >> 1] - 128);
            cr[x] = (int16_t)(crr[x >> 1] - 128);
        }
        for (int x = 0; x < 16; x++) {
            int l = (Y[x] - 16) * 149;   /* 1.164 * 128 */
            int r = (l + 204 * cr[x] + 64) >> 7, g = (l - 100 * cr[x] - 50 * cb[x] + 64) >> 7, b = (l + 258 * cb[x] + 64) >> 7;
            r = r < 0 ? 0 : r > 255 ? 255 : r;
            g = g < 0 ? 0 : g > 255 ? 255 : g;
            b = b < 0 ? 0 : b > 255 ? 255 : b;
            int m = r > g ? r : g;
            m = m > b ? m : b;   /* all three under a threshold = the largest under it */
            R[x] = (int16_t)r; G[x] = (int16_t)g; B[x] = (int16_t)b;
            A[x] = (int16_t)(m < th0 ? 0 : m < th1 ? 0x40 : 0x80);
        }
        if (!rgb16) {
            uint8_t *p = out + y * 64;
            for (int x = 0; x < 16; x++) {
                p[x * 4] = (uint8_t)R[x]; p[x * 4 + 1] = (uint8_t)G[x]; p[x * 4 + 2] = (uint8_t)B[x]; p[x * 4 + 3] = (uint8_t)A[x];
            }
        } else {
            for (int x = 0; x < 16; x++) {
                int r = R[x], g = G[x], b = B[x];
                if (dither) {
                    int d = s_dither[y & 3][x & 3];
                    r = clamp255(r + d); g = clamp255(g + d); b = clamp255(b + d);
                }
                uint16_t v = (uint16_t)((r >> 3) | (g >> 3) << 5 | (b >> 3) << 10 | (A[x] ? 0x8000 : 0));
                memcpy(out + (y * 16 + x) * 2, &v, 2);
            }
        }
    }
    return rgb16 ? 32 : 64;
}

/* n bytes of the bit stream; whole qwords copied at once when the reader is on a qword boundary (CSC takes 384 a
   macroblock) */
static void getbytes(uint8_t *dst, int n) {
    while (n >= 16 && s_bp == 0) {
        need(128);
        memcpy(dst, s_in[0], 16);
        s_bp = 128;
        skip_qwords();
        dst += 16;
        n -= 16;
    }
    while (n-- > 0)
        *dst++ = (uint8_t)getbits(8);
}

/* ------------------------------------------------------------------------------------------------ commands */

static void cmd_bdec(uint32_t c) {
    int16_t mb[384];
    skip((int)(c & 0x3F));
    int intra = (c >> 27) & 1, dcr = (c >> 26) & 1, dt = (c >> 25) & 1;
    int qscale = qscale_of(c >> 16);
    int cbp = 0x3F;
    if (dcr)
        dc_reset();
    if (!intra) {
        int len;
        cbp = vlc(&v_cbp, &len);
        if (cbp < 0) { error(); return; }
    }
    s_cbp = (uint32_t)cbp;
    if (macroblock(mb, intra, cbp, dt, qscale))
        return;
    out_push(mb, 48);
}

static void cmd_idec(uint32_t c) {
    int16_t mb[384];
    uint8_t raw[384], rgb[1024];
    skip((int)(c & 0x3F));
    int qsc = (int)(c >> 16) & 31, dtd = (c >> 24) & 1, dte = (c >> 26) & 1, ofm = (c >> 27) & 1;
    dc_reset();
    for (;;) {
        int len, type = vlc(&v_mbt[1], &len);
        if (type < 0) { error(); return; }
        if (type & 0x10)
            qsc = (int)getbits(5);
        int field = dtd ? (int)getbits(1) : 0;
        if (macroblock(mb, 1, 0x3F, field, qscale_of((uint32_t)qsc)))
            return;
        for (int k = 0; k < 384; k++)
            raw[k] = (uint8_t)clamp255(mb[k]);
        out_push(rgb, csc(raw, rgb, ofm, dte));
        /* the next macroblock, or the end of the slice at a start code */
        if (peek(23) == 0) {
            s_scd = 1;
            return;
        }
        int inc = 0;
        for (;;) {
            int v = vlc(&v_mbai, &len);
            if (v < 0) { error(); return; }
            if (v == 0x22) continue;            /* stuffing */
            if (v == 0x23) { inc += 33; continue; }
            inc += v;
            break;
        }
        if (inc > 1)
            dc_reset();
    }
}

static uint32_t cmd_vdec(uint32_t c) {
    skip((int)(c & 0x3F));
    int tbl = (c >> 26) & 3, len = 0, v;
    switch (tbl) {
    case 0:
        v = vlc(&v_mbai, &len);
        if (v < 0) { error(); return 0; }
        return (uint32_t)v | (uint32_t)len << 16;
    case 1: {
        int pct = (int)PCT;
        v = vlc(&v_mbt[pct >= 1 && pct <= 4 ? pct : 1], &len);
        if (v < 0) { error(); return 0; }
        return (uint32_t)v | (uint32_t)len << 16;
    }
    case 2: {
        v = vlc(&v_mv, &len);
        if (v < 0) { error(); return 0; }
        if (v && getbits(1)) {
            v = -v;
            len++;
        } else if (v)
            len++;
        return ((uint32_t)v & 0xFFFF) | (uint32_t)len << 16;
    }
    default:   /* dmvector: 0 -> 0, 10 -> 1, 11 -> -1 */
        if (!getbits(1))
            return 0 | 1u << 16;
        v = getbits(1) ? -1 : 1;
        return ((uint32_t)v & 0xFFFF) | 2u << 16;
    }
}

static void cmd_setiq(uint32_t c) {
    skip((int)(c & 0x3F));
    uint8_t *m = (c >> 27) & 1 ? s_niq : s_iq;
    for (int i = 0; i < 64; i++)
        m[s_zigzag[i]] = (uint8_t)getbits(8);
}

static void cmd_setvq(void) {
    for (int i = 0; i < 16; i++) {
        uint32_t lo = getbits(8), hi = getbits(8);
        s_vqclut[i] = (uint16_t)(lo | hi << 8);
    }
}

static void cmd_csc(uint32_t c) {
    int mbc = (int)(c & 0x7FF), dte = (c >> 26) & 1, ofm = (c >> 27) & 1;
    uint8_t raw[384], rgb[1024];
    for (int n = 0; n < mbc; n++) {
        getbytes(raw, 384);
        out_push(rgb, csc(raw, rgb, ofm, dte));
    }
}

static void cmd_pack(uint32_t c) {
    int mbc = (int)(c & 0x7FF), dte = (c >> 26) & 1, ofm = (c >> 27) & 1;
    uint8_t px[1024], o[512];
    for (int n = 0; n < mbc; n++) {
        for (int k = 0; k < 1024; k++)
            px[k] = (uint8_t)getbits(8);
        if (ofm) {   /* rgb16 */
            for (int i = 0; i < 256; i++) {
                int r = px[i * 4], g = px[i * 4 + 1], b = px[i * 4 + 2];
                if (dte) {
                    int d = s_dither[(i >> 4) & 3][i & 3];
                    r = clamp255(r + d); g = clamp255(g + d); b = clamp255(b + d);
                }
                uint16_t v = (uint16_t)((r >> 3) | (g >> 3) << 5 | (b >> 3) << 10 | (px[i * 4 + 3] ? 0x8000 : 0));
                memcpy(o + i * 2, &v, 2);
            }
            out_push(o, 32);
        } else {     /* indx4: the nearest CLUT entry */
            memset(o, 0, 128);
            for (int i = 0; i < 256; i++) {
                int best = 0, bd = 1 << 30;
                for (int k = 0; k < 16; k++) {
                    int r = (s_vqclut[k] & 31) << 3, g = (s_vqclut[k] >> 5 & 31) << 3, b = (s_vqclut[k] >> 10 & 31) << 3;
                    int d = (r - px[i * 4]) * (r - px[i * 4]) + (g - px[i * 4 + 1]) * (g - px[i * 4 + 1]) +
                            (b - px[i * 4 + 2]) * (b - px[i * 4 + 2]);
                    if (d < bd) { bd = d; best = k; }
                }
                o[i >> 1] |= (uint8_t)(best << ((i & 1) * 4));
            }
            out_push(o, 8);
        }
    }
}

/* the "ipu:" line of the log, every 5 s */
int ipu_report(char *buf, int n) {
    static const char *nm[] = {"BCLR", "IDEC", "BDEC", "VDEC", "FDEC", "SETIQ", "SETVQ", "CSC", "PACK", "SETTH"};
    uint32_t tot = 0;
    for (int i = 0; i < 16; i++) tot += s_n_cmd[i];
    if (!tot && !s_n_dma3 && !s_n_dma4)
        return 0;
    int k = snprintf(buf, n, "ipu:");
    for (int i = 0; i < 10; i++)
        if (s_n_cmd[i])
            k += snprintf(buf + k, n - k, " %s %u", nm[i], s_n_cmd[i]);
    k += snprintf(buf + k, n - k, " | %u at once (%llu ms) | in %u qw, out %u qw, DMA starts %u/%u, starved %u, guest waits %u, busy %u",
                  s_n_inline, (unsigned long long)(s_inline_us / 1000), s_n_in, s_n_out, s_n_dma3, s_n_dma4, s_n_starve, s_n_poll, s_busy);
    s_n_inline = 0;
    s_inline_us = 0;
    memset(s_n_cmd, 0, sizeof s_n_cmd);
    s_n_in = s_n_out = s_n_starve = s_n_poll = s_n_dma3 = s_n_dma4 = 0;
    return k;
}

static void run_command(uint32_t c) {
    s_n_cmd[c >> 28]++;
    s_cur_cmd = c;
    hist_record(c);
    switch (c >> 28) {
    case 0: /* BCLR */
        if (s_trace) rt_log("ipu: BCLR %u (queue had %d, input DMA %s madr %08x qwc %u)", c & 0x7F, s_in_n,
                            d3.active ? "on" : "off", d3.madr, d3.qwc);
        s_in_n = 0;
        memset(s_in, 0, sizeof s_in);
        s_bp = c & 0x7F;
        d3_fill();
        break;
    case 1: cmd_idec(c); break;
    case 2: cmd_bdec(c); break;
    case 3: s_data = cmd_vdec(c); break;
    case 4: /* FDEC */
        skip((int)(c & 0x3F));
        need(32);
        s_data = peek32_nowait();
        break;
    case 5: cmd_setiq(c); break;
    case 6: cmd_setvq(); break;
    case 7: cmd_csc(c); break;
    case 8: cmd_pack(c); break;
    case 9: s_th0 = c & 0x1FF; s_th1 = (c >> 16) & 0x1FF; break;
    default:
        rt_log_once("ipucmd", "IPU: command %08x not known", c);
        break;
    }
}

static void ipu_thread(void *arg) {
    (void)arg;
    plat_mutex_lock(M);
    for (;;) {
        while (!s_cmd_valid) {
            s_idle_waiting = 1;
            plat_cond_wait(C_dec, M);
            s_idle_waiting = 0;
        }
        uint32_t c = s_cmd, gen = s_gen;
        s_cmd_valid = 0;
        if (!setjmp(s_abort))
            run_command(c);
        s_starved = 0;
        if (gen == s_gen)
            s_busy = 0;
        wake_guest();
        unlock_flush();
        kernel_raise_intc(8);   /* IPU */
        plat_mutex_lock(M);
    }
}

/* ------------------------------------------------------------------------------------------------ the EE's side */

void ipu_init(void) {
    s_trace = getenv("IW_IPU_TRACE") != NULL;
    s_inline_ok = getenv("IW_IPU_THREAD") == NULL;
    s_idct_ref = getenv("IW_IPU_IDCT_REF") != NULL;
    M = plat_mutex_create();
    C_dec = plat_cond_create();
    C_guest = plat_cond_create();
    tables_init();
    plat_thread_create("ipu", ipu_thread, NULL, 256, 0);
}

static void reset_locked(void) {
    s_gen++;
    s_cmd_valid = 0;
    s_busy = 0;
    s_in_n = s_out_n = 0;
    s_in_head = s_out_head = 0;
    memset(s_in, 0, sizeof s_in);
    s_bp = 0;
    s_ecd = s_scd = 0;
    s_starved = 0;
    wake_dec();
}

static uint32_t ctrl_value(void) {
    int fp = s_in_n < 2 ? s_in_n : 2;
    return (uint32_t)(s_in_n - fp) | (uint32_t)s_out_n << 4 | s_cbp << 8 | s_ecd << 14 | s_scd << 15 | s_ctrl |
           s_busy << 31;
}

/* a guest poll while the unit works: give the decoder thread a moment instead of spinning on the register */
static void busy_wait(void) {
    if (s_busy && !s_starved) {
        s_n_poll++;
        s_guest_waiting++;
        plat_cond_timedwait_us(C_guest, M, 200);
        s_guest_waiting--;
    }
}

uint64_t ipu_read64(uint32_t a) {
    uint64_t v = 0;
    plat_mutex_lock(M);
    switch (a & 0x30) {
    case 0x00: /* IPU_CMD */
        busy_wait();
        v = s_data | (uint64_t)s_busy << 63;
        break;
    case 0x10: v = ctrl_value(); break;
    case 0x20: { /* IPU_BP */
        int fp = s_in_n < 2 ? s_in_n : 2;
        v = s_bp | (uint32_t)(s_in_n - fp) << 8 | (uint32_t)fp << 16;
        break;
    }
    case 0x30: /* IPU_TOP */
        if (!s_busy || s_starved)
            d3_fill();
        if (avail() >= 32)
            v = peek32_nowait();
        else
            v = peek32_nowait() | 1ull << 63;
        if (s_busy && !s_starved)
            v |= 1ull << 63;
        break;
    }
    unlock_flush();
    return v;
}

void ipu_write32(uint32_t a, uint32_t v) {
    plat_mutex_lock(M);
    switch (a & 0x30) {
    case 0x00: { /* IPU_CMD */
        int was_busy = s_busy || s_cmd_valid;
        if (was_busy)
            rt_log_once("ipubusy", "IPU: command %08x written while busy", v);
        s_cmd = v;
        s_busy = 1;
        s_ecd = s_scd = 0;
        if ((v >> 28) == 3 || (v >> 28) == 4)
            s_data = 0;
        if (!was_busy && s_inline_ok) {
            Snap sn;
            uint64_t t0 = (s_n_inline & 15) == 0 ? rt_now_us() : 0;   /* (one in 16 timed) */
            snap_take(&sn);
            s_inline = 1;
            if (!setjmp(s_inline_jb)) {
                run_command(v);
                if (t0)
                    s_inline_us += (rt_now_us() - t0) * 16;
                s_inline = 0;
                s_busy = 0;
                s_starved = 0;
                s_n_inline++;
                wake_guest();
                unlock_flush();
                kernel_raise_intc(8);   /* IPU */
                return;
            }
            s_inline = 0;
            snap_restore(&sn);
        }
        s_cmd_valid = 1;
        wake_dec();
        break;
    }
    case 0x10: /* IPU_CTRL */
        if (v & 0x40000000)
            reset_locked();
        s_ctrl = v & 0x07F30000u;
        break;
    default:
        break;
    }
    unlock_flush();
}

/* the FIFOs: in at 0x10007010, out at 0x10007000 */
void ipu_fifo_write(const Q *q) {
    plat_mutex_lock(M);
    if (s_in_n < INQ) {
        memcpy(s_in[s_in_n], q, 16);
        s_in_n++;
    } else
        rt_log_once("ipufifo", "IPU: input FIFO overflow");
    wake_dec();
    unlock_flush();
}

void ipu_fifo_read(Q *q) {
    plat_mutex_lock(M);
    for (int tries = 0; !s_out_n && s_busy && tries < 50; tries++)
        s_guest_waiting++;
        plat_cond_timedwait_us(C_guest, M, 200);
        s_guest_waiting--;
    if (s_out_n) {
        memcpy(q, s_out[s_out_head], 16);
        s_out_head = (s_out_head + 1) % OUTQ;
        s_out_n--;
        wake_dec();
    } else
        memset(q, 0, 16);
    unlock_flush();
}

/* DMA channels 4 (to the IPU: the input side, "d3" here) and 3 (from it: the output side, "d4"): started by a
   CHCR write with STR (hw.c). (PS2: D3 at 0x1000B000 is IPU_FROM, D4 at 0x1000B400 is IPU_TO.) */
void ipu_dma_start(int ch, uint32_t chcr, uint32_t madr, uint32_t qwc, uint32_t tadr) {
    plat_mutex_lock(M);
    if (ch == 4) {
        if (s_trace) rt_log("ipu: input DMA start madr %08x qwc %u tadr %08x chcr %08x (queue %d, bp %u, command %s)", madr,
                            qwc & 0xFFFF, tadr, chcr, s_in_n, s_bp, s_cmd_valid ? "pending" : s_busy ? "running" : "none");
        s_n_dma3++;
        /* MADR / QWC / TADR as the channel has them now: written by the guest (ipu_dma_write) or where a stopped
           transfer got to (a CHCR write with STR alone resumes it, as libipu does) */
        (void)madr; (void)qwc; (void)tadr;
        d3.chcr = chcr;
        d3.chain = ((chcr >> 2) & 3) == 1;
        /* chain mode resumed with qwords left: after them, the next tag at TADR, unless CHCR's TAG has IRQ with
           TIE set (as PCSX2 resumes it; libmpeg restarts with TAG 0 and expects the chain to go on) */
        d3.end = d3.chain && d3.qwc > 0 && (chcr >> 31) && (chcr & 0x80);
        d3.active = 1;
        d3_fill();
    } else {
        s_n_dma4++;
        (void)madr; (void)qwc;
        d4.chcr = chcr;
        d4.active = d4.qwc != 0;
        if (!d4.active)
            s_complete |= 1u << 4;
        d4_drain();
    }
    wake_dec();
    unlock_flush();
}

/* live values of the channels' registers: reg = offset in the channel block (0 CHCR, 0x10 MADR, 0x20 QWC, 0x30 TADR) */
int ipu_dma_reg(int ch, uint32_t reg, uint32_t *v) {
    plat_mutex_lock(M);
    int ok = 1;
    if (ch == 4) {
        switch (reg) {
        case 0x00: *v = d3.active ? (d3.chcr | 0x100) : (d3.chcr & ~0x100u); break;
        case 0x10: *v = d3.madr; break;
        case 0x20: *v = d3.qwc; break;
        case 0x30: *v = d3.tadr; break;
        default: ok = 0; break;
        }
    } else {
        switch (reg) {
        case 0x00: *v = d4.active ? (d4.chcr | 0x100) : (d4.chcr & ~0x100u); break;
        case 0x10: *v = d4.madr; break;
        case 0x20: *v = d4.qwc; break;
        default: ok = 0; break;
        }
    }
    plat_mutex_unlock(M);
    return ok;
}

/* any write to the channels' registers: kept, so that reading them back gives what was written (libipu's
   sceIpuStopDMA reads CHCR / MADR / QWC / TADR of a channel set up but not started, and sceIpuRestartDMA writes
   them back with STR) */
void ipu_dma_write(int ch, uint32_t reg, uint32_t v) {
    plat_mutex_lock(M);
    if (ch == 4) {
        switch (reg) {
        case 0x00: d3.chcr = v; break;
        case 0x10: if (!d3.active) d3.madr = v; break;
        case 0x20: if (!d3.active) d3.qwc = v & 0xFFFF; break;
        case 0x30: if (!d3.active) d3.tadr = v; break;
        }
    } else {
        switch (reg) {
        case 0x00: d4.chcr = v; break;
        case 0x10: if (!d4.active) d4.madr = v; break;
        case 0x20: if (!d4.active) d4.qwc = v & 0xFFFF; break;
        }
    }
    plat_mutex_unlock(M);
}

/* a CHCR write without STR while a transfer runs: stop it */
void ipu_dma_stop(int ch) {
    plat_mutex_lock(M);
    if (s_trace && ch == 4) rt_log("ipu: input DMA stop at madr %08x qwc %u (queue %d, bp %u)", d3.madr, d3.qwc, s_in_n, s_bp);
    if (ch == 4)
        d3.active = 0;
    else
        d4.active = 0;
    plat_mutex_unlock(M);
}
