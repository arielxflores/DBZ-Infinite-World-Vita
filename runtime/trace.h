/* A timeline of what the threads did, for a short window (IW_TRACE_AT=seconds[,seconds...], IW_TRACE_MS=length):
   the events in the log as "tr:" lines, for tools/prof/timeline.py. Off unless asked for: one load and a branch. */
#pragma once
#include <stdint.h>
extern volatile int g_tr_on;
void tr_ev_(uint8_t type, uint8_t a, uint32_t b);
static inline void tr_ev(uint8_t type, uint8_t a, uint32_t b) {
    if (__builtin_expect(g_tr_on, 0))
        tr_ev_(type, a, b);
}
void tr_tick(void);   /* (the timer thread, often: starts and ends the windows, writes the events out) */
