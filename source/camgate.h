  // Split off camera gating 
#ifndef POLARIS_CAMGATE_H
#define POLARIS_CAMGATE_H

#include <3ds.h>

// Init on N3DS on helpers is 6x slower
void camGateInit(void);
void camGateReset(void);
// Pause cameras on C1 only for 2 camera modes, helps with bandwidth issues
void camGatePause(bool on);
// Around CAMU_SetReceiving, start = last frame
void camGateArm(int p, bool start);
// Hold until a frame arrives
void camGateHold(bool on);
// Time between frames
u32 camGatePeriod(int p);
// Wait 4ms at most for buffers
void camGateWait(u32 beforeUs);
// True if no camera needs a buffer for that long
bool camGateQuiet(u32 us);

extern volatile bool camGateOn;
void camGateSlow(void);
// For workers
static inline void camGate(void) { if (__builtin_expect(camGateOn, 0)) camGateSlow(); }

#endif
