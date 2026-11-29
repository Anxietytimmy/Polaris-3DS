// Wouldn't be my insanity if it wasn't multithreaded
// Because Nintendo is simultainously competent and insane, the 3DS has 3 different CPUs
// An ARN 7 at 33MHz, useless for us since its not even on in 3DS mode and is only active in GBA/NDS
// An ARM 9 at 134MHz, active in 3DS mode but only runs Kernel9 and we can't spawn threads on it
// And the main Arm 11 that Apps run on
// O3DS has 2 cores, N3DS has 4
// On O3DS we get Core0 to ourselves, while the OS gets Core1

// Either way, for laughs we still try Core3 access.
#ifndef POLARIS_WORKERS_H
#define POLARIS_WORKERS_H

#include <3ds.h>

#define WORKERS_MAX 3 
#define WORKERS_SLOTS (WORKERS_MAX + 1)
#define WORKERS_CORE1_LIMIT 30

void workersInit(void);
viud workersExit(void);

// Split work into chunks ad spread over threads
typedef void (*RangeFn)(int start, int end, int slot, void *arg);
void parallelFor(int n, int minChunk, RangeFn fn, void *arg);


// Run  fn(arg) on fastest idle core
int  workersStart(int core, void (*fn)(void *), void *arg);
bool workersBusy(int core);             
void workersWait(int core);  

// Bottom screen tasks
void workersStatsText(char *out, size_t n, u64 elapsedTicks);

#endif 