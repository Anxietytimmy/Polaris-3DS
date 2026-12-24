#include <3ds.h>
#include <citro3d.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include "framerec.h"

extern u32 __ctru_heap_size;

static u16 *frames[REC_MAX_FRAMES];
static bool inLinear[REC_MAX_FRAMES];
static volatile int count = 0;
static volatile bool active = false;
// Issued = frames to GPU, safe = done. consumed = GIF process done.
static int issued = 0, released = 0;
static volatile int safe = 0, consumed = 0;
static volatile bool final = false;
static RecSetup su;
static u64 tFirst = 0, tLast = 0;
static u64 tickFirst = 0;
static u32 tus[REC_MAX_FRAMES];
static u8 cams [REC_MAX_FRAMES];
static char why[40] = "";

// Record into linear first to reduce memcpys, we can't do much on heap though
#define REC_MAX_COPIES 8
typedef struct { const u16 *src; u16 *dst; u32 bytes, rowUnits; } RecCopy;
static RecCopy copies[REC_MAX_COPIES];
static int nCopies = 0;

// Led into GPU queue
void recFlushCopies(void)
{
    for (int i = 0; i < nCopies; i++) {
        const RecCopy *c = &copies[i];
        C3D_SyncTextureCopy((u32 *)c->src, GX_BUFFER_DIM(c->rowUnits, 0), (u32 *)c->dst, GX_BUFFER_DIM(c->rowUnits, 0), c->bytes, GX_TRANSFER_RAW_COPY(1));
    }
    nCopies = 0;
    issued = count;
}

static void freeFrame(int i)
{
    if (!frames[i]) return;
    if (inLinear[i]) linearFree(frames[i]);
    else free(frames[i]);
    frames[i] = NULL;
}

void recFrameBegun(void)
{
    __atomic_store_n(&safe, issued, __ATOMIC_RELEASE);
    if (su.live) {
        int c = __atomic_load_n(&consumed, __ATOMIC_ACQUIRE);
        if (c > safe) c = safe;
        while (released < c) freeFrame(released++);
    }
}

int recSafeCount(void) { return __atomic_load_n(&safe, __ATOMIC_ACQUIRE); }
void recConsume(int n) { __atomic_store_n(&consumed, n, __ATOMIC_RELEASE); }
bool recFinal(void) { return __atomic_load_n(&final, __ATOMIC_ACQUIRE); }
bool recLive(void) { return su.live; }
void recSetLive(bool on) { su.live = on; }

static void queueCopy(const u16 *src, u16 *dst, u32 bytes)
{
    if (nCopies >= REC_MAX_COPIES) recFlushCopies();   
    RecCopy *c = &copies[nCopies++];
    c->src = src; c->dst = dst; c->bytes = bytes;
    c->rowUnits = (u32)(su.w * 2) / 16;
}


static void *reserve = NULL;

static size_t frameBytes(void) { return (size_t)su.w * su.h * 2 * (su.both ? 2 : 1); }

// Free heap able to actually be given out
static size_t heapFree(void)
{
    struct mallinfo mi = mallinfo();
    size_t untouched = (size_t)__ctru_heap_size > (size_t)mi.arena ? (size_t)__ctru_heap_size - (size_t)mi.arena : 0;
    return untouched + (size_t)mi.fordblks;
}

void recClear(void)
{
    nCopies = 0;
    for (int i = 0; i < count; i++) freeFrame(i);
    count = 0;
    active = false;
    issued = released = 0;
    safe = consumed = 0;
    final = false;
    su.live = false;
    free(reserve);
    reserve = NULL;
}

bool recStart(const RecSetup *setup)
{
    recClear();
    su = *setup;
    why[0] = '\0';
    tFirst = tLast = 0;
    reserve = malloc(REC_RESERVE_BYTES);
    if (!reserve) { snprintf(why, sizeof why, "no free RAM"); return false; }
    active = true;
    return true;
}

static void snapHfrTimes(void);

void recStop(const char *reason)
{
    if (!active) return;
    // Prioritize frames waiting on GPU
    recFlushCopies();
    active = false;
    if (su.mode == MODE_HFR) snapHfrTimes();
    snprintf(why, sizeof why, "%s", reason ? reason : "");
    free(reserve);
    reserve = NULL;
    __atomic_store_n(&final, true, __ATOMIC_RELEASE);
}

bool recActive(void) { return active; }

static bool addFrame(const u16 *left, const u16 *right, int cam, u64 tick)
{
    if (!active) return false;
    if (!tick) tick = svcGetSystemTick();
    size_t one = (size_t)su.w * su.h * 2, bytes = frameBytes();
    if (count >= REC_MAX_FRAMES)                
    { recStop("frame limit"); return false; }
    // Linear first
    u16 *f = NULL;
    bool lin = false;
    if (linearSpaceFree() >= bytes + REC_LINEAR_RESERVE) {
        f = linearAlloc(bytes);
        lin = f != NULL;
    }
    if (!f) f = malloc(bytes);
    if (!f) {
        char r[40];
        snprintf(r, sizeof r, "full, ~%luMB free", (unsigned long)((heapFree() + linearSpaceFree()) >> 20));
        recStop(r);
        return false;
    }
    if (lin) {
        GSPGPU_InvalidateDataCache(f, (u32)bytes);
        queueCopy(left, f, (u32)one);
        if (su.both && right) queueCopy(right, f + (size_t)su.w * su.h, (u32)one);
        else if (su.both) {
            memset(f + (size_t)su.w * su.h, 0, one);
            GSPGPU_FlushDataCache(f + (size_t)su.w * su.h, (u32)one);
        }
    } else {
        GSPGPU_InvalidateDataCache(left, (u32)one);
        memcpy(f, left, one);
        if (su.both && right) {
            GSPGPU_InvalidateDataCache(right, (u32)one);
            memcpy(f + (size_t)su.w * su.h, right, one);
        } else if (su.both) {
            memset(f + (size_t)su.w * su.h, 0, one);
        }
    }
    int i = count;
    inLinear[i] = lin;
    cams[i] = (u8)cam;
    frames[i] = f;
    tLast = osGetTime();
    if (i == 0) { tFirst = tLast; tickFirst = tick; }
    tus[i] = tick > tickFirst ? (u32)((double)(tick - tickFirst) / CPU_TICKS_PER_USEC) : 0;
    // Everything for frame i is in place before the GIF thread can see it
    __atomic_store_n(&count, i + 1, __ATOMIC_RELEASE);
    return true;
}


