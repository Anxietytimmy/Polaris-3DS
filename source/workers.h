// Wouldn't be my insanity if it wasn't multithreaded
// So, on O3DS we by default have a single core to ourselves, however we can use the 2nd one
// In practice the max is about 80% before the OS refuses, however on O3DS its take what we can get
// N3DS has 4 cores, but theres a catch.
// By default we get 2, however one is reserved for QTM
// The issue is GPU is dependent on QTM and when using 3D it would slow us down
// QTM is face tracking basically, it might be somewhat feasible on N2DSXL though
// The same 80% steal is on N3DS though, so we basically get 2 cores for free and a 3rd conditional one
// Hell I don't think you can even allocate 4 cores unless you're using a specific luma fork, which honestly isnt worth it for a camera app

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