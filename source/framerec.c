#include <3ds.h>
#include <citro3d.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "framerec.h"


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
// HFR times snapped to the camera clock when recording stops, for GIF delays only
// Lining frames up keeps the arrival times, so a live GIF lines up the same as one saved after
// Gif delays, sync'd with cam CLK
static u32 *volatile snapped;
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

// Realtime GIF saving allocation, fixed a little skill issue known as what do you mean more cores need more memory
// Chunks, because I have a skill issue known as memory mangement
#define REC_ARENA_CHUNKS 8
static u8 *chunk[REC_ARENA_CHUNKS];
static size_t chunkBytes[REC_ARENA_CHUNKS];
static int nChunks;
static size_t slotBytes;
static int nSlots, nFree;
static u16 **slotStack;   // free slots
// Memory stats on saving
static size_t heapAtStartShown;
static int framesLinear, framesHeap;

static void arenaFree(void)
{
    for (int c = 0; c < nChunks; c++) free(chunk[c]);
    free(slotStack);
    nChunks = 0; slotStack = NULL;
    nSlots = nFree = 0;
}

// Storage for spare frames in heap
// We skip double buffers, and having this resolved the skill issue known as what is a RAM
#define REC_SPARES 2
static u16 *spares[REC_SPARES];
static int nSpares = 0;

static void sparesFree(void)
{
    while (nSpares) linearFree(spares[--nSpares]);
}

static size_t frameBytes(void);
static bool arenaWanted = false;
static size_t heapAtStart;

// Margin for late frames/heap
#define REC_ARENA_MARGIN (1u * 1024 * 1024)
// Heap left over when writing
#define REC_ARENA_GROW_KEEP (4u * 1024 * 1024)

// Keeps going until slot's room is out, using as few chunks as we can
static void arenaAdd(size_t room)
{
    if (!slotBytes) slotBytes = (frameBytes() + 31) & ~(size_t)31;
    int want = (int)(room / slotBytes);
    while (want > 0 && nChunks < REC_ARENA_CHUNKS && nSlots < REC_MAX_FRAMES) {
        if (want > REC_MAX_FRAMES - nSlots) want = REC_MAX_FRAMES - nSlots;
        int got = want;
        u8 *c = NULL;
        while (got > 0 && !(c = malloc((size_t)got * slotBytes))) got = got * 9 / 10;
        if (!c) break;
        u16 **st = realloc(slotStack, (size_t)(nSlots + got) * sizeof *st);
        if (!st) { free(c); break; }
        slotStack = st;
        chunk[nChunks] = c;
        chunkBytes[nChunks] = (size_t)got * slotBytes;
        nChunks++;
        // Lowest address on top of the stack
        for (int k = got - 1; k >= 0; k--) slotStack[nFree++] = (u16 *)(c + (size_t)k * slotBytes);
        nSlots += got;
        want -= got;
    }
}

static void arenaMake(void)
{
    arenaWanted = false;
    size_t hf = heapFreeBytes();
    size_t at = heapAtStart > REC_LIVE_HEAP_KEEP ? heapAtStart - REC_LIVE_HEAP_KEEP : 0;
    size_t now = hf > REC_ARENA_MARGIN ? hf - REC_ARENA_MARGIN : 0;
    arenaAdd(at < now ? at : now);
}

// Move recording to heap
static void arenaGrow(void)
{
    size_t hf = heapFreeBytes();
    if (hf > REC_ARENA_GROW_KEEP) arenaAdd(hf - REC_ARENA_GROW_KEEP);
}

static bool inArena(const u16 *f)
{
    for (int c = 0; c < nChunks; c++)
        if ((const u8 *)f >= chunk[c] && (const u8 *)f < chunk[c] + chunkBytes[c]) return true;
    return false;
}

// Moved to writing frames directly from the camera rather than into a buffer -> recording
// Saves bandwidth which the 3DS is horrible at.
// Main pins and unpins them as required
#define REC_PINS 4
#define REC_DEFER 16
static const void *pins[REC_PINS];
static const void *touched[REC_DEFER];   
static int nTouched = 0;
static u16 *deferred[REC_DEFER];
static int nDeferred = 0;

static void touch(const void *f)
{
    if (!f) return;
    for (int k = 0; k < nTouched; k++) if (touched[k] == f) return;
    if (nTouched < REC_DEFER) touched[nTouched++] = f;
    else touched[REC_DEFER - 1] = f;  
}

static bool isBusy(const void *f)
{
    for (int k = 0; k < REC_PINS; k++) if (pins[k] == f) return true;
    for (int k = 0; k < nTouched; k++) if (touched[k] == f) return true;
    return false;
}

static void freeLinear(u16 *f)
{
    if (!isBusy(f)) { linearFree(f); return; }
    if (nDeferred < REC_DEFER) deferred[nDeferred++] = f;
    else linearFree(f);   
}

