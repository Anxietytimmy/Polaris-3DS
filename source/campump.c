// Someone has to feed the cameras
#include <3ds.h>
#include <string.h>
#include "campump.h"
#include "camgate.h"
#include "camregs.h"

static struct {
    PumpSetup su;
    Thread thread;
    Handle wake, evt;
    LightLock lock;
    u16 *slot[PUMP_SLOTS][2];     // All areas that can wait for a frame
    int slots, room;              // and how many can wait
    struct { u16 *f; u64 tick; } q[2][PUMP_QUEUE_EXTRA + 1];   // finished, oldest first
    int n[2];
    u32 gen, takenAt[PUMP_SLOTS][2];   // Hold in case GPU is still reading
    u64 tick[2], period[2], took;
    int held;                     // times a pair was turned down
    u32 drops;
    u32 overflows, late;          // late buffer
    int tries[2];                 // resets in quick succession
    u64 resetAt[2];
    int apartUs, crowded;         // last window, -1 if there is none
    int gapMin, gaps, waits;      // running frame
    u64 arrived[2];
    volatile bool stop;
    volatile int error;
} pump = { .error = -1 };

// Video buffers
static struct {
    u16 *mem[2];
    u32 bytes;
    int n, next[2];
    bool on;
    volatile int held[2][PUMP_EXTRA];
    u32 takenAt[2][PUMP_EXTRA], offAt;
    int off;
} extra;

static int extraPort(const u16 *f)
{
    for (int p = 0; p < 2; p++)
        if (extra.mem[p] && f >= extra.mem[p] && (const u8 *)f < (const u8 *)extra.mem[p] + (size_t)extra.n * extra.bytes) return p;
    return -1;
}
static int extraAt(int p, const u16 *f) { return (int)((size_t)((const u8 *)f - (const u8 *)extra.mem[p]) / extra.bytes); }
static bool extraUsed(int p) { return extra.on && extra.mem[p] && pump.su.bytes <= extra.bytes; }
bool pumpExtraHas(const u16 *f) { return f && extraPort(f) >= 0; }
void pumpHold(const u16 *f) { const int p = extraPort(f); if (p >= 0) __atomic_add_fetch(&extra.held[p][extraAt(p, f)], 1, __ATOMIC_ACQ_REL); }
void pumpDrop(const u16 *f) { const int p = extraPort(f); if (p >= 0) __atomic_sub_fetch(&extra.held[p][extraAt(p, f)], 1, __ATOMIC_ACQ_REL); }

// Free following video buffer, oldest ones first
static u16 *freeExtra(int p)
{
    for (int k = 0; k < extra.n; k++) {
        int i = extra.next[p] + k;
        if (i >= extra.n) i -= extra.n;
        u16 *f = (u16 *)((u8 *)extra.mem[p] + (size_t)i * extra.bytes);
        if (__atomic_load_n(&extra.held[p][i], __ATOMIC_ACQUIRE) || f == pump.su.armed[p] || f == pump.su.ready[p] || pump.gen - extra.takenAt[p][i] < 2) continue;
        bool used = false;
        for (int q = 0; q < pump.n[p]; q++) used |= f == pump.q[p][q].f;
        if (used) continue;
        extra.next[p] = i + 1 < extra.n ? i + 1 : 0;
        return f;
    }
    // NULL if the buffer is too far behind recording
    return NULL;
}

// Gaps between shown frames, helps with BW issues
#define PAIRS 16
#define WAITED_US 100
#define WAITS_ENOUGH 4      // no need to see the rest
static void pairCount(bool waited)
{
    pump.waits += waited;
    if (++pump.gaps < PAIRS && pump.waits < WAITS_ENOUGH) return;
    pump.apartUs = pump.gapMin;
    __atomic_store_n(&pump.crowded, pump.waits, __ATOMIC_RELEASE);
    pump.gaps = pump.waits = pump.gapMin = 0;
}

static void pairSeen(int p, u64 now, u32 idleUs)
{
    const u64 other = pump.arrived[p ^ 1];
    pump.arrived[p] = now;
    u32 per = camGatePeriod(p), per2 = camGatePeriod(p ^ 1);
    if (per2 && per2 < per) per = per2;
    if (pump.su.ports != 3 || !other || !per || now - other > per / 2) return;   
    int us = (int)((now - other) / CPU_TICKS_PER_USEC);
    if (!pump.gapMin || us < pump.gapMin) pump.gapMin = us;
    pairCount(idleUs < WAITED_US);
}

