#include <3ds.h>
#include <stdio.h>
#include <string.h>
#include "workers.h"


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
    volatile u32 taskSeq, doneSeq;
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
    int n, chunk;
    volatile int next;
} job;

// You've got
// The most beautiful diamond eyes
static void runChunks(int slot)
{
    for (;;) {
        int start = __atomic_fetch_add(&job.next, job.chunk, __ATOMIC_ACQ_REL);
        if (start >= job.n) break;
        int end = start + job.chunk;
        if (end > job.n) end = job.n;
        job.fn(start, end, slot, job.arg);
    }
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
        u64 t0 = svcGetSystemTick();
        if (mode == 1) runChunks(slot);
        else if (mode == 2 && w->task) w->task(w->taskArg);
        __atomic_fetch_add(&w->busyTicks, (u32)(svcGetSystemTick() - t0), __ATOMIC_RELAXED);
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
void workersAllow(u32 coreMask) { allowMask = coreMask; }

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
    int chunk = n / ((nh + 1) * 8);
    if (chunk < minChunk) chunk = minChunk;
    job.fn = fn; job.arg = arg; job.n = n; job.chunk = chunk; job.next = 0;

    // Helpers on other cores
    int me = svcGetProcessorID();
    for (int i = 0; i < nh; i++) if (help[i]->core != me) dispatch(help[i], 1);
    for (int i = 0; i < nh; i++) if (help[i]->core == me) dispatch(help[i], 1);
    // Get the main thread to also help out, then free for the next call
    runChunks(0);                                   
    for (int i = 0; i < nh; i++) {
        LightEvent_Wait(&help[i]->done);
        setFree(help[i]);                    
    }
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
        for (int i = 0; i < numWorkers && !w; i++)
            if (tryClaim(&workers[i])) w = &workers[i];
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


void workersStatsText(char *out, size_t n, u64 elapsedTicks)
{
    size_t len = 0;
    out[0] = '\0';
    for (int core = 1; core <= WORKERS_MAX; core++) {
        Worker *w = findCore(core);
        if (!w) continue;
        u32 t = __atomic_exchange_n(&w->busyTicks, 0u, __ATOMIC_RELAXED);
        int pct = elapsedTicks ? (int)(100.0 * t / (double)elapsedTicks + 0.5) : 0;
        if (len < n) len += snprintf(out + len, n - len, " c%d %3d%%", core, pct);
    }
}
