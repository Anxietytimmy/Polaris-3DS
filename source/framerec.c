#include <3ds.h>
#include <citro3d.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "framerec.h"
#include "reccodec.h"
#include "workers.h"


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
// Give slots for packing
static LightLock slotLock;
static bool slotLockInit;
static void slotsLock(void) { if (!slotLockInit) { LightLock_Init(&slotLock); slotLockInit = true; } LightLock_Lock(&slotLock); }
static void slotsUnlock(void) { LightLock_Unlock(&slotLock); }
static u16 *popSlot(int spare)
{
    u16 *f = NULL;
    slotsLock();
    if (nFree > spare) f = slotStack[--nFree];
    slotsUnlock();
    return f;
}
static void pushSlot(u16 *f) { slotsLock(); slotStack[nFree++] = f; slotsUnlock(); }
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

// Read ahead for frame packing, replaced once the raw frame is unused
#ifndef PACK_LEAD
#define PACK_LEAD 6              
#endif
#define PACK_GONE 0x80              
// Packed frame data
typedef struct { u32 n, split; u8 *tail, *base; } PackHead;
static PackHead *packed[REC_MAX_FRAMES];
// Data is loaded into blocks, freed once all frames are done
#define SLAB_HDR 8
typedef struct { u32 refs, linear; } SlabHead;
static u8 *slab, *slabSpare, *slabDead;
static size_t slabUsed;
static volatile u8 refs[REC_MAX_FRAMES];
static int packNext, retireNext, packJob = -1, packCore = -1;
static u8 *packTmp;
static PackHead *volatile packOut;
static size_t packBytes;
static int packFrames, rawHeld;

static size_t frameBytes(void);
static bool arenaWanted = false;
static size_t heapAtStart;
// Keep enough memory for live GIF no matter what
static volatile bool gifHasRam;
// Need 8 frames minimum
#define REC_LIVE_WAIT_FRAMES 12   
void recLiveRamDone(void) { __atomic_store_n(&gifHasRam, true, __ATOMIC_RELEASE); }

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
        slotsLock();
        u16 **st = realloc(slotStack, (size_t)(nSlots + got) * sizeof *st);
        if (!st) { slotsUnlock(); free(c); break; }
        slotStack = st;
        chunk[nChunks] = c;
        chunkBytes[nChunks] = (size_t)got * slotBytes;
        nChunks++;
        // Lowest address on top of the stack
        for (int k = got - 1; k >= 0; k--) slotStack[nFree++] = (u16 *)(c + (size_t)k * slotBytes);
        nSlots += got;
        slotsUnlock();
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
static void arenaGrowKeep(size_t keep)
{
    size_t hf = heapFreeBytes();
    if (hf > keep) arenaAdd(hf - keep);
}
static void arenaGrow(void) { arenaGrowKeep(REC_ARENA_GROW_KEEP); }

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

static void freeRaw(int i)
{
    if (!frames[i]) return;
    if (inLinear[i]) freeLinear(frames[i]);
    else if (inArena(frames[i])) pushSlot(frames[i]);
    else free(frames[i]);
    frames[i] = NULL;
    rawHeld--;
}

// hold worker data, return if nothing is in blocks
static void slabRetire(void)
{
    if (!slab) return;
    SlabHead *sh = (SlabHead *)slab;
    if (!sh->refs) { if (sh->linear) slabDead = slab; else slotStack[nFree++] = (u16 *)slab; }
    slab = NULL;
}

// Next block
static bool slabNext(void)
{
    if (!slabSpare) return false;
    slab = slabSpare;
    slabSpare = NULL;
    slabUsed = SLAB_HDR;
    return true;
}

static int packH(void);