// GPU done
static void releaseDeferred(void)
{
    nTouched = 0;
    for (int k = 0; k < REC_PINS; k++) touch(pins[k]);
    for (int k = 0; k < nDeferred; )
        if (!isBusy(deferred[k])) { linearFree(deferred[k]); deferred[k] = deferred[--nDeferred]; }
        else k++;
}

void recPin(int k, const void *f)
{
    if (k < 0 || k >= REC_PINS) return;
    pins[k] = f;
    touch(f);
}

static void freeFrame(int i)
{
    if (!frames[i]) return;
    if (inLinear[i]) freeLinear(frames[i]);
    else if (inArena(frames[i])) slotStack[nFree++] = frames[i];
    else free(frames[i]);
    frames[i] = NULL;
}

void recFrameBegun(void)
{
    releaseDeferred();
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
static u32 serial;
u32 recSerial(void) { return serial; }

static void queueCopy(const u16 *src, u16 *dst, u32 bytes)
{
    if (nCopies >= REC_MAX_COPIES) recFlushCopies();   
    RecCopy *c = &copies[nCopies++];
    c->src = src; c->dst = dst; c->bytes = bytes;
    c->rowUnits = (u32)(su.w * 2) / 16;
}


static void *reserve = NULL;

static size_t frameBytes(void) { return (size_t)su.w * su.h * 2 * (su.both ? 2 : 1); }


void recClear(void)
{
    nCopies = 0;
    for (int i = 0; i < count; i++) freeFrame(i);
    count = 0;
    active = false;
    issued = released = 0;
    safe = consumed = 0;
    free(snapped);
    snapped = NULL;
    final = false;
    su.live = false;
    free(reserve);
    reserve = NULL;
    arenaFree();
    arenaWanted = false;
    slotBytes = 0;
    framesLinear = framesHeap = 0;
    sparesFree();
}

void recSetLive(bool on)
{
    su.live = on;
    // Reserve fallbacks for normal recordings
    if (!on && active) {
        arenaWanted = false;
        if (!count) arenaFree();
        if (!reserve) reserve = malloc(REC_RESERVE_BYTES);
    }
}

bool recStart(const RecSetup *setup)
{
    recClear();
    su = *setup;
    serial++;
    heapAtStartShown = heapFreeBytes();
    why[0] = '\0';
    tFirst = tLast = 0;
    // Reserve ram before writes
    if (!su.live) {
        reserve = malloc(REC_RESERVE_BYTES);
        if (!reserve) { snprintf(why, sizeof why, "no free RAM"); return false; }
    } else {
        // Made if linear is out, only after livegif has buffers ready
        arenaWanted = true;
        heapAtStart = heapAtStartShown;
    }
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
    sparesFree();
    if (su.mode == MODE_HFR) snapHfrTimes();
    snprintf(why, sizeof why, "%s", reason ? reason : "");
    free(reserve);
    reserve = NULL;
    __atomic_store_n(&final, true, __ATOMIC_RELEASE);
}

bool recActive(void) { return active; }

static void storeFrame(u16 *f, bool lin, int cam, u64 tick)
{
    int i = count;
    if (lin) framesLinear++; else framesHeap++;
    inLinear[i] = lin;
    cams[i] = (u8)cam;
    frames[i] = f;
    tLast = osGetTime();
    if (i == 0) { tFirst = tLast; tickFirst = tick; }
    tus[i] = tick > tickFirst ? (u32)((double)(tick - tickFirst) / CPU_TICKS_PER_USEC) : 0;
    __atomic_store_n(&count, i + 1, __ATOMIC_RELEASE);
}

bool recDirect(void) { return active && !su.both; }

// Ready spare frames, trace path
void recRefill(size_t frame)
{
    if (!recDirect()) { sparesFree(); return; }
    size_t bytes = frameBytes();
    if (frame != bytes) return;
    while (nSpares < REC_SPARES && count + nSpares < REC_MAX_FRAMES && linearSpaceFree() >= bytes + REC_LINEAR_RESERVE) {
        u16 *f = linearAlloc(bytes);
        if (!f) break;
        // Ensure nothing written is stuck in cache
        GSPGPU_InvalidateDataCache(f, (u32)bytes);
        spares[nSpares++] = f;
    }
}

// Linear reserve for cameras to write into
u16 *recTarget(size_t frame)
{
    if (!recDirect() || count >= REC_MAX_FRAMES || frame != frameBytes() || !nSpares) return NULL;
    return spares[--nSpares];
}

// Make the last recorded frame the new target
bool recAdopt(u16 *f, int cam, u64 tick)
{
    if (!f || !active) return false;
    if (count >= REC_MAX_FRAMES) { recStop("frame limit"); return false; }
    if (!tick) tick = svcGetSystemTick();
    storeFrame(f, true, cam, tick);
    return true;
}

// Handle frames which were mid write when recording stops
void recDiscard(u16 *f) { if (f) freeLinear(f); }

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
    if (!f && su.live && arenaWanted) arenaMake();
    if (!f && su.live && !nFree && !arenaWanted) arenaGrow();
    if (!f && su.live && nFree) f = slotStack[--nFree];
    else if (!f && !su.live) f = malloc(bytes);
    if (!f) {
        char r[40];
        snprintf(r, sizeof r, "full, ~%luMB free", (unsigned long)((heapFreeBytes() + linearSpaceFree()) >> 20));
        recStop(r);
        return false;
    }
    if (lin) {
        // Drop cache for GPU writes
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
    storeFrame(f, lin, cam, tick);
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
// Snap for frames 0 .. n-1 -> out. False if fits fail
static bool snapFit(int n, u32 *out)
{
    if (n < 6) return false;
    u32 *d = malloc((size_t)n * sizeof *d);
    int *k = malloc((size_t)n * sizeof *k);
    if (!d || !k) { free(d); free(k); return false; }
    bool ok = false;
    // Average frame period from camera gaps that look the same
    int nd = 0, last[2] = { -1, -1 };
    for (int i = 0; i < n; i++) {
        int c = cams[i];
        if (last[c] >= 0) {
            u32 g = tus[i] - tus[last[c]];
            if (g > 25000 && g < 45000) d[nd++] = g;
        }
        last[c] = i;
    }
    if (nd >= 4) {
        qsort(d, (size_t)nd, sizeof d[0], cmpU32);
        double P = d[nd / 2];

        // Frames on cam clk, then over recording period
        last[0] = last[1] = -1;
        for (int i = 0; i < n; i++) {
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
        for (int i = 0; i < n; i++) { sk[cams[i]] += k[i]; st[cams[i]] += tus[i]; cnt[cams[i]]++; }
        double num = 0.0, den = 0.0;
        for (int i = 0; i < n; i++) {
            int c = cams[i];
            double dk = k[i] - sk[c] / cnt[c];
            num += dk * (tus[i] - st[c] / cnt[c]);
            den += dk * dk;
        }
        if (den > 0.0) P = num / den;

        // Camera frame start
        double t0[2] = { 1e18, 1e18 };
        for (int i = 0; i < n; i++) {
            double t = tus[i] - k[i] * P;
            if (t < t0[cams[i]]) t0[cams[i]] = t;
        }
        double lo = 1e18;
        for (int i = 0; i < n; i++) { double t = t0[cams[i]] + k[i] * P; if (t < lo) lo = t; }
        // Only keep data if the order is correct
        double prev = -1.0;
        ok = true;
        for (int i = 0; i < n && ok; i++) {
            double t = t0[cams[i]] + k[i] * P - lo;
            if (t <= prev) ok = false;
            prev = t;
        }
        if (ok) for (int i = 0; i < n; i++) out[i] = (u32)(t0[cams[i]] + k[i] * P - lo + 0.5);
    }
    free(d); free(k);
    return ok;
}

static void snapHfrTimes(void)
{
    if (count < 6) return;
    u32 *sn = malloc((size_t)count * sizeof *sn);
    if (sn && snapFit(count, sn)) __atomic_store_n(&snapped, sn, __ATOMIC_RELEASE);
    else free(sn);
}

// Preview snapped frames
bool recSnapPreview(int n, u32 *out)
{
    int c = __atomic_load_n(&count, __ATOMIC_ACQUIRE);
    return snapFit(n < c ? n : c, out);
}

int recCount(void) { return count; }
int recCam(int i) { return (i >= 0 && i < count) ? cams[i] : 0; }
const RecSetup *recSetup(void) { return &su; }
const u16 *recLeft(int i)  { return (i >= 0 && i < count) ? frames[i] : NULL; }
const u16 *recRight(int i) { return (i >= 0 && i < count && su.both) ? frames[i] + (size_t)su.w * su.h : NULL; }
// Frames still held (a live GIF frees them as it goes)
size_t recBytes(void) { return (size_t)(count - released) * frameBytes(); }
u32 recTimeUs(int i)
{
    if (i < 0 || i >= count) return 0;
    u32 *sn = __atomic_load_n(&snapped, __ATOMIC_ACQUIRE);
    return sn ? sn[i] : tus[i];
}
u32 recArrivalUs(int i) { return (i >= 0 && i < count) ? tus[i] : 0; }

// List which memory pools data went into
void recMemText(char *out, size_t n)
{
    if (!count && !active) { if (n) out[0] = '\0'; return; }
    snprintf(out, n, "Rec memory: %d linear, %d heap (%d chunks)\nHeap free at start %lu KB\n",
             framesLinear, framesHeap, nChunks, (unsigned long)(heapAtStartShown >> 10));
}

void recStatusText(char *out, size_t n)
{
    float secs = (float)(tLast - tFirst) / 1000.0f;
    float fps = (count > 1 && secs > 0.0f) ? (float)(count - 1) / secs : 0.0f;
    float mb = (float)recBytes() / (1024.0f * 1024.0f);
    if (active) snprintf(out, n, " Recording %d  %.1f MB  %.1f fps", count, mb, fps);
    else        snprintf(out, n, " Recorded %d (%s)  %.1f fps", count, why[0] ? why : "stopped", fps);
}
