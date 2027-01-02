#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "settings.h"
#include "autoalign.h"
#include "layout.h"
#include "workers.h"
#include "render.h"
#include "livealign.h"
#include "campump.h"
#include "camgate.h"
#include "video.h"

#define LUMA_MAX (256 * 192)
#define GPU_TMP_BYTES (640 * 480 * 2)
#define GPU_HALF_BYTES (320 * 240 * 2)
#define GPU_OUT_BYTES (200 * 144 * 2)


// Weird ass bug
// For some reason, starting live align with 400x240 on O3DS in particular with 3D active causes the entire system to lock up
// N3DS doesn't have this problem, but on emulation it cries about cache.
// Log writes to a file, while safe widths falls back to shrinking on the CPU instead. Slower, but functional.
// moved log to header

int liveDbgFrames = 0;      
static bool dbgArm = false; 

#if LIVE_DEBUG_LOG
// Guard for checking if the GPU wrote beyond its allocated buffer.
#define GPU_GUARD (64 * 1024)   
#else
#define GPU_GUARD 0
#endif

#if LIVE_DEBUG_LOG
static void dbg(const char *fmt, int a, int b, int c)
{
    FILE *f = fopen("sdmc:/Polaris/livealign.txt", "a");
    if (!f) return;
    fprintf(f, "%llu ", (unsigned long long)osGetTime());
    fprintf(f, fmt, a, b, c);
    fputc('\n', f);
    fclose(f);
}
#else
#define dbg(fmt, a, b, c) do { } while (0)
#endif

#if LIVE_DEBUG_LOG
void liveAlignLog(const char *fmt, int a, int b)
{
    dbg(fmt, a, b, 0);
}
#endif

#if LIVE_DEBUG_LOG
// To catch overwrites, fill the oversize with a pattern
static void guardFill(void *buf, u32 used, u32 total)
{
    if (used < total) memset((u8 *)buf + used, 0xA5, total - used);
    GSPGPU_FlushDataCache(buf, total);
}
// Report how much farther the GPU wrote
static void guardCheck(const char *name, void *buf, u32 used, u32 total)
{
    GSPGPU_InvalidateDataCache(buf, total);
    const u8 *p = (const u8 *)buf;
    u32 end = total;
    while (end > used && p[end - 1] == 0xA5) end--;
    dbg("guard %c: expected %d bytes, GPU wrote %d past that", name[0], (int)used, (int)(end - used));
}
#endif

typedef struct {
    bool gpu;
    const u16 *held[2];      // Frames waiting to be processed
    // Frame copies, CPU
    // gpu, shrink factor/size    
    // Both shrink luma in L/R
    int ds, ow, oh;
    bool flip, bgr;
    // both
    int w, h;
    // Which camera is Left when measured
    bool swapLR;              
    float focal, baseline;
    AlignResult res;         
    u32 ms;
} LiveJob;


static LiveJob job;
static int jobCore = -1;      
static u64 lastStart = 0;

// Gpu shrink image state, ready once the next frame starts
enum { GPU_IDLE, GPU_REQUESTED, GPU_QUEUED, GPU_READY };
static int gpuState = GPU_IDLE;
static const u16 *reqFrame[2];
static int reqW, reqH, reqDs;
// In linear mem
static u16 *gpuTmp, *gpuHalf, *gpuOut[2]; 
static u8 lumaL[LUMA_MAX], lumaR[LUMA_MAX];

// Result of comparing CPU <-> GPU shrink
static struct {
    int w, h;
    int verdict;             
    bool flip, bgr;
    u64 lastTry;
} check = { 0, 0, 0, false, true, 0 };



// If on N3DS use core 2, if on O3DS use Core1
static int pickCore(void)
{
    if (workersHasCore(2)) return 2;
    if (workersHasCore(1)) return 1;
    return -1;
}

// Video recording basically hogs the entirety of C1, so to have live align still function we run on C0
// Lower priority but still enough to align as we record
#define SLOW_PRIO 0x3E
static Thread slowThread;
static LightEvent slowGo;
static volatile bool slowBusy, slowQuit;
static bool slowMode(void) { return !workersHasCore(2) && videoBusy(); }

static void measureJob(void *arg);
static void slowMain(void *arg)
{
    // Set C0 as running core
    workersAllow(0);   
    for (;;) {
        LightEvent_Wait(&slowGo);
        if (slowQuit) return;
        measureJob(&job);
        __atomic_store_n(&slowBusy, false, __ATOMIC_RELEASE);
    }
}
static int startJob(int core)
{
    if (core) return workersStart(core, measureJob, &job);
    if (!slowThread) {
        LightEvent_Init(&slowGo, RESET_ONESHOT);
        slowThread = threadCreate(slowMain, NULL, 16 * 1024, SLOW_PRIO, 0, false);
        if (!slowThread) return -1;
    }
    __atomic_store_n(&slowBusy, true, __ATOMIC_RELEASE);
    LightEvent_Signal(&slowGo);
    return 0;
}
static bool jobBusy(void) { return jobCore ? workersBusy(jobCore) : __atomic_load_n(&slowBusy, __ATOMIC_ACQUIRE); }
static void jobWait(void)
{
    if (jobCore) workersWait(jobCore);
    else while (__atomic_load_n(&slowBusy, __ATOMIC_ACQUIRE)) svcSleepThread(1000000LL);
}
// Spead alignment workload over multiple frames
#define GLIDE 8
static int glide;

bool liveAlignAvailable(void) { return pickCore() >= 0; }

// At higher rates, leave out a few rows or use this as a fallback if the GPU couldn't shrink 
static int alignRows(void) { int h = (int)view.camH; return isFast((int)view.camW, h) ? h & ~31 : h; }

// Sizes the GPU can handle, shrink 2x or 4x with multiples of 8
static bool gpuSize(int w, int h, int *ds)
{
    int d = alignDownsampleFactor(w, h);
    *ds = d;
    if (d != 2 && d != 4) return false;
    // For some reason, tiled transfers need to be multiples of 32 
    if (w % 32 || (d == 4 && (w / 2) % 32)) return false;
    if ((w / 2) % 8 || (h / 2) % 8 || (w / d) % 8 || (h / d) % 8) return false;
    // Tiled -> linear output must be at least 64 wide
    if (w / d < 64) return false;
    return w * h * 2 <= GPU_TMP_BYTES && (w / 2) * (h / 2) * 2 <= GPU_HALF_BYTES && (w / d) * (h / d) * 2 <= GPU_OUT_BYTES;
}

static bool gpuBuffers(void)
{
    bool tmp = LIVE_DEBUG_LOG || !renderShrinkInVram();
    if (tmp && !gpuTmp) gpuTmp = linearAlloc(GPU_TMP_BYTES);
    if (tmp && !gpuHalf) gpuHalf = linearAlloc(GPU_HALF_BYTES);
    for (int e = 0; e < 2; e++)
        if (!gpuOut[e]) gpuOut[e] = linearAlloc(GPU_OUT_BYTES + GPU_GUARD);
    return (!tmp || (gpuTmp && gpuHalf)) && gpuOut[0] && gpuOut[1];
}


static void rgbToLuma(const u16 *src, int ow, int oh, bool flip, bool bgr, u8 *dst)
{
    for (int y = 0; y < oh; y++) {
        if (!(y & 7)) camGate();
        const u16 *row = src + (size_t)(flip ? oh - 1 - y : y) * ow;
        u8 *out = dst + (size_t)y * ow;
        for (int x = 0; x < ow; x++) {
            u32 p = row[x], hi = (p >> 11) & 31, lo = p & 31;
            out[x] = (u8)((bgr ? lo : hi) * 2 + ((p >> 5) & 63) + (bgr ? hi : lo));
        }
    }
}


