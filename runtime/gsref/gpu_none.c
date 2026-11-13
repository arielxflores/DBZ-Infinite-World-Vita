/* No GPU back end: the stubs the GS front end calls. */
#include <stdint.h>
#include "gs_internal.h"
void GsGpu_PagesMoved(uint32_t delta) { (void)delta; }
int GsGpu_ReadFrame(uint32_t fbp, uint8_t *rgba) { (void)fbp; (void)rgba; return 0; }
int GsGpu_Snapshot(uint32_t fbp) { (void)fbp; return 0; }
int GsGpu_Init(void) { return 0; }
void GsGpu_Draw(int type, int ctx, const GsVertex *v) { (void)type; (void)ctx; (void)v; }
void GsGpu_DrawVu0(int layer, int ctx, const float *v, uint32_t n, const float *k) { (void)layer; (void)ctx; (void)v; (void)n; (void)k; }
void GsGpu_DrawVu4(int ctx, const float *v, uint32_t n, const float *k) { (void)ctx; (void)v; (void)n; (void)k; }
void GsGpu_DrawVu6(int ctx, const float *v, uint32_t n, const float *k) { (void)ctx; (void)v; (void)n; (void)k; }
void GsGpu_Native(int effect) { (void)effect; }
void GsGpu_FrameEnd(void) {}
void GsGpu_FbUpload(int second) { (void)second; }
void GsGpu_Transfer(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint8_t *src) { (void)src; (void)dbp; (void)dbw; (void)dpsm; (void)x; (void)y; (void)w; (void)h; }
void GsGpu_ReadBack(uint32_t sbp, uint32_t sbw, uint32_t spsm, uint32_t x, uint32_t y, uint32_t w, uint32_t h) { (void)sbp; (void)sbw; (void)spsm; (void)x; (void)y; (void)w; (void)h; }
