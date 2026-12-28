// Someone has to feed the cameras
#include <3ds.h>
#include <string.h>
#include "campump.h"

static struct {
    PumpSetup su;
    Thread thread;
    Handle wake, evt;
    LightLock lock;
    u16 *latest[2];               // finished
    u16 *old[2];                  // Hold in case GPU is still reading
    u64 tick[2], period[2];
    int held;                     // times a pair was turned down
    u32 drops;
    volatile bool stop;
    volatile int error;
} pump = { .error = -1 };

// Buffer next frame
static u16 *freeBuf(int p)
{
    u16 *last = NULL;
    for (int b = 0; b < PUMP_BUFS; b++) {
        u16 *f = pump.su.bufs[p][b];
        if (f == pump.su.ready[p] || f == pump.latest[p]) continue;
        if (f != pump.old[p]) return f;
        last = f;
    }
    return last;   
}

static bool frameDone(int p)
{
    const PumpSetup *su = &pump.su;
    u64 now = svcGetSystemTick();
    svcCloseHandle(su->recv[p]);
    su->recv[p] = 0;
    LightLock_Lock(&pump.lock);
    if (su->skip[p] > 0) su->skip[p]--;   
    else {
        if (pump.latest[p]) pump.drops++;
        pump.period[p] = pump.tick[p] ? now - pump.tick[p] : 0;
        pump.tick[p] = now;
        pump.latest[p] = su->armed[p];
        su->armed[p] = freeBuf(p);
    }
    LightLock_Unlock(&pump.lock);
    return R_SUCCEEDED(CAMU_SetReceiving(&su->recv[p], su->armed[p], p == 0 ? PORT_CAM1 : PORT_CAM2, su->bytes, su->unit));
}

static void pumpMain(void *arg)
{
    (void)arg;
    const PumpSetup *su = &pump.su;
    int bad = -1;
    while (bad < 0) {
        // Frames before errors
        Handle h[5] = { pump.wake, su->recv[0], su->recv[1], su->err[0], su->err[1] };
        s32 which = -1;
        Result r = svcWaitSynchronizationN(&which, h, 5, false, -1);
        if (pump.stop) return;
        if (R_FAILED(r) || which < 0) bad = 0;
        else if (which >= 3) bad = which - 3;
        else if (which >= 1 && !frameDone(which - 1)) bad = which - 1;
        if (bad >= 0) __atomic_store_n(&pump.error, bad, __ATOMIC_RELEASE);
        if (which) svcSignalEvent(pump.evt);
    }
}

bool pumpOn(void) { return pump.thread != NULL; }
Handle pumpEvent(void) { return pump.evt; }
int pumpError(void) { return __atomic_load_n(&pump.error, __ATOMIC_ACQUIRE); }
u32 pumpDrops(void) { return pump.drops; }

bool pumpStart(const PumpSetup *su)
{
    pumpStop();
    if (!pump.wake) {
        LightLock_Init(&pump.lock);
        if (R_FAILED(svcCreateEvent(&pump.wake, RESET_ONESHOT))) { pump.wake = 0; return false; }
        if (R_FAILED(svcCreateEvent(&pump.evt, RESET_ONESHOT))) { svcCloseHandle(pump.wake); pump.wake = pump.evt = 0; return false; }
    }
    for (int p = 0; p < 2; p++) {
        if (!su->recv[p]) return false;
        for (int b = 0; b < PUMP_BUFS; b++) if (!su->bufs[p][b]) return false;
    }
    svcClearEvent(pump.wake);
    svcClearEvent(pump.evt);
    pump.su = *su;
    pump.stop = false;
    pump.error = -1;
    pump.held = 0;
    for (int p = 0; p < 2; p++) { pump.latest[p] = pump.old[p] = NULL; pump.tick[p] = pump.period[p] = 0; }
    // Prioritized above main to avoid camera hanging, light enough for it to not matter
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    pump.thread = threadCreate(pumpMain, NULL, 4 * 1024, prio - 4, 0, false);
    return pump.thread != NULL;
}

void pumpStop(void)
{
    if (!pump.thread) return;
    pump.stop = true;
    svcSignalEvent(pump.wake);
    threadJoin(pump.thread, U64_MAX);
    threadFree(pump.thread);
    pump.thread = NULL;
    pump.error = -1;
}

bool pumpTake(void)
{
    bool ok = false;
    LightLock_Lock(&pump.lock);
    if (pump.latest[0] && pump.latest[1]) {
        // If main was slow, cameras can be desynced, so we even them out in the next frame
        u64 gap = pump.tick[0] > pump.tick[1] ? pump.tick[0] - pump.tick[1] : pump.tick[1] - pump.tick[0];
        u64 per = pump.period[0] && pump.period[0] < pump.period[1] ? pump.period[0] : pump.period[1];
        ok = !per || gap * 10 <= per * 6 || pump.held >= 2;
        if (ok) {
            for (int p = 0; p < 2; p++) {
                pump.old[p] = pump.su.ready[p];
                pump.su.ready[p] = pump.latest[p];
                pump.latest[p] = NULL;
            }
            pump.held = 0;
        } else pump.held++;
    }
    LightLock_Unlock(&pump.lock);
    return ok;
}

void pumpRelease(void)
{
    if (!pump.thread) return;
    LightLock_Lock(&pump.lock);
    pump.old[0] = pump.old[1] = NULL;
    LightLock_Unlock(&pump.lock);
}
