#ifndef POLARIS_FRAMEREC_H
#define POLARIS_FRAMEREC_H

#include <3ds.h>
#include "settings.h"

// Cap on frames, regardless of memory
#define REC_MAX_FRAMES    16384
// Heap reserved for app (6MB)
#define REC_RESERVE_BYTES (6u * 1024 * 1024)
// Heap for recording
#define REC_LIVE_HEAP_KEEP (8u * 1024 * 1024)
// 4MB of linear reserved. Write into linear first, then heap
// Not super useful for O3DS but its especially useful on N3DS on 178MB, since we are limited to ~96MB of heap.
#define REC_LINEAR_RESERVE (4u * 1024 * 1024)

typedef struct {
    int w, h;
    bool both;               
    int mode;                
    Affine xf;             
    int outX0, outW;
    bool live;               
    bool pack;               
} RecSetup;

bool recStart(const RecSetup *setup);  
bool recAdd(const u16 *left, const u16 *right); 
bool recAddCam(const u16 *frame, int cam, u64 tick);

// Cam writes directly into recording memory, only works for Single/HFR as other modes depend on double buffer to function
bool recDirect(void);                              
u16 *recTarget(size_t frame);                      
void recRefill(size_t frame);                      
bool recAdopt(u16 *f, int cam, u64 tick);          
void recDiscard(u16 *f);                           
// Remaining buffers required by main
void recPin(int k, const void *f);

void recStop(const char *why);
bool recActive(void);

int recCount(void);
const RecSetup *recSetup(void);
typedef struct { const u16 *px; int pin, slot; u16 *own; } RecView;
bool recView(int i, RecView *v);  
void recViewEnd(RecView *v);
bool recHas(int i);
int recCam(int i);
size_t recBytes(void);
u32 recTimeUs(int i);
u32 recArrivalUs(int i);
// Cam CLK over frames 0 .. n-1 
bool recSnapPreview(int n, u32 *out);
void recStatusText(char *out, size_t n);
// Frames in linear/heap/free heap
void recMemText(char *out, size_t n);
void recClear(void);
void recFlushCopies(void);

// Handoff gifs for recording
void recFrameBegun(void);
// Pixels avalible for reads from another thread
int recSafeCount(void);
// before n no longer needed. 
void recConsume(int n);
// Allow frames to get remaining heap
void recLiveRamDone(void);
// Cleanup recording
bool recFinal(void);
bool recLive(void);
u32 recSerial(void);
void recSetLive(bool on);

#endif
