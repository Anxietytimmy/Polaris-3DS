#ifndef POLARIS_CAMPUMP_H
#define POLARIS_CAMPUMP_H

#include <3ds.h>
// Keep buffers ready for cameras. 
// The issue is that the 3DS is too bandwidth limited to provide a frame fast enough in main, especially when waiting on the GPU
// Recovering from overflows restarts cameras, which leads to visible stutter. 
// To kinda solve that, we keep 3 buffers ready for cameras to recover somewhat transparently, its seperate to main as to not be bothered by vblank or GPU issues
#define PUMP_BUFS 3
// See I2C instanity, but in short for faster frame rates, reserve an additional buffer
#define PUMP_BUFS_FAST 4
// Smaller frames go two to a buffer, enough for a queue
#define PUMP_SLOTS (2 * PUMP_BUFS_FAST)
#define PUMP_QUEUE 5
// Create extra buffers for video recording, like a shitload more
#define PUMP_EXTRA 96
#define PUMP_QUEUE_EXTRA 12
// overflows within limits, bullshit with cam
#define PUMP_RETRIES 4
#define PUMP_RETRY_MS 150
// 1 = always restart both cameras
#ifndef CAM_RESET_BOTH
#define CAM_RESET_BOTH 0
#endif

// Shared with main
typedef struct {
    u16 *(*bufs)[PUMP_BUFS_FAST];      // [port][buffer], One written to, one shown, one ready
    u16 **armed, **ready;         // [port], ready
    Handle *recv;                 // [port], receives already running
    const Handle *err;            // [port]
    int *skip;                    // [port], frames to throw away
    u32 ports;                    // bit per port, single camera modes can use it too
    u32 bytes;
    s16 unit;
    u32 half;                     // where the second frame in a buffer goes, 0 if there is no room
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
// Move the oldest matching pair into ready, that is the newest one without a queue
bool pumpTake(void);
// True if the next one is waiting already
bool pumpMore(void);
// When the one in ready came in
u64  pumpTick(void);
// Called when a frame begins, the GPU is done with the last one
void pumpRelease(void);
// Same as the GSPGPU ones, but in pieces the cameras can get in between
void camFlush(const void *p, u32 bytes);
void camInvalidate(const void *p, u32 bytes);
// Used after init for video, n for any port that needs buffers
void pumpExtra(u16 *const mem[2], u32 bytes, int n);
bool pumpExtraHas(const u16 *f);
// keep space between camera buffers
void pumpHold(const u16 *f);
void pumpDrop(const u16 *f);
// Once recording stops, wait a bit before freeing buffers
bool pumpExtraIdle(void);
// How far apart both cameras finish
int  pumpApart(void);
// Amount of pairts the 2nd camera was waiting on, capped to 16
int  pumpCrowded(void);
void pumpApartReset(void);
// Frames dropped
u32  pumpDrops(void);
// Handle overflows, and note how many were after a frame
u32  pumpOverflows(void);
u32  pumpLate(void);

#endif