// Check per resolution once so CPU/GPU agree
static void runCheck(const u16 *frame, int w, int h, int ds, char *msg, size_t msgSize)
{
    int ow = w / ds, oh = h / ds, n = ow * oh;
    check.lastTry = osGetTime();
    // Waits outside a frame
#if LIVE_DEBUG_LOG
    guardFill(gpuTmp, (u32)w * h * 2, GPU_TMP_BYTES);
    guardFill(gpuOut[0], (u32)n * 2, GPU_OUT_BYTES + GPU_GUARD);
    if (ds == 4) guardFill(gpuHalf, (u32)(w / 2) * (h / 2) * 2, GPU_HALF_BYTES);
#endif
    dbg("check %dx%d ds %d: GPU shrink...", w, h, ds);
    renderDownscale(frame, w, h, ds, gpuTmp, gpuHalf, gpuOut[0]);  
    dbg("check %dx%d ds %d: GPU shrink done", w, h, ds);
#if LIVE_DEBUG_LOG
    guardCheck("T", gpuTmp, (u32)w * h * 2, GPU_TMP_BYTES);
    guardCheck("O", gpuOut[0], (u32)n * 2, GPU_OUT_BYTES + GPU_GUARD);
    if (ds == 4) guardCheck("H", gpuHalf, (u32)(w / 2) * (h / 2) * 2, GPU_HALF_BYTES);
#endif
    GSPGPU_InvalidateDataCache(gpuOut[0], (u32)n * 2);
    GSPGPU_InvalidateDataCache(frame, (u32)w * h * 2);
    alignDownsample(frame, w, h, lumaL);

    u32 sad[4];
    for (int v = 0; v < 4; v++) {
        rgbToLuma(gpuOut[0], ow, oh, v & 1, (v & 2) != 0, lumaR);
        u32 s = 0;
        for (int i = 0; i < n; i++) { int d = lumaL[i] - lumaR[i]; s += (u32)(d < 0 ? -d : d); }
        sad[v] = s;
    }
    int best = 0;
    for (int v = 1; v < 4; v++) if (sad[v] < sad[best]) best = v;

    check.w = w; check.h = h;
    // More than 3 levels off
    if (sad[best] > (u32)n * 3) {                     
        check.verdict = -1;
        snprintf(msg, msgSize, " Live align: GPU shrink off at %dx%d", w, h);
    } else if ((u64)sad[best ^ 1] * 2 < (u64)sad[best] * 3 + (u64)n * 2) {
        check.verdict = 0;
    } else {
        check.verdict = 1;
        check.flip = best & 1;
        check.bgr = (best & 2) != 0;
        snprintf(msg, msgSize, " Live align: GPU shrink on");
    }
    dbgArm = true;
    dbg("check SAD %d per pixel x100, variant %d, verdict %d", (int)((u64)sad[best] * 100 / (u32)n), best, check.verdict);
}


static void measureJob(void *arg)
{
    LiveJob *j = (LiveJob *)arg;
    u64 t0 = svcGetSystemTick();
    for (int e = 0; e < 2; e++) if (j->held[e]) {
        camInvalidate(j->held[e], (u32)j->w * j->h * 2);
        alignDownsample(j->held[e], j->w, j->h, e ? lumaR : lumaL);
        pumpDrop(j->held[e]);
        j->held[e] = NULL;
    }
    if (j->gpu) {
        rgbToLuma(gpuOut[0], j->ow, j->oh, j->flip, j->bgr, lumaL);
        rgbToLuma(gpuOut[1], j->ow, j->oh, j->flip, j->bgr, lumaR);
    }
    j->res = alignMeasureLuma(lumaL, lumaR, j->ow, j->oh, j->ds, j->w, j->focal, j->baseline, t0);
    j->ms = msSince(t0);
}


void liveAlignCancel(void)
{
    if (jobCore >= 0) jobWait();
    jobCore = -1;
    glide = 0;
    if (gpuState == GPU_REQUESTED) gpuState = GPU_IDLE;
}

// Queue a reqested GPU Shrink and mark the previous one as done
// Call right after each eye is uploaded, left first
void liveAlignFrame(int eye)
{
    if (!eye && gpuState == GPU_QUEUED) gpuState = GPU_READY;
    if (gpuState != GPU_REQUESTED) return;
    renderDownscale(reqFrame[eye], reqW, reqH, reqDs, gpuTmp, gpuHalf, gpuOut[eye]);
    if (eye) gpuState = GPU_QUEUED;
}

static void setJobCommon(Settings *s, int w, int h)
{
    job.w = w; job.h = h;
    job.swapLR = s->swapLR;
    job.focal = focalPx();
    job.baseline = layoutBaseLineMm();
}


