#include <3ds.h>
#include <stdio.h>
#include <string.h>
#include "workers.h"
#include "camgate.h"


typedef struct {
    Thread thread;
    int core;
    // signals helper that work is ready
    LightEvent go;
    // Helper tells main its done           
    LightEvent done;      
    // 0 = idle, 1 parallelFor, 2 task, -1 quit
    volatile int mode;
    // Set by main when work is handed and cleared after parallefor or when task ends     
    volatile bool busy; 
    void (*task)(void *);
    void *taskArg;
    volatile u32 busyTicks;   
    // Start of the running task, 0 = none
    volatile u32 startTick;
    volatile u32 taskSeq, doneSeq;
    // 1 = handed off, 2 running, 3 cancelled
    volatile int pfState;
} Worker;

static Worker workers[WORKERS_MAX];
static int numWorkers = 0;

static inline bool isBusy(Worker *w) { return __atomic_load_n(&w->busy, __ATOMIC_ACQUIRE); }
static inline void setFree(Worker *w) { __atomic_store_n(&w->busy, false, __ATOMIC_RELEASE); }

// Try to get a free worker, both main/photo can look for one
static inline bool tryClaim(Worker *w)
{
    bool expect = false;
    return __atomic_compare_exchange_n(&w->busy, &expect, true, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

// To prevent more multicore insanity, jobs are locked and only one can be handed out at a time
// Whatever second caller runs in range alone
static volatile int jobLock = 0;

// Current parallelFor, helpers get chunks from next until n gets passed
// Slow cores do ferwer chunks by default

static struct {
    RangeFn fn;
    void *arg;
    int n, chunk, minChunk, fast;
    volatile int next;
    // Track slow processes
    volatile u32 slowT, slowU;
    u32 callT, callU;
} job;

// C1/C3 are shared cores, and C3 is especially unpredictable. 
// To make stalling as small as possible, slower cores take smaller chunks, only if faster threads have some to give.
static volatile u32 slowRatio = 2 * 256;
static inline bool slowCore(int core) { return core == 1 || core == 3; }

// You've got
// The most beautiful diamond eyes
static void runChunks(int slot, bool slow)
{
    int c = slow ? job.minChunk : job.chunk;
    u64 t0 = svcGetSystemTick();
    int units = 0;
    for (;;) {
        camGate();
        if (slow) {
            // Remaining data for faster threads
            int left = job.n - __atomic_load_n(&job.next, __ATOMIC_ACQUIRE) - c;
            if ((u64)(left < 0 ? 0 : left) * 256 < (u64)c * __atomic_load_n(&slowRatio, __ATOMIC_RELAXED) * (u32)job.fast) break;
        }
        int start = __atomic_fetch_add(&job.next, c, __ATOMIC_ACQ_REL);
        if (start >= job.n) break;
        int end = start + c;
        if (end > job.n) end = job.n;
        job.fn(start, end, slot, job.arg);
        units += end - start;
    }
    u32 t = (u32)(svcGetSystemTick() - t0);
    if (slow) {
        if (units) { __atomic_fetch_add(&job.slowT, t, __ATOMIC_RELAXED); __atomic_fetch_add(&job.slowU, (u32)units, __ATOMIC_RELAXED); }
    } else if (!slot) { job.callT = t; job.callU = (u32)units; }
}

static void workerMain(void *arg)
{
    Worker *w = (Worker *)arg;
    int slot = (int)(w - workers) + 1;
    for (;;) {
        LightEvent_Wait(&w->go);
        // Get everything written from main before signaling
        __sync_synchronize();               
        int mode = w->mode;
        if (mode < 0) break;
        // If cancelled, leave data alone
        if (mode == 1) {
            int expect = 1;
            if (!__atomic_compare_exchange_n(&w->pfState, &expect, 2, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                w->mode = 0;
                __sync_synchronize();
                LightEvent_Signal(&w->done);
                setFree(w);
                continue;
            }
        }
        u64 t0 = svcGetSystemTick();
        __atomic_store_n(&w->startTick, (u32)t0 | 1u, __ATOMIC_RELEASE);
        if (mode == 1) runChunks(slot, slowCore(w->core));
        else if (mode == 2 && w->task) w->task(w->taskArg);
        // Cleared first, a reader in between comes up short and not double
        __atomic_store_n(&w->startTick, 0u, __ATOMIC_RELEASE);
        __atomic_fetch_add(&w->busyTicks, (u32)(svcGetSystemTick() - t0), __ATOMIC_RELEASE);
        if (mode == 2) __atomic_store_n(&w->doneSeq, w->taskSeq, __ATOMIC_RELEASE);
        w->mode = 0;
        // Sync results, then signal completion
        __sync_synchronize();            
        LightEvent_Signal(&w->done);
        // Free helper 
        if (mode == 2) setFree(w);   
    }
}

void workersInit(void)
{
    if (numWorkers) return;
    bool isNew = false;
    APT_CheckNew3DS(&isNew);
    // Core1 is wack, but on both models we need to set a limit anyway
    bool core1 = R_SUCCEEDED(APT_SetAppCpuTimeLimit(WORKERS_CORE1_LIMIT));

    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);

    // The fastest cores are used first (2, 3 is here for laughs, and 1)
    static const int order[WORKERS_MAX] = { 2, 3, 1 };
    for (int i = 0; i < WORKERS_MAX; i++) {
        int core = order[i];
        if (core >= 2 && !isNew) continue;
        if (core == 1 && !core1) continue;
        Worker *w = &workers[numWorkers];
        memset(w, 0, sizeof *w);
        w->core = core;
        LightEvent_Init(&w->go, RESET_ONESHOT);
        LightEvent_Init(&w->done, RESET_STICKY);
        // on C1/C3 set the lowest priority for workers to ensure the OS doesn't fight us
        s32 wp = (core == 1 || core == 3) ? 0x3F : prio;
        w->thread = threadCreate(workerMain, w, 16 * 1024, wp, core, false);
        // If threads aren't allowed on the core, skip.
        if (w->thread) numWorkers++;   
    }
}


void workersExit(void)
{
    for (int i = 0; i < numWorkers; i++) {
        Worker *w = &workers[i];
        if (isBusy(w)) LightEvent_Wait(&w->done);  
        w->mode = -1;
        __sync_synchronize();
        LightEvent_Signal(&w->go);
        threadJoin(w->thread, U64_MAX);
        threadFree(w->thread);
    }
    numWorkers = 0;
}


static Worker *findCore(int core)
{
    for (int i = 0; i < numWorkers; i++)
        if (workers[i].core == core) return &workers[i];
    return NULL;
}


bool workersHasCore(int core) { return findCore(core) != NULL; }

// Hey look its that one game
static void dispatch(Worker *w, int mode)
{
    w->mode = mode;
    LightEvent_Clear(&w->done);
    __sync_synchronize();
    LightEvent_Signal(&w->go);
}

// Cores avalible for parallelFor
static __thread u32 allowMask = 0xFFFFFFFFu;

// Core1 limit set
static void core1Limit(int limit)
{
    static int now = WORKERS_CORE1_LIMIT;
    if (limit == now) return;
    now = limit;
    Worker *w = findCore(1);
    bool got = false;
    for (int k = 0; w && !(got = tryClaim(w)) && k < 200; k++) svcSleepThread(1000 * 1000);
    APT_SetAppCpuTimeLimit((u32)limit);
    if (got) setFree(w);
}

void workersForCams(bool on)
{
    static int isNew = -1;
    if (isNew < 0) { bool n = false; APT_CheckNew3DS(&n); isNew = n; }
    if (isNew) core1Limit(on ? WORKERS_CORE1_LIMIT_CAMS : WORKERS_CORE1_LIMIT);
}

void workersAllow(u32 coreMask) { allowMask = coreMask; }

// Time caller waited on helpers
static __thread u32 waitAcc;
u32 workersTakeWaitTicks(void) { u32 t = waitAcc; waitAcc = 0; return t; }

void parallelFor(int n, int minChunk, RangeFn fn, void *arg)
{
    if (n <= 0) return;
    if (minChunk < 1) minChunk = 1;

    if (n <= minChunk || __atomic_exchange_n(&jobLock, 1, __ATOMIC_ACQUIRE))
    {
        fn(0, n, 0, arg);
        return;
    }

    Worker *help[WORKERS_MAX];
    int nh = 0;
    for (int i = 0; i < numWorkers; i++)
        if (((allowMask >> workers[i].core) & 1u) && tryClaim(&workers[i])) help[nh++] = &workers[i];
    if (nh == 0) {
        __atomic_store_n(&jobLock, 0, __ATOMIC_RELEASE);
        fn(0, n, 0, arg);
        return;
    }

    // 8 Chunks per thread as a minimum to reduce stalls
    // even slower cores take minChunk instead
    int fast = 1;
    for (int i = 0; i < nh; i++) if (!slowCore(help[i]->core)) fast++;
    int chunk = n / ((nh + 1) * 8);
    if (chunk < minChunk) chunk = minChunk;
    job.fn = fn; job.arg = arg; job.n = n; job.chunk = chunk; job.minChunk = minChunk; job.fast = fast; job.next = 0;
    job.slowT = job.slowU = 0; job.callT = job.callU = 0;

    // Helpers on other cores
    int me = svcGetProcessorID();
    for (int i = 0; i < nh; i++) help[i]->pfState = 1;
    for (int i = 0; i < nh; i++) if (help[i]->core != me) dispatch(help[i], 1);
    for (int i = 0; i < nh; i++) if (help[i]->core == me) dispatch(help[i], 1);
    // Get the main thread to also help out, then free for the next call
    runChunks(0, false);
    u64 tw = svcGetSystemTick();
    for (int i = 0; i < nh; i++) {
        // Not ready, free once it is
        int expect = 1;
        if (__atomic_compare_exchange_n(&help[i]->pfState, &expect, 3, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) continue;
        LightEvent_Wait(&help[i]->done);
        setFree(help[i]);                    
    }
    waitAcc += (u32)(svcGetSystemTick() - tw);
    // Track core speed, schedule accordingly
    u32 sT = job.slowT, sU = job.slowU, r = slowRatio;
    if (sU && job.callU && job.callT) {
        u64 m = (u64)sT * job.callU * 256 / ((u64)sU * job.callT);
        if (m < 256) m = 256;
        if (m > 16 * 256) m = 16 * 256;
        r = (u32)((r * 3 + m) / 4);
    } else if (fast < nh + 1 && r > 256) r -= r / 16;
    __atomic_store_n(&slowRatio, r, __ATOMIC_RELAXED);
    // Sync helper writes
    __sync_synchronize();     
    __atomic_store_n(&jobLock, 0, __ATOMIC_RELEASE);                    
}

int workersStart(int core, void (*fn)(void *), void *arg)
{
    Worker *w = NULL;
    if (core >= 0) {
        w = findCore(core);
        for (int k = 0; w && !tryClaim(w); k++){
            if (k == 20 || __atomic_load_n(&w->doneSeq, __ATOMIC_ACQUIRE) != w->taskSeq) {
                w = NULL;
                break;
            }
            svcSleepThread(50 * 1000);
        }
    } else {
        // Split live align on cores
        static const int pref[3] = { 3, 1, 2 };
        for (int k = 0; k < 3 && !w; k++) {
            Worker *c = findCore(pref[k]);
            if (c && tryClaim(c)) w = c;
        }
    }
    if (!w) return -1;
    w->task = fn;
    w->taskArg = arg;
    w->taskSeq++;
    dispatch(w, 2);
    return w->core;
}

// Catch if the last task on core X is still running
bool workersBusy(int core)
{
    Worker *w = findCore(core);
    return w && __atomic_load_n(&w->doneSeq, __ATOMIC_ACQUIRE) != w->taskSeq;
}


void workersWait(int core)
{
    Worker *w = findCore(core);
    while (w && __atomic_load_n(&w->doneSeq, __ATOMIC_ACQUIRE) != w->taskSeq)
        LightEvent_Wait(&w->done);
    __sync_synchronize();
}


// Threads outside the pool
static struct { volatile u32 busyTicks, startTick; } marks[WORKERS_MAX + 1];

void workersMark(bool on)
{
    int core = (int)svcGetProcessorID();
    if (core < 1 || core > WORKERS_MAX) return;
    u32 now = (u32)svcGetSystemTick() | 1u, start = marks[core].startTick;
    __atomic_store_n(&marks[core].startTick, on ? now : 0u, __ATOMIC_RELEASE);
    if (!on && start) __atomic_fetch_add(&marks[core].busyTicks, now - start, __ATOMIC_RELEASE);
}

static u32 readTicks(volatile u32 *busyTicks, volatile u32 *startTick)
{
    u32 start, busy;
    // Read again if the task ended in between
    do {
        busy = __atomic_load_n(busyTicks, __ATOMIC_ACQUIRE);
        start = __atomic_load_n(startTick, __ATOMIC_ACQUIRE);
    } while (busy != __atomic_load_n(busyTicks, __ATOMIC_ACQUIRE));
    return start ? busy + ((u32)svcGetSystemTick() - start) : busy;
}

u32 workersTicks(int core)
{
    Worker *w = findCore(core);
    return w ? readTicks(&w->busyTicks, &w->startTick) + readTicks(&marks[core].busyTicks, &marks[core].startTick) : 0;
}

void workersStatsText(char *out, size_t n, u64 elapsedTicks)
{
    size_t len = 0;
    out[0] = '\0';
    for (int core = 1; core <= WORKERS_MAX; core++) {
        Worker *w = findCore(core);
        if (!w) continue;
        static u32 last[WORKERS_MAX + 1];
        u32 at = workersTicks(core), t = at - last[core];
        if ((s32)t < 0) t = 0; else last[core] = at;
        int pct = elapsedTicks ? (int)(100.0 * t / (double)elapsedTicks + 0.5) : 0;
        if (len < n) len += snprintf(out + len, n - len, " c%d %3d%%", core, pct);
    }
}