// Buffer next frame
static void dropOldest(int p)
{
    pump.n[p]--;
    memmove(&pump.q[p][0], &pump.q[p][1], (size_t)pump.n[p] * sizeof pump.q[p][0]);
}

static u16 *freeBuf(int p, const u16 *done)
{
    for (;;) {
        int last = -1;
        for (int b = 0; b < pump.slots; b++) {
            u16 *f = pump.slot[b][p];
            bool used = f == pump.su.ready[p] || f == done;
            for (int i = 0; i < pump.n[p]; i++) used |= f == pump.q[p][i].f;
            if (used) continue;
            // taken, then drawn by the frame afterwards
            u32 age = pump.gen - pump.takenAt[b][p];
            if (age >= 2) return f;
            if (last < 0 || age > pump.gen - pump.takenAt[last][p]) last = b;
        }
        // If the GPU is still reading something, drop data
        if (pump.n[p] > 0 && pump.room > 1) { dropOldest(p); pump.drops++; continue; }
        return last < 0 ? pump.su.armed[p] : pump.slot[last][p];
    }
}

static bool frameDone(int p, u32 idleUs)
{
    const PumpSetup *su = &pump.su;
    camGateArm(p, true);
    u64 now = svcGetSystemTick();
    pairSeen(p, now, idleUs);
    svcCloseHandle(su->recv[p]);
    su->recv[p] = 0;
    u16 *done = NULL;
    LightLock_Lock(&pump.lock);
    if (su->skip[p] > 0) su->skip[p]--;   
    else {
        const bool many = extraUsed(p);
        if (pump.n[p] >= (many ? PUMP_QUEUE_EXTRA : pump.room)) { dropOldest(p); pump.drops++; }
        pump.period[p] = pump.tick[p] ? now - pump.tick[p] : 0;
        pump.tick[p] = now;
        u16 *next = many ? freeExtra(p) : freeBuf(p, su->armed[p]);
        if (next) done = su->armed[p];
        else { next = su->armed[p]; pump.drops++; }   
        // Give main frames after the next buffer is handed over, if not we have to wait for flushing to finish
        su->armed[p] = next;
    }
    LightLock_Unlock(&pump.lock);
    bool ok = R_SUCCEEDED(CAMU_SetReceiving(&su->recv[p], su->armed[p], p == 0 ? PORT_CAM1 : PORT_CAM2, su->bytes, su->unit));
    camGateArm(p, false);
    if (done) {
        LightLock_Lock(&pump.lock);
        pump.q[p][pump.n[p]].f = done;
        pump.q[p][pump.n[p]++].tick = now;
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
    if (since < 4 * (u64)CPU_TICKS_PER_MSEC) { pump.late++; if (su->ports == 3) pairCount(true); }
    // If two cameras reset sufficiently close together, then restart
    u64 now = svcGetSystemTick();
    if (now - pump.resetAt[p] > PUMP_RETRY_MS * (u64)CPU_TICKS_PER_MSEC) pump.tries[p] = 0;
    pump.resetAt[p] = now;
    if (CAM_RESET_BOTH || ++pump.tries[p] > PUMP_RETRIES) return false;
    camGateHold(true);
    if (su->recv[p]) { svcCloseHandle(su->recv[p]); su->recv[p] = 0; }
    CAMU_ClearBuffer(port);
    svcClearEvent(su->err[p]);
    bool ok = R_SUCCEEDED(CAMU_SetReceiving(&su->recv[p], su->armed[p], port, su->bytes, su->unit)) && R_SUCCEEDED(CAMU_StartCapture(port));
    camGateHold(false);
    if (!ok) return false;
    pump.overflows++; 
    return true;
}

static void pumpMain(void *arg)
{
    const PumpSetup *su = &pump.su;
    int bad = -1;
    while (bad < 0) {
        // Frames before errors
        Handle h[5] = { pump.wake };
        int id[5] = { 0 }, n = 1;
        for (int p = 0; p < 2; p++) if (su->ports & 1u << p) { h[n] = su->recv[p]; id[n++] = 1 + p; }
        for (int p = 0; p < 2; p++) if (su->ports & 1u << p) { h[n] = su->err[p]; id[n++] = 3 + p; }
        s32 which = -1;
        u64 t0 = svcGetSystemTick();
        Result r = svcWaitSynchronizationN(&which, h, n, false, -1);
        if (pump.stop) return;
        u32 idle = (u32)((svcGetSystemTick() - t0) / CPU_TICKS_PER_USEC);
        if (which >= 0 && which < n) which = id[which];
        if (R_FAILED(r) || which < 0) bad = su->ports & 1 ? 0 : 1;
        else if (which >= 3) { if (!portReset(which - 3)) bad = which - 3; }
        else if (which >= 1 && !frameDone(which - 1, idle)) bad = which - 1;
        if (bad >= 0) __atomic_store_n(&pump.error, bad, __ATOMIC_RELEASE);
        if (which) svcSignalEvent(pump.evt);
        // Cameras have their buffers, the best time for anything else they should do
        if (bad < 0) camRegsService(which == 1 || which == 2 ? which - 1 : -1);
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
        if (!(su->ports & 1u << p)) continue;
        if (!su->recv[p]) return false;
        for (int b = 0; b < PUMP_BUFS; b++) if (!su->bufs[p][b]) return false;
    }
    svcClearEvent(pump.wake);
    svcClearEvent(pump.evt);
    pump.su = *su;
    pump.stop = false;
    pump.error = -1;
    pump.held = 0;
    pump.arrived[0] = pump.arrived[1] = 0;
    int nb = PUMP_BUFS;
    if (su->half && (!(su->ports & 1) || su->bufs[0][PUMP_BUFS]) && (!(su->ports & 2) || su->bufs[1][PUMP_BUFS])) nb = PUMP_BUFS_FAST;
    pump.slots = su->half ? 2 * nb : nb;
    pump.room = su->half ? 2 * nb - 3 : 1;
    pump.gen = 2;
    memset(pump.takenAt, 0, sizeof pump.takenAt);
    for (int p = 0; p < 2; p++) for (int b = 0; b < pump.slots; b++) {
        u16 *f = su->bufs[p][b % nb];
        pump.slot[b][p] = b < nb || !f ? f : f + su->half / 2;
    }
    for (int p = 0; p < 2; p++) { pump.n[p] = 0; pump.tick[p] = pump.period[p] = 0; pump.tries[p] = 0; pump.resetAt[p] = 0; }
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
// Cleared data per us
#define CACHE_US_BYTES 200    
static void cacheOp(const void *p, u32 bytes, Result (*op)(const void *, u32))
{
    const u8 *at = p;
    static int isNew = -1;
    if (isNew < 0) { bool n = false; APT_CheckNew3DS(&n); isNew = n; }
    // Whole if there are no cameras to look out for.
    // On O3DS we just wait.
    const bool careful = camGateOn && pump.thread;
    const u32 piece = careful && isNew ? CACHE_PIECE : bytes;
    while (bytes) {
        u32 n = bytes < piece ? bytes : piece;
        // On O3DS all of it has to be done before the next frame, the cameras are served by the same core
        if (careful) camGateWait(500 + (isNew ? 0 : n / CACHE_US_BYTES));
        op(at, n);
        at += n; bytes -= n;
    }
}
void camFlush(const void *p, u32 bytes) { cacheOp(p, bytes, GSPGPU_FlushDataCache); }
void camInvalidate(const void *p, u32 bytes) { cacheOp(p, bytes, GSPGPU_InvalidateDataCache); }

static void take(int p)
{
    pump.su.ready[p] = pump.q[p][0].f;
    if (extraPort(pump.su.ready[p]) == p) extra.takenAt[p][extraAt(p, pump.su.ready[p])] = pump.gen;
    for (int b = 0; b < pump.slots; b++) if (pump.slot[b][p] == pump.su.ready[p]) pump.takenAt[b][p] = pump.gen;
    dropOldest(p);
}

// Create extra buffers for video
void pumpExtra(u16 *const mem[2], u32 bytes, int n)
{
    if (pump.wake) LightLock_Lock(&pump.lock);
    extra.on = mem != NULL;
    extra.off = 0;
    extra.offAt = pump.gen;
    if (mem) {
        memcpy(extra.mem, mem, sizeof extra.mem);
        extra.bytes = bytes;
        extra.n = n;
        memset((void *)extra.held, 0, sizeof extra.held);
        memset(extra.takenAt, 0, sizeof extra.takenAt);
        for (int p = 0; p < 2; p++) { extra.next[p] = 0; for (int i = 0; i < n; i++) extra.takenAt[p][i] = pump.gen - 2; }
    }
    if (pump.wake) LightLock_Unlock(&pump.lock);
}

bool pumpExtraIdle(void)
{
    if (extra.on) return false;
    if (!extra.mem[0] && !extra.mem[1]) return true;
    bool idle = true;
    if (pump.wake) LightLock_Lock(&pump.lock);
    for (int p = 0; p < 2; p++) for (int i = 0; extra.mem[p] && i < extra.n; i++) idle &= !extra.held[p][i];
    if (pump.thread) {
        // Draw two frames, wait for GPU
        idle &= pump.gen - extra.offAt >= 3;
        for (int p = 0; p < 2; p++) {
            if (!(pump.su.ports & 1u << p)) continue;
            idle &= extraPort(pump.su.armed[p]) < 0 && extraPort(pump.su.ready[p]) < 0;
            for (int i = 0; i < pump.n[p]; i++) idle &= extraPort(pump.q[p][i].f) < 0;
        }
        for (int p = 0; p < 2; p++) for (int i = 0; extra.mem[p] && i < extra.n; i++) idle &= pump.gen - extra.takenAt[p][i] >= 2;
    }
    // Don't count frames without thread
    else idle &= ++extra.off > 3;
    if (idle) {
        // Disabled cameras point to the last active one anyway
        for (int p = 0; p < 2 && pump.su.ready; p++) {
            if (extraPort(pump.su.ready[p]) >= 0) pump.su.ready[p] = NULL;
            if (extraPort(pump.su.armed[p]) >= 0) pump.su.armed[p] = NULL;
        }
        extra.mem[0] = extra.mem[1] = NULL;
    }
    if (pump.wake) LightLock_Unlock(&pump.lock);
    return idle;
}

bool pumpMore(void)
{
    if (!pump.thread) return false;
    LightLock_Lock(&pump.lock);
    bool more = true;
    for (int p = 0; p < 2; p++) if (pump.su.ports & 1u << p) more &= pump.n[p] > 0;
    LightLock_Unlock(&pump.lock);
    return more;
}

bool pumpTake(void)
{
    bool ok = false;
    LightLock_Lock(&pump.lock);
    if (pump.su.ports != 3) {
        const int p = pump.su.ports >> 1;
        if ((ok = pump.n[p] > 0)) {
            pump.took = pump.q[p][0].tick;
            take(p);
        }
    } else while (!ok && pump.n[0] && pump.n[1]) {
        // If main was slow, cameras can be desynced, so we even them out in the next frame
        const u64 a = pump.q[0][0].tick, b = pump.q[1][0].tick, gap = a > b ? a - b : b - a;
        u64 per = pump.period[0] && pump.period[0] < pump.period[1] ? pump.period[0] : pump.period[1];
        ok = !per || gap * 10 <= per * 6 || pump.held >= 2;
        if (ok) {
            for (int p = 0; p < 2; p++) take(p);
            pump.took = a;
            pump.held = 0;
        } else {
            pump.held++;
            if (pump.room == 1 && !extraUsed(0)) break;
            dropOldest(a > b);   // the other half of it is gone
        }
    }
    LightLock_Unlock(&pump.lock);
    if (ok && pumpMore()) svcSignalEvent(pump.evt);   // only set once for all of them
    return ok;
}

u64 pumpTick(void) { return pump.took; }
int pumpApart(void) { return pumpCrowded() < 0 ? -1 : pump.apartUs; }
int pumpCrowded(void) { return pump.thread ? __atomic_load_n(&pump.crowded, __ATOMIC_ACQUIRE) : -1; }
void pumpApartReset(void) { pump.gaps = pump.waits = pump.gapMin = 0; pump.crowded = -1; }

void pumpRelease(void)
{
    if (!pump.thread) return;
    LightLock_Lock(&pump.lock);
    pump.gen++;
    LightLock_Unlock(&pump.lock);
}
