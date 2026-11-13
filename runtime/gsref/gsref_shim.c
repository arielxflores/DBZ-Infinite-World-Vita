/* What the Tenkaichi 3 port's GS files expect from the rest of that port, for the reference renderer here. */
#include <stdint.h>
#include "gs_internal.h"
int gGsMainFbp = -1;
int gPortResim = 0;
int gsSkipFrame = 0;
volatile uint32_t gPortDataStripped = 0;
unsigned long long gPortSleptNs;
unsigned gGpuNewTex, gGpuNewTexPixels, gGpuNewPipes;
uint64_t gGpuTexNs, gGpuPipeNs, gGpuEndNs;
void GsGpu_PagesMoved(uint32_t delta) { (void)delta; }
void ScrXfade_RequestCapture(void) {}
void ScrXfade_Start(int request, uint32_t seconds) { (void)request; (void)seconds; }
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