bool recAdd(const u16 *left, const u16 *right) { return addFrame(left, right, 0, 0); }
bool recAddCam(const u16 *frame, int cam, u64 tick) { return addFrame(frame, NULL, cam ? 1 : 0, tick); }

static int cmpU32(const void *a, const void *b)
{
    u32 x = *(const u32 *)a, y = *(const u32 *)b;
    return x < y ? -1 : x > y;
}

// Follow real time as close as possible
// In short, camera times have a constant clock, while arrival times vary even by model
// To solve bullshit with camera, we use its clock so the timing for GIFs follows that instead.
static void snapHfrTimes(void)
{
    if (count < 6) return;
    u32 *d = malloc((size_t)count * sizeof *d);
    int *k = malloc((size_t)count * sizeof *k);
    if (!d || !k) { free(d); free(k); return; }
    // Average frame period from camera gaps that look the same
    int nd = 0, last[2] = { -1, -1 };
    for (int i = 0; i < count; i++) {
        int c = cams[i];
        if (last[c] >= 0) {
            u32 g = tus[i] - tus[last[c]];
            if (g > 25000 && g < 45000) d[nd++] = g;
        }
        last[c] = i;
    }
    if (nd < 4) { free(d); free(k); return; }
    qsort(d, (size_t)nd, sizeof d[0], cmpU32);
    double P = d[nd / 2];

    // Frames on cam clk, then over recording period
    last[0] = last[1] = -1;
    for (int i = 0; i < count; i++) {
        int c = cams[i];
        if (last[c] < 0) k[i] = 0;
        else {
            int step = (int)((tus[i] - tus[last[c]]) / P + 0.5);
            k[i] = k[last[c]] + (step < 1 ? 1 : step);
        }
        last[c] = i;
    }
    // Least sqr slot of time against f#, from both cams
    double sk[2] = { 0, 0 }, st[2] = { 0, 0 };
    int cnt[2] = { 0, 0 };
    for (int i = 0; i < count; i++) { sk[cams[i]] += k[i]; st[cams[i]] += tus[i]; cnt[cams[i]]++; }
    double num = 0.0, den = 0.0;
    for (int i = 0; i < count; i++) {
        int c = cams[i];
        double dk = k[i] - sk[c] / cnt[c];
        num += dk * (tus[i] - st[c] / cnt[c]);
        den += dk * dk;
    }
    if (den > 0.0) P = num / den;

    // Camera frame start
    double t0[2] = { 1e18, 1e18 };
    for (int i = 0; i < count; i++) {
        double t = tus[i] - k[i] * P;
        if (t < t0[cams[i]]) t0[cams[i]] = t;
    }
    double lo = 1e18;
    for (int i = 0; i < count; i++) { double t = t0[cams[i]] + k[i] * P; if (t < lo) lo = t; }
    // Only keep data if the order is correct
    double prev = -1.0;
    for (int i = 0; i < count; i++) {
        double t = t0[cams[i]] + k[i] * P - lo;
        if (t <= prev) { free(d); free(k); return; }
        prev = t;
    }
    for (int i = 0; i < count; i++) tus[i] = (u32)(t0[cams[i]] + k[i] * P - lo + 0.5);
    free(d); free(k);
}

int recCount(void) { return count; }
int recCam(int i) { return (i >= 0 && i < count) ? cams[i] : 0; }
const RecSetup *recSetup(void) { return &su; }
const u16 *recLeft(int i)  { return (i >= 0 && i < count) ? frames[i] : NULL; }
const u16 *recRight(int i) { return (i >= 0 && i < count && su.both) ? frames[i] + (size_t)su.w * su.h : NULL; }
// Held frames 
size_t recBytes(void) { return (size_t)(count - released) * frameBytes(); }
u32 recTimeMs(int i) { return (i >= 0 && i < count) ? tus[i] / 1000 : 0; }
u32 recTimeUs(int i) { return (i >= 0 && i < count) ? tus[i] : 0; }

void recStatusText(char *out, size_t n)
{
    float secs = (float)(tLast - tFirst) / 1000.0f;
    float fps = (count > 1 && secs > 0.0f) ? (float)(count - 1) / secs : 0.0f;
    float mb = (float)recBytes() / (1024.0f * 1024.0f);
    if (active) snprintf(out, n, " Recording %d  %.1f MB  %.1f fps", count, mb, fps);
    else        snprintf(out, n, " Recorded %d (%s)  %.1f fps", count, why[0] ? why : "stopped", fps);
}
