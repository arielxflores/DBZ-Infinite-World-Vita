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
void ScrXfade_RequestCapture(void) {}
void ScrXfade_Start(int request, uint32_t seconds) { (void)request; (void)seconds; }
