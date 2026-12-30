// Wouldn't be my insanity if it wasn't multithreaded
// Because Nintendo is simultainously competent and insane, the 3DS has 3 different CPUs
// An ARN 7 at 33MHz, useless for us since its not even on in 3DS mode and is only active in GBA/NDS
// An ARM 9 at 134MHz, active in 3DS mode but only runs Kernel9 and we can't spawn threads on it
// And the main Arm 11 that Apps run on
// O3DS has 2 cores, N3DS has 4
// On O3DS we get Core0 to ourselves, while the OS gets Core1
// However, the anemic fuck that the O3DS is, can ask the OS for some time on Core1
// Because we share it, the most we can really take is about 80% before basic system functions break
// However the home menu becomes unusable well before then
// N3DS gives us Core0 and Core2 to ourselves, although funnily enough only Xenoblade every used Core2
// We can still steal time from Core1, but Core3 is almost entirely exclusive
// Technically with a luma fork you can spawn threads there, but core3 runs QTM
// QTM is face tracking, and as luck would have it, the GPU driver heavily depends on it
// So, at best its slow, at worst its broken when using 3D.
// Its only really viable on N2DSXL, and even then who knows.

// Either way, for laughs we still try Core3 access.
#ifndef POLARIS_WORKERS_H
#define POLARIS_WORKERS_H

#include <3ds.h>

#define WORKERS_MAX 3 
#define WORKERS_SLOTS (WORKERS_MAX + 1)
// % to take from Core1 for ourselves
#define WORKERS_CORE1_LIMIT 65
// Limit C1 to 30% on N3DS to prevent stalls.
#define WORKERS_CORE1_LIMIT_CAMS 30

void workersInit(void);
void workersExit(void);
bool workersHasCore(int core);


// Split work into chunks ad spread over threads
typedef void (*RangeFn)(int start, int end, int slot, void *arg);
void parallelFor(int n, int minChunk, RangeFn fn, void *arg);
// Limit the calling thread's parallelFor to selected cores
void workersAllow(u32 coreMask); 
// Ticks waiting on helpers
u32 workersTakeWaitTicks(void);
// While both cameras run, give more time to C1, only on N3DSs
void workersForCams(bool on);

// Run  fn(arg) on fastest idle core
int  workersStart(int core, void (*fn)(void *), void *arg);
bool workersBusy(int core);             
void workersWait(int core);  

// Ticks a core has spent working
u32 workersTicks(int core);
// Count other threads instead of just actively working camera ones
void workersMark(bool on);
// Bottom screen tasks
void workersStatsText(char *out, size_t n, u64 elapsedTicks);

#endif 
