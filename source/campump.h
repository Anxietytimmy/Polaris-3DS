#ifndef POLARIS_CAMPUMP_H
#define POLARIS_CAMPUMP_H

#include <3ds.h>
// Keep buffers ready for cameras. 
// The issue is that the 3DS is too bandwidth limited to provide a frame fast enough in main, especially when waiting on the GPU
// Recovering from overflows restarts cameras, which leads to visible stutter. 
// To kinda solve that, we keep 3 buffers ready for cameras to recover somewhat transparently, its seperate to main as to not be bothered by vblank or GPU issues
#define PUMP_BUFS 3
// overflows within limits, bullshit with cam
#define PUMP_RETRIES 4
#define PUMP_RETRY_MS 150
// 1 = always restart both cameras
#ifndef CAM_RESET_BOTH
#define CAM_RESET_BOTH 0
#endif

// Shared with main
typedef struct {
    u16 *(*bufs)[PUMP_BUFS];      // [port][buffer], One written to, one shown, one ready
    u16 **armed, **ready;         // [port], ready
    Handle *recv;                 // [port], receives already running
    const Handle *err;            // [port]
    int *skip;                    // [port], frames to throw away
    u32 bytes;
    s16 unit;
} PumpSetup;

// false if the thread can't start
bool pumpStart(const PumpSetup *su);
// Blocks until the thread is gone
void pumpStop(void);
bool pumpOn(void);
// Set whenever a frame or an error comes in
Handle pumpEvent(void);
// Overflow, -1 if fine
int  pumpError(void);
// Move the newest matching pair into ready
bool pumpTake(void);
// Called if the GPU is done before frames arrive
void pumpRelease(void);
// Same as the GSPGPU ones, but in pieces the cameras can get in between
void camFlush(const void *p, u32 bytes);
void camInvalidate(const void *p, u32 bytes);
// How far apart both cameras finish
int  pumpApart(void);
void pumpApartReset(void);
// Frames dropped
u32  pumpDrops(void);
// Handle overflows, and note how many were after a frame
u32  pumpOverflows(void);
u32  pumpLate(void);

#endif