bool liveAlignUpdate(Settings *s, const u16 *left, const u16 *right, bool active, char *msg, size_t msgSize)
{
    bool changed = false;
    const bool slow = slowMode();
    if (glide > 0 && active && slow) {
        glide--;
        layoutApplyAlign(s, &job.res, (float)job.w, true);
        changed = true;
    }
    
    if (jobCore >= 0 && !jobBusy()) {
        jobWait();
        jobCore = -1;
        dbg("measure done in %d ms, ok %d", (int)job.ms, job.res.ok, 0);
        if (active && job.swapLR == s->swapLR) {
            if (job.res.ok) {
                layoutApplyAlign(s, &job.res, (float)job.w, true);
                glide = slow ? GLIDE : 0;
                float dx = job.res.dx * view.camW / job.w;
                if (dx > 0.5f) snprintf(msg, msgSize, " Live align: %.0fpx ~%.1fm %lums", dx,
                                        job.focal * job.baseline / job.res.dx / 1000.0f, (unsigned long)job.ms);
                else           snprintf(msg, msgSize, " Live align: %.0fpx (far) %lums", dx, (unsigned long)job.ms);
                changed = true;
            } else {
                // not enough detail
                snprintf(msg, msgSize, "%s", job.res.msg);  
            }
        }
    }

    if (!active) {
        if (gpuState == GPU_REQUESTED || gpuState == GPU_READY) gpuState = GPU_IDLE;
        return changed;
    }
    int core = slow ? 0 : pickCore();
    if (core < 0 || jobCore >= 0) return changed;

    // GPU side done
    if (gpuState == GPU_READY) {
        gpuState = GPU_IDLE;
        if (reqW == (int)view.camW && reqH == alignRows()) {
            for (int e = 0; e < 2; e++) camInvalidate(gpuOut[e], (u32)(reqW / reqDs) * (reqH / reqDs) * 2);
            job.gpu = true;
            job.ds = reqDs; job.ow = reqW / reqDs; job.oh = reqH / reqDs;
            job.flip = check.flip; job.bgr = check.bgr;
            setJobCommon(s, reqW, reqH);
            dbg("measure (GPU) on core %d, %dx%d", core, reqW, reqH);
            glide = 0;
            jobCore = startJob(core);
        }
        return changed;
    }
    if (gpuState != GPU_IDLE || !left || !right) return changed;  

    u64 now = osGetTime();
    if (now - lastStart < (slow ? LIVE_ALIGN_MS_VIDEO : core == 2 ? LIVE_ALIGN_MS_N3DS : LIVE_ALIGN_MS) || (slow && videoBehind())) return changed;
    lastStart = now;
    int w = (int)view.camW, h = alignRows(), ds;

    bool gpuOk = gpuSize(w, h, &ds), bufOk = gpuOk && gpuBuffers();
    if (gpuOk && !bufOk) dbg("%dx%d: GPU buffers failed, %d KB linear free", w, h, (int)(linearSpaceFree() / 1024));
    if (bufOk) {
        if (check.w != w || check.h != h || (check.verdict == 0 && now - check.lastTry > 2000)) {
            runCheck(left, w, h, ds, msg, msgSize);
            // Measure next frame on
            return changed;  
        }
        if (check.verdict == 1) {
            reqFrame[0] = left; reqFrame[1] = right;
            reqW = w; reqH = h; reqDs = ds;
            dbg("request GPU shrink %dx%d", w, h, 0);
#if LIVE_DEBUG_LOG
            if (dbgArm) { dbgArm = false; liveDbgFrames = 12; }
#endif
            gpuState = GPU_REQUESTED;   
            return changed;
        }

    }

    // Fallback on CPU if shrinks failed, use CPU instead
    size_t bytes = (size_t)w * h * 2;
    ds = alignDownsampleFactor(w, h);
    glide = 0;
    if (slow && pumpExtraHas(left) && pumpExtraHas(right)) {
        // If frames took too long on main, hold them
        pumpHold(left); pumpHold(right);
        job.held[0] = left; job.held[1] = right;
    } else {
        GSPGPU_InvalidateDataCache(left, bytes);
        GSPGPU_InvalidateDataCache(right, bytes);
        alignDownsample(left, w, h, lumaL);
        alignDownsample(right, w, h, lumaR);
    }
    job.gpu = false;
    job.ds = ds; job.ow = w / ds; job.oh = h / ds;
    setJobCommon(s, w, h);
    dbg("measure (CPU) on core %d, %dx%d", core, w, h);
    jobCore = startJob(core);
    if (jobCore < 0) for (int e = 0; e < 2; e++) if (job.held[e]) { pumpDrop(job.held[e]); job.held[e] = NULL; }
    return changed;
}

void liveAlignExit(void)
{
    liveAlignCancel();
    if (slowThread) {
        slowQuit = true;
        LightEvent_Signal(&slowGo);
        threadEnd(&slowThread);
    }
    for (int e = 0; e < 2; e++) {
        if (gpuOut[e]) linearFree(gpuOut[e]);
        gpuOut[e] = NULL;
    }
    if (gpuTmp) linearFree(gpuTmp);
    if (gpuHalf) linearFree(gpuHalf);
    gpuTmp = gpuHalf = NULL;
}