// Store frame pk (n Bytes, straight from rcEncode) in blocks, splitting if anything fails
#define SLAB_ALIGN(x) (((x) + 7) & ~(size_t)7)
static PackHead *slabStore(const u8 *pk, size_t n)
{
    const size_t hb = sizeof(PackHead);
    const int H = packH(), ns = rcStrips(H);
    PackHead *ph = NULL;
    u8 *tail = NULL, *base = NULL;
    int split = ns;
    size_t first = n;
    slotsLock();
    size_t room = slab ? slotBytes - slabUsed : 0;
    if (hb + n + 4 > room) {
        // Fill blocks, make a new one once its full
        split = 0;
        while (split < ns && hb + rcStripStart(pk, H, split + 1) + 4 <= room) split++;
        if (!split) { slabRetire(); split = ns; }
        else first = rcStripStart(pk, H, split);
    }
    if (split < ns) {
        // Head and first runs finish.
        if (!slabSpare) goto out;
        ph = (PackHead *)(slab + slabUsed);
        base = slab;
        ((SlabHead *)slab)->refs++;
        slab = NULL;
        slabNext();
        tail = slab + slabUsed;
        slabUsed += SLAB_ALIGN(n - first + 4);
        ((SlabHead *)slab)->refs++;
    } else {
        if (!slab && !slabNext()) goto out;
        if (hb + n + 4 > slotBytes - slabUsed) goto out;
        ph = (PackHead *)(slab + slabUsed);
        base = slab;
        slabUsed += SLAB_ALIGN(hb + n + 4);
        ((SlabHead *)slab)->refs++;
    }
out:
    slotsUnlock();
    if (!ph) return NULL;
    ph->n = (u32)n; ph->split = (u32)split; ph->tail = tail; ph->base = base;
    rcCopyOut(pk, su.w, H, 0, split, (u8 *)(ph + 1));
    if (tail) rcCopyOut(pk, su.w, H, split, ns, tail);
    return ph;
}

// Prepare a new block for workers, either in a new slot or linear
static void slabProvide(void)
{
    if (slabSpare) return;
    u8 *b = (u8 *)popSlot(0);
    bool lin = false;
    if (!b && linearSpaceFree() >= slotBytes + REC_LINEAR_RESERVE) lin = (b = linearAlloc(slotBytes)) != NULL;
    if (!b) return;
    ((SlabHead *)b)->refs = 0;
    ((SlabHead *)b)->linear = lin;
    slotsLock();
    slabSpare = b;
    slotsUnlock();
}

// Return data
static void slabRelease(u8 *b)
{
    if (!b) return;
    if (((SlabHead *)b)->linear) linearFree(b);
    else pushSlot((u16 *)b);
}

// Free once all blocks are unused
static void slabFree(u8 *base)
{
    u8 *rel = NULL;
    slotsLock();
    if (!--((SlabHead *)base)->refs && base != slab) rel = base;
    slotsUnlock();
    slabRelease(rel);
}

static void packFree(PackHead *ph)
{
    if (ph->tail) slabFree(ph->tail - SLAB_HDR);
    slabFree(ph->base);
}

static void freeFrame(int i)
{
    if (packed[i]) { packBytes -= packed[i]->n; packFrames--; packFree(packed[i]); packed[i] = NULL; }
    freeRaw(i);
}

static void packService(void);

