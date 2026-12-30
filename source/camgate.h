  // Split off camera gating 
#ifndef POLARIS_CAMGATE_H
#define POLARIS_CAMGATE_H

#include <3ds.h>

// Init on N3DS on helpers is 6x slower
void camGateInit(void);
void camGateReset(void);
// Around CAMU_SetReceiving, start = last frame
void camGateArm(int p, bool start);
// Wait 4ms at most for buffers
void camGateWait(u32 beforeUs);
// True if no camera needs a buffer for that long
bool camGateQuiet(u32 us);

extern volatile bool camGateOn;
void camGateSlow(void);
// For workers
static inline void camGate(void) { if (__builtin_expect(camGateOn, 0)) camGateSlow(); }

#endif
