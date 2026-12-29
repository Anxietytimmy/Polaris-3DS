// Someone has to feed the cameras
#include <3ds.h>
#include <string.h>
#include "campump.h"
#include "camgate.h"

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
    u32 overflows, late;          // late buffer
    int tries[2];                 // resets in quick succession
    u64 resetAt[2];
    int apartUs, apartN;          // gap of last pair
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
    camGateArm(p, true);
    u64 now = svcGetSystemTick();
    svcCloseHandle(su->recv[p]);
    su->recv[p] = 0;
    u16 *done = NULL;
    LightLock_Lock(&pump.lock);
    if (su->skip[p] > 0) su->skip[p]--;   
    else {
        if (pump.latest[p]) pump.drops++;
        pump.period[p] = pump.tick[p] ? now - pump.tick[p] : 0;
        pump.tick[p] = now;
        done = su->armed[p];
        pump.latest[p] = done;
        su->armed[p] = freeBuf(p);
        // Give main frames after the next buffer is handed over, if not we have to wait for flushing to finish
        pump.latest[p] = NULL;
    }
    LightLock_Unlock(&pump.lock);
    bool ok = R_SUCCEEDED(CAMU_SetReceiving(&su->recv[p], su->armed[p], p == 0 ? PORT_CAM1 : PORT_CAM2, su->bytes, su->unit));
    camGateArm(p, false);
    if (done) {
        LightLock_Lock(&pump.lock);
        pump.latest[p] = done;
        LightLock_Unlock(&pump.lock);
    }
    return ok;
}

// Only reset ports which overflowed instead of both cameras
static bool portReset(int p)
{
    const PumpSetup *su = &pump.su;
    u32 port = p == 0 ? PORT_CAM1 : PORT_CAM2;
    u64 since = svcGetSystemTick() - pump.tick[p];
    if (since < 4 * (u64)CPU_TICKS_PER_MSEC) pump.late++;
    // If two cameras reset sufficiently close together, then restart
    u64 now = svcGetSystemTick();
    if (now - pump.resetAt[p] > PUMP_RETRY_MS * (u64)CPU_TICKS_PER_MSEC) pump.tries[p] = 0;
    pump.resetAt[p] = now;
    if (CAM_RESET_BOTH || ++pump.tries[p] > PUMP_RETRIES) return false;
    if (su->recv[p]) { svcCloseHandle(su->recv[p]); su->recv[p] = 0; }
    CAMU_ClearBuffer(port);
    svcClearEvent(su->err[p]);
    if (R_FAILED(CAMU_SetReceiving(&su->recv[p], su->armed[p], port, su->bytes, su->unit))) return false;
    if (R_FAILED(CAMU_StartCapture(port))) return false;
    pump.overflows++; 
    return true;
}

static void pumpMain(void *arg)
{
    const PumpSetup *su = &pump.su;
    int bad = -1;
    (void)arg;
    while (bad < 0) {
        // Frames before errors
        Handle h[5] = { pump.wake, su->recv[0], su->recv[1], su->err[0], su->err[1] };
        s32 which = -1;
        Result r = svcWaitSynchronizationN(&which, h, 5, false, -1);
        if (pump.stop) return;
        if (R_FAILED(r) || which < 0) bad = 0;
        else if (which >= 3) { if (!portReset(which - 3)) bad = which - 3; }
        else if (which >= 1 && !frameDone(which - 1)) bad = which - 1;
        if (bad >= 0) __atomic_store_n(&pump.error, bad, __ATOMIC_RELEASE);
        if (which) svcSignalEvent(pump.evt);
    }
}

bool pumpOn(void) { return pump.thread != NULL; }
Handle pumpEvent(void) { return pump.evt; }
int pumpError(void) { return __atomic_load_n(&pump.error, __ATOMIC_ACQUIRE); }
u32 pumpDrops(void) { return pump.drops; }
u32 pumpOverflows(void) { return pump.overflows; }
u32 pumpLate(void) { return pump.late; }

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
    pump.apartN = 0;
    for (int p = 0; p < 2; p++) { pump.latest[p] = pump.old[p] = NULL; pump.tick[p] = pump.period[p] = 0; pump.tries[p] = 0; pump.resetAt[p] = 0; }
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


// GOD FUCK ME 
// So on N3DS for fuck knows what reason, L2 here slows us way the fuck down. 
// (in reality its because flushing is long)

#define CACHE_PIECE (64u * 1024)
static void cacheOp(const void *p, u32 bytes, Result (*op)(const void *, u32))
{
    const u8 *at = p;
    static int isNew = -1;
    if (isNew < 0) { bool n = false; APT_CheckNew3DS(&n); isNew = n; }
    // Whole if there are no cameras to look out for
    const bool careful = isNew && pump.thread;
    const u32 piece = careful ? CACHE_PIECE : bytes;
    while (bytes) {
        u32 n = bytes < piece ? bytes : piece;
        if (careful) camGateWait(500);
        op(at, n);
        at += n; bytes -= n;
    }
}
void camFlush(const void *p, u32 bytes) { cacheOp(p, bytes, GSPGPU_FlushDataCache); }
void camInvalidate(const void *p, u32 bytes) { cacheOp(p, bytes, GSPGPU_InvalidateDataCache); }

bool pumpTake(void)
{
    bool ok = false;
    LightLock_Lock(&pump.lock);
    if (pump.latest[0] && pump.latest[1]) {
        // If main was slow, cameras can be desynced, so we even them out in the next frame
        u64 gap = pump.tick[0] > pump.tick[1] ? pump.tick[0] - pump.tick[1] : pump.tick[1] - pump.tick[0];
        u64 per = pump.period[0] && pump.period[0] < pump.period[1] ? pump.period[0] : pump.period[1];
        ok = !per || gap * 10 <= per * 6 || pump.held >= 2;
        if (per) {
            // Either one can be first
            u64 g = gap % per;
            if (g > per / 2) g = per - g;
            int us = (int)(g * 1000 / (u64)CPU_TICKS_PER_MSEC), d = us - pump.apartUs;
            pump.apartN = d > -1000 && d < 1000 ? pump.apartN + 1 : 0;
            pump.apartUs = us;
        }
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

int pumpApart(void) { return pump.thread && pump.apartN >= 8 ? pump.apartUs : -1; }
void pumpApartReset(void) { pump.apartN = 0; }

void pumpRelease(void)
{
    if (!pump.thread) return;
    LightLock_Lock(&pump.lock);
    pump.old[0] = pump.old[1] = NULL;
    LightLock_Unlock(&pump.lock);
}