void recFrameBegun(void)
{
    releaseDeferred();
    __atomic_store_n(&safe, issued, __ATOMIC_RELEASE);
    if (su.live) {
        int c = __atomic_load_n(&consumed, __ATOMIC_ACQUIRE);
        if (c > safe) c = safe;
        // The frame being packed is still read by the worker
        while (released < c && released != packJob) freeFrame(released++);
    }
    if (su.pack) packService();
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


static void unpackedFree(void);

void recClear(void)
{
    nCopies = 0;
    // Wait for packing worker to finish
    if (packJob >= 0) { workersWait(packCore); if (packOut) packFree(packOut); packOut = NULL; packJob = -1; }
    for (int i = 0; i < count; i++) { freeFrame(i); refs[i] = 0; }
    packNext = retireNext = 0;
    packBytes = 0;
    packFrames = rawHeld = 0;
    free(packTmp);
    packTmp = NULL;
    unpackedFree();
    // Once frames are gone, return blocks
    if (slabDead) linearFree(slabDead);
    if (slab && ((SlabHead *)slab)->linear) linearFree(slab);
    if (slabSpare && ((SlabHead *)slabSpare)->linear) linearFree(slabSpare);
    slab = slabSpare = slabDead = NULL;
    slabUsed = 0;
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

static bool packPrepare(void);

bool recStart(const RecSetup *setup)
{
    recClear();
    su = *setup;
    serial++;
    // Packed data buffers first, avoids recording accidentally taking memory for compression
    if (su.pack && !packPrepare()) su.pack = false;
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
        gifHasRam = false;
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
    rawHeld++;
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
    // Handle slow starts, and no GIF cases
    bool hold = su.live && !__atomic_load_n(&gifHasRam, __ATOMIC_ACQUIRE) && count >= REC_LIVE_WAIT_FRAMES;
    // Use slots similarly to realtime recording
    if (su.pack) {
        if (!f && su.live && arenaWanted) arenaMake();
        // Reserve room for saving data
        if (!f && nFree <= 1 && !arenaWanted && !hold) arenaGrowKeep(su.live ? REC_ARENA_GROW_KEEP : REC_ARENA_MARGIN + frameBytes());
        if (!f) f = popSlot(1);
    } else {
    if (!f && su.live && arenaWanted) arenaMake();
    if (!f && su.live && !nFree && !arenaWanted && !hold) arenaGrow();
    if (!f && su.live && nFree) f = popSlot(0);
    else if (!f && !su.live) f = malloc(bytes);
    }
    if (!f && hold) return false;   // skip this one, the next may fit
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
// Frames still held (a live GIF frees them as it goes)
size_t recBytes(void) { return su.pack ? (size_t)rawHeld * frameBytes() + packBytes : (size_t)(count - released) * frameBytes(); }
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
    int len = snprintf(out, n, "Rec memory: %d linear, %d heap (%d chunks)\nHeap free at start %lu KB\n",
             framesLinear, framesHeap, nChunks, (unsigned long)(heapAtStartShown >> 10));
    if (su.pack && len >= 0 && (size_t)len < n)
        snprintf(out + len, n - len, "Packed %d frames x%.2f, %d raw\n", packFrames,
                 packBytes ? (double)packFrames * frameBytes() / packBytes : 0.0, rawHeld);
}

void recStatusText(char *out, size_t n)
{
    float secs = (float)(tLast - tFirst) / 1000.0f;
    float fps = (count > 1 && secs > 0.0f) ? (float)(count - 1) / secs : 0.0f;
    float mb = (float)recBytes() / (1024.0f * 1024.0f);
    if (active && su.pack && packBytes) snprintf(out, n, " Recording %d  %.1f MB x%.1f  %.1f fps", count, mb, (double)packFrames * frameBytes() / packBytes, fps);
    else if (active) snprintf(out, n, " Recording %d  %.1f MB  %.1f fps", count, mb, fps);
    else        snprintf(out, n, " Recorded %d (%s)  %.1f fps", count, why[0] ? why : "stopped", fps);
}


// Unpack frames
#define REC_UNPACKED 3
static struct { int i, refs; u16 *px; u32 used; } unp[REC_UNPACKED];
static LightLock unpLock;
static u32 unpClock;
static bool unpLockInit;

// Packing

static int packH(void) { return su.h * (su.both ? 2 : 1); }

static void packTask(void *arg)
{
    int i = (int)(intptr_t)arg;
    size_t n = rcEncode(frames[i], su.w, packH(), packTmp);
    // Only keep once data is shrank and if we have rooom
    packOut = n + sizeof(PackHead) + 8 < frameBytes() ? slabStore(packTmp, n) : NULL;
}

// Scratch space for packing 
static bool packPrepare(void)
{
    slotBytes = (frameBytes() + 31) & ~(size_t)31;
    packTmp = malloc(rcBound(su.w, packH()));
    int need = !su.live ? 0 : su.mode == MODE_HFR ? REC_UNPACKED : 1;
    for (int k = 0; k < need && packTmp; k++) if (!(unp[k].px = malloc(frameBytes()))) { free(packTmp); packTmp = NULL; }
    if (!packTmp) unpackedFree();
    return packTmp != NULL;
}

static void packService(void)
{
    // Last frame
    if (packJob >= 0 && !workersBusy(packCore)) {
        workersWait(packCore);
        PackHead *ph = packOut;
        packOut = NULL;
        if (slabDead) { linearFree(slabDead); slabDead = NULL; }
        if (ph) { packed[packJob] = ph; packBytes += ph->n; packFrames++; }
        packJob = -1;
    }
    // Swap raw frames for packed ones, pass raw if we couldn't compress in time
    while (retireNext < count) {
        int i = retireNext;
        if (!frames[i] || (!packed[i] && i < packNext && i != packJob)) { retireNext++; continue; }
        if (!packed[i]) break;
        u8 expect = 0;
        if (!__atomic_compare_exchange_n(&refs[i], &expect, PACK_GONE, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) break;
        freeRaw(i);
        retireNext++;
    }
    if (packJob >= 0) return;
    // Make sure GPU copies are done and not in use by recording
    int s = __atomic_load_n(&safe, __ATOMIC_ACQUIRE);
    if (su.live) {
        int lo = __atomic_load_n(&consumed, __ATOMIC_ACQUIRE) + PACK_LEAD;
        if (packNext < lo) packNext = lo;
    }
    while (packNext < s && (!frames[packNext] || packed[packNext])) packNext++;
    if (packNext >= s || !packTmp) return;
    slabProvide();
    int core = workersStart(-1, packTask, (void *)(intptr_t)packNext);
    if (core >= 0) { packJob = packNext++; packCore = core; }
}

// Reading


static void unpackedFree(void)
{
    if (!unpLockInit) { LightLock_Init(&unpLock); unpLockInit = true; }
    for (int k = 0; k < REC_UNPACKED; k++) { free(unp[k].px); unp[k].px = NULL; unp[k].refs = 0; unp[k].i = -1; }
}

static void unpackTo(const PackHead *ph, u16 *dst) { rcDecodeSplit((const u8 *)(ph + 1), ph->tail, (int)ph->split, su.w, packH(), dst); }

static bool unpackView(int i, const PackHead *b, RecView *v)
{
    int k = -1;
    LightLock_Lock(&unpLock);
    for (int j = 0; j < REC_UNPACKED && k < 0; j++) if (unp[j].px && unp[j].i == i) k = j;
    if (k < 0) {
        // Least recently used frame
        for (int j = 0; j < REC_UNPACKED; j++)
            if (!unp[j].refs && unp[j].px && (k < 0 || unp[j].used < unp[k].used)) k = j;
        for (int j = 0; j < REC_UNPACKED && k < 0; j++) if (!unp[j].refs) k = j;
        if (k >= 0 && !unp[k].px) unp[k].px = malloc(frameBytes());
        if (k >= 0 && unp[k].px) { unp[k].i = -1; unpackTo(b, unp[k].px); unp[k].i = i; }
        else k = -1;
    }
    if (k >= 0) { unp[k].refs++; unp[k].used = ++unpClock; v->px = unp[k].px; v->slot = k; }
    LightLock_Unlock(&unpLock);
    if (k >= 0) return true;
    // Hold shared data
    if (!(v->own = malloc(frameBytes()))) return false;
    unpackTo(b, v->own);
    v->px = v->own;
    return true;
}

bool recView(int i, RecView *v)
{
    memset(v, 0, sizeof *v);
    v->pin = v->slot = -1;
    if (i < 0 || i >= count) return false;
    if (!su.pack) { v->px = frames[i]; return v->px != NULL; }
    for (;;) {
        u8 r = __atomic_load_n(&refs[i], __ATOMIC_ACQUIRE);
        if (r & PACK_GONE) break;
        if (__atomic_compare_exchange_n(&refs[i], &r, (u8)(r + 1), false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (frames[i]) { v->px = frames[i]; v->pin = i; return true; }
            // Free once recording is past this frame
            __atomic_fetch_sub(&refs[i], 1, __ATOMIC_RELEASE);
            return false;
        }
    }
    const PackHead *b = packed[i];
    return b && unpackView(i, b, v);
}

void recViewEnd(RecView *v)
{
    if (v->pin >= 0) __atomic_fetch_sub(&refs[v->pin], 1, __ATOMIC_RELEASE);
    if (v->slot >= 0) { LightLock_Lock(&unpLock); unp[v->slot].refs--; LightLock_Unlock(&unpLock); }
    free(v->own);
    memset(v, 0, sizeof *v);
    v->pin = v->slot = -1;
}

bool recHas(int i) { return i >= 0 && i < count && (frames[i] || packed[i]); }
