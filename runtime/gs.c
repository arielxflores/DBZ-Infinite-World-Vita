/*
 * GS: the privileged registers (display set-up, CSR) and the GIF packets (drawing).
 * First version: registers are kept and the GIF stream is parsed and counted, nothing is drawn yet. The
 * renderer (from the Tenkaichi 3 port's GS layer, then its Vita GPU back end) plugs in at gs_gif_packet.
 */
#include <string.h>
#include "rt.h"

static uint64_t s_priv[0x2000 / 8];
static uint32_t s_csr;
static int s_field;
static uint64_t s_gif_qw, s_gif_packets, s_prims;
static uint32_t s_last_report;

uint32_t gs_priv_read32(uint32_t a) {
    a &= 0x1FFF;
    if (a == 0x1000 || a == 0x1004) {
        /* CSR: FIFO empty, FIELD, VSINT once a VBLANK went by */
        uint32_t v = s_csr | (2u << 14) | ((uint32_t)s_field << 13) | (0x1Bu << 16) | (0x55u << 24);
        return a == 0x1000 ? v : 0;
    }
    uint64_t v = s_priv[a >> 3];
    return (a & 4) ? (uint32_t)(v >> 32) : (uint32_t)v;
}

void gs_priv_write64(uint32_t a, uint64_t v) {
    a &= 0x1FF8;
    if (a == 0x1000) {   /* CSR: writing 1 clears an event bit; RESET */
        s_csr &= ~((uint32_t)v & 0x1F);
        if (v & 0x200)
            s_csr = 0;
        return;
    }
    if (s_priv[a >> 3] != v)
        LOGV("GS priv %04x = %016llx", a, (unsigned long long)v);
    s_priv[a >> 3] = v;
}

/* SIGNAL / FINISH register writes: the CSR event bits, and the GS interrupt when IMR lets it through */
uint32_t kernel_gs_imr(void);
void gs_csr_event(uint32_t bits) {
    s_csr |= bits;
    uint32_t imr = kernel_gs_imr();
    if ((bits & 1 && !(imr & 0x100)) || (bits & 2 && !(imr & 0x200)))
        kernel_raise_intc(0);
}

uint32_t GsRef_ReadImage(uint8_t *dst, uint32_t bytes);
/* GS -> EE: the pixels of the current local -> host transfer (VIF1 FIFO reads, DMA channel 1 towards memory) */
uint32_t gs_readback(uint8_t *dst, uint32_t bytes) {
#ifdef IW_GSREF
    uint32_t n = GsRef_ReadImage(dst, bytes);
#else
    uint32_t n = 0;
#endif
    if (n < bytes)
        memset(dst + n, 0, bytes - n);
    return bytes;
}

void gs_set_crt(int interlace, int mode, int field) {
    rt_log("SetGsCrt(interlace %d, mode %d, field %d)", interlace, mode, field);
}

void gs_vblank(void) {
    s_csr |= 8;   /* VSINT */
    s_field ^= 1;
    if (g_frame_count - s_last_report >= 250) {
        s_last_report = g_frame_count;
        rt_log("GS: frame %u, %llu GIF packets, %llu qwords, %llu primitives so far; DISPFB1 %llx DISPFB2 %llx",
               g_frame_count, (unsigned long long)s_gif_packets, (unsigned long long)s_gif_qw,
               (unsigned long long)s_prims, (unsigned long long)s_priv[0x70 >> 3], (unsigned long long)s_priv[0x90 >> 3]);
    }
}

#ifdef IW_GSREF
/* the reference renderer (host builds): runtime/gsref, from the Tenkaichi 3 port */
void GsRef_Gif(const uint8_t *p, uint32_t qwc);
void GsRef_Vif1(const uint32_t *w, uint32_t count);
void GsRef_FrameEnd(void);
int GsRef_On(void);
static int s_ref;
static uint32_t s_ref_frame;
static int s_ref_drawn;
/* a frame ends at the first transfer after a vertical blank (on the game's thread, as the drawing) */
static void ref_frame_check(void) {
    if (s_ref_frame != g_frame_count) {
        s_ref_frame = g_frame_count;
        if (s_ref_drawn)
            GsRef_FrameEnd();
        s_ref_drawn = 0;
    }
}
int gs_ref_vif1(const uint32_t *w, uint32_t n) {
    if (!s_ref)
        return 0;
    ref_frame_check();
    s_ref_drawn = 1;
    int was = g_perf_where;
    g_perf_where = PERF_GS;
    GsRef_Vif1(w, n);
    g_perf_where = was;
    return 1;
}
#else
int gs_ref_vif1(const uint32_t *w, uint32_t n) { (void)w; (void)n; return 0; }
#endif

void gs_init(void) {
#ifdef IW_GSREF
    s_ref = GsRef_On();
    if (s_ref)
        rt_log("GS: reference renderer on");
#endif
}

void gs_gif_packet(const uint8_t *data, uint32_t qwc, int path) {
    (void)path;
    s_gif_qw += qwc;
#ifdef IW_GSREF
    if (s_ref) {
        ref_frame_check();
        s_ref_drawn = 1;
        int was = g_perf_where;
        g_perf_where = PERF_GS;
        GsRef_Gif(data, qwc);
        g_perf_where = was;
    }
#endif
    uint32_t i = 0;
    while (i < qwc) {
        uint64_t tag[2];
        memcpy(tag, data + i * 16, 16);
        uint32_t nloop = (uint32_t)(tag[0] & 0x7FFF);
        uint32_t flg = (uint32_t)(tag[0] >> 58) & 3;
        uint32_t nreg = (uint32_t)(tag[0] >> 60) & 15;
        if (!nreg)
            nreg = 16;
        int pre = (tag[0] >> 46) & 1;
        s_gif_packets++;
        if (pre)
            s_prims++;
        i++;
        uint32_t n;
        if (flg == 0)
            n = nloop * nreg;
        else if (flg == 1)
            n = (nloop * nreg + 1) / 2;
        else
            n = nloop;
        i += n;
    }
}
