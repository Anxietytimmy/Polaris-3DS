// Camera -> JPG on every core -> AVI on the SD card
// Frames stay where the camera wrote them until they're encoded, nothing gets copied

#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include "video.h"
#include "jpgfast.h"
#include "campump.h"
#include "camgate.h"
#include "layout.h"
#include "photo.h"
#include "workers.h"

#define CORES 4
#define JOBS 128                        // more than there are buffers
#define OUTS 64                         // the card can stall for more than half a second
#define OUT_ROOM (6u * 1024 * 1024)     // memory for finished pictures
#define HEAP_LEFT (3u * 1024 * 1024)
#define LINEAR_LEFT (4u * 1024 * 1024)
#define MIN_FRAMES 8
#define SD_BYTES (256 * 1024)
#define MOVI_AT 2048
#define MAX_BYTES 1950000000u           // plain AVI ends at 2GB
#define IDX_PART 4096                   // frames
#define IDX_PARTS 96
#define QUALITY 80
#define AUTO_US 33430                   // 30FPS, for the modes that slow down in the dark

static double msOf(u64 ticks) { return (double)ticks / CPU_TICKS_PER_MSEC; }
static bool isNew(void)
{
    static int is = -1;
    if (is < 0) { bool n = false; APT_CheckNew3DS(&n); is = n; }
    return is;
}

// ---- What gets recorded

typedef struct { JpgView v; int every, fps; } Plan;   // every = 2 takes every other frame

// Pixels per second O3DS can encode while the cameras run, out of 5 million
#define OLD_BUDGET 4700000
#define OLD_BUDGET_TWO 4500000          // both cameras also need the memory

// O3DS can't shrink two 640x480 pictures in time, the cameras do it for free
const SizeOpt *videoSource(const Settings *s)
{
    if (isNew() || s->mode != MODE_3D || s->rate >= RATE_FAST || SIZES[s->size].w < 640) return NULL;
    for (int i = 0; i < NUM_SIZES; i++) if (SIZES[i].size == SIZE_QVGA) return &SIZES[i];
    return NULL;
}

static void makePlan(const Settings *s, Plan *p)
{
    static const u8 FPS[RATE_FAST] = { 30, 30, 30, 20, 15, 10, 5 };
    const bool fast = s->rate >= RATE_FAST, two = isDual(s), pair = s->mode == MODE_3D;
    const SizeOpt *z = fast ? &FASTS[s->rate - RATE_FAST].size : videoSource(s);
    if (!z) z = &SIZES[s->size];
    const bool now = z->w == (int)view.camW && z->h == (int)view.camH;   // else the cameras aren't there yet
    int fps = !fast ? FPS[s->rate] : two ? 56 : 59;
    JpgView *v = &p->v;
    memset(p, 0, sizeof *p);
    v->srcW = z->w; v->srcH = z->h;
    v->quality = QUALITY;
    v->kind = pair ? JPG_PAIR : JPG_ONE;
    v->stepX = isSquashed(z->w, z->h) ? 2 : 1;
    v->stepY = 1;
    int x0 = 0, x1 = z->w;
    if (pair && now) { x0 = clampi((int)view.canvasX0, 0, z->w - 32); x1 = clampi((int)view.canvasX1, x0 + 32, z->w); }
    if (s->mode == MODE_DUAL && now && view.canvasX1 > view.camW + 16.0f) { v->kind = JPG_WIDE; x1 = (int)view.canvasX1; }
    int rows = z->h, most = 4096;
    if (!isNew()) {
        const int budget = two ? OLD_BUDGET_TWO : OLD_BUDGET;
        const int px = (x1 - x0) / v->stepX * rows * (pair ? 2 : 1) * fps;
        if (fast) {
            // Full size would need about twice the CPU. Lower and not so wide is closer than half the detail
            if (isSquashed(z->w, z->h)) rows = 192;
            else if (s->mode != MODE_DUAL) { rows = 224; most = 320; }
        } else if (px > budget && z->w > 400) { v->stepX = v->stepY = 2; rows /= 2; }
        if (pair && !fast && px > budget) { most = 304; if (rows > 240) rows = 240; }
    }
    int w = (x1 - x0) / v->stepX;
    if (w > most) { x0 += (w - most) / 2 * v->stepX; w = most; }
    // Blocks of 16, what's left over goes on both sides. Except behind the seam, there it's all on the right
    const int cut = w & 15;
    w -= cut;
    if (v->kind != JPG_WIDE) x0 += cut / 2 * v->stepX;
    if (w < 16) w = 16;
    v->w = w;
    v->h = rows & ~1;
    v->x0 = x0 & ~1;
    v->y0 = (z->h - v->h * v->stepY) / 2;
    p->every = 1;
    if (!isNew()) while (w * v->h * (pair ? 2 : 1) * (fps / p->every) > (two ? OLD_BUDGET_TWO : OLD_BUDGET)) p->every++;
    p->fps = fps / p->every;
}

void videoSizeText(const Settings *s, char *out, size_t n)
{
    Plan p;
    makePlan(s, &p);
    size_t len = snprintf(out, n, "%dx%d%s", p.v.w, p.v.h, p.v.kind == JPG_PAIR ? " x2" : "");
    if (p.every > 1 && len < n) snprintf(out + len, n - len, " %dFPS", p.fps);
}

// ---- Recording

typedef struct { const u16 *l, *r; u64 tick; JpgRight at; } Job;
typedef struct { u8 *p; int n; u64 tick; volatile bool ready; } Done;
static JpgFast jpg;
static struct {
    volatile bool on, busy;
    volatile bool finished;       // the writer is through
    Job job[JOBS];
    volatile u32 head, tail;      // tail under lock
    LightLock lock;
    LightSemaphore jobs, outs;
    LightEvent done;
    Thread enc[CORES], writer;
    u16 *frames;                  // camera buffers
    int nFrames, every;
    u32 seen;
    u8 *outMem, *out[OUTS];
    int freeOut, outCap;
    Done order[JOBS];
    volatile u32 total;           // frames in all once it's over
    volatile bool over;
    u32 drops, overflows;         // pump's counters when it started
    u32 lostEven;                 // what they say, for when the times don't
    u64 tick0, tick1;             // first and last one added
    Affine xf;                    // live align keeps going
    JpgRight at;
    char file[16], why[24];
    // Writer
    int fd, err;
    volatile bool failed, full;
    u8 *sd;
    u32 sdUsed, period;
    bool even;                    // frames go where the clock says and not one after the other
    u64 first, last;
    volatile u32 bytes, missing;
    u32 *idx[IDX_PARTS];          // sizes
    u32 nIdx, maxBytes;
    u32 diskBytes, diskFrames;    // what really got written
} vid;

bool videoOn(void) { return vid.on; }
bool videoBusy(void) { return vid.busy; }
bool videoLastFailed(void) { return vid.failed; }
static int waiting(void) { return (int)(__atomic_load_n(&vid.head, __ATOMIC_ACQUIRE) - __atomic_load_n(&vid.tail, __ATOMIC_ACQUIRE)); }

bool videoBehind(void) { return vid.on && waiting() * 5 > vid.nFrames; }

static void encMain(void *arg)
{
    const JpgView *v = &jpg.v;
    // Only the rows it reads. The right camera is a bit off, it gets all of them
    const int row0 = v->y0 * v->srcW, rows = v->h * v->stepY;
    for (;;) {
        // Room for the result first, or later frames could take what the next one in line needs
        LightSemaphore_Acquire(&vid.outs, 1);
        LightSemaphore_Acquire(&vid.jobs, 1);
        LightLock_Lock(&vid.lock);
        const u32 at = vid.tail;
        const bool any = at != __atomic_load_n(&vid.head, __ATOMIC_ACQUIRE);
        const Job k = vid.job[at % JOBS];
        u8 *o = NULL;
        if (any) { __atomic_store_n(&vid.tail, at + 1, __ATOMIC_RELEASE); o = vid.out[--vid.freeOut]; }
        LightLock_Unlock(&vid.lock);
        if (!any) return;         // over
        workersMark(true);
        camInvalidate(k.l + row0, (u32)v->srcW * rows * 2);
        if (k.r) camInvalidate(k.r, (u32)v->srcW * v->srcH * 2);
        const int n = jpgFastEncode(&jpg, k.l, k.r, &k.at, o, vid.outCap);
        pumpDrop(k.l);
        if (k.r) pumpDrop(k.r);
        workersMark(false);
        Done *d = &vid.order[at % JOBS];
        d->p = o; d->n = n; d->tick = k.tick;
        __atomic_store_n(&d->ready, true, __ATOMIC_RELEASE);
        LightEvent_Signal(&vid.done);
    }
}

// ---- AVI

static void sdFlush(void)
{
    if (!vid.sdUsed) return;
    if (!vid.failed) {
        errno = 0;
        if (write(vid.fd, vid.sd, vid.sdUsed) != (ssize_t)vid.sdUsed) { vid.err = errno; vid.failed = true; }
        else { vid.diskBytes += vid.sdUsed; vid.diskFrames = vid.nIdx; }
    }
    vid.sdUsed = 0;
}
static void sdPut(const void *p, u32 n)
{
    const u8 *at = p;
    vid.bytes += n;
    while (n) {
        u32 k = SD_BYTES - vid.sdUsed < n ? SD_BYTES - vid.sdUsed : n;
        memcpy(vid.sd + vid.sdUsed, at, k);
        vid.sdUsed += k; at += k; n -= k;
        if (vid.sdUsed == SD_BYTES) sdFlush();
    }
}
// Nothing in it = players show the last one again
static void aviFrame(const u8 *p, u32 n)
{
    const u32 part = vid.nIdx / IDX_PART;
    if (vid.full || part >= IDX_PARTS || (!vid.idx[part] && !(vid.idx[part] = malloc(IDX_PART * sizeof(u32))))) { vid.full = true; return; }
    u32 h[2];
    memcpy(h, "00dc", 4); h[1] = n;
    sdPut(h, 8);
    if (n) sdPut(p, n);
    if (n & 1) sdPut("", 1);
    vid.idx[part][vid.nIdx++ % IDX_PART] = n;
    if (vid.bytes > MAX_BYTES) vid.full = true;
}

static u8 *put32(u8 *p, u32 v) { memcpy(p, &v, 4); return p + 4; }
static u8 *put4(u8 *p, const char *s) { memcpy(p, s, 4); return p + 4; }
// Everything in front of the first frame, MOVI_AT bytes. movi = size of what's in the list
static void aviHead(u8 *b, u32 frames, u32 usPerFrame, u32 movi, u32 riff, bool index)
{
    memset(b, 0, MOVI_AT);
    const u32 w = (u32)jpg.cols * 16, h = (u32)jpg.v.h, big = vid.maxBytes;
    u8 *p = put4(b, "RIFF"); p = put32(p, riff); p = put4(p, "AVI ");
    p = put4(p, "LIST"); p = put32(p, 4 + 64 + 12 + 64 + 48); p = put4(p, "hdrl");
    p = put4(p, "avih"); p = put32(p, 56);
    p = put32(p, usPerFrame); p = put32(p, (u32)((u64)big * 1000000 / usPerFrame)); p = put32(p, 0); p = put32(p, index ? 0x10 : 0);
    p = put32(p, frames); p = put32(p, 0); p = put32(p, 1); p = put32(p, big); p = put32(p, w); p = put32(p, h); p += 16;
    p = put4(p, "LIST"); p = put32(p, 4 + 64 + 48); p = put4(p, "strl");
    p = put4(p, "strh"); p = put32(p, 56); p = put4(p, "vids"); p = put4(p, "MJPG"); p += 12;
    p = put32(p, usPerFrame); p = put32(p, 1000000); p = put32(p, 0); p = put32(p, frames); p = put32(p, big); p = put32(p, 0xFFFFFFFF); p = put32(p, 0);
    p = put32(p, 0); p = put32(p, w | h << 16);
    p = put4(p, "strf"); p = put32(p, 40); p = put32(p, 40); p = put32(p, w); p = put32(p, h); p = put32(p, 1 | 24 << 16); p = put4(p, "MJPG"); p = put32(p, w * h * 3); p += 16;
    const u32 pad = MOVI_AT - 12 - (u32)(p - b) - 8;
    p = put4(p, "JUNK"); p = put32(p, pad); p += pad;
    p = put4(p, "LIST"); p = put32(p, movi); put4(p, "movi");
}

static void aviFinish(void)
{
    const u32 movi = vid.bytes - MOVI_AT + 4;
    u32 at = 4, e[4];
    memcpy(e, "idx1", 4); e[1] = vid.nIdx * 16;
    sdPut(e, 8);
    for (u32 i = 0; i < vid.nIdx; i++) {
        const u32 n = vid.idx[i / IDX_PART][i % IDX_PART];
        memcpy(e, "00dc", 4); e[1] = 0x10; e[2] = at; e[3] = n;
        sdPut(e, 16);
        at += 8 + n + (n & 1);
    }
    sdFlush();
    if (vid.fd < 0) return;
    if (vid.failed ? !vid.diskFrames : !vid.nIdx) {
        // Stopped before the first frame, or nothing could be written
        char path[64];
        snprintf(path, sizeof path, PHOTO_DIR "/%s", vid.file);
        close(vid.fd);
        vid.fd = -1;
        unlink(path);
        vid.failed = true;
        return;
    }
    u32 us = (u32)(vid.period / CPU_TICKS_PER_USEC + 0.5);
    if (!vid.even && vid.nIdx > 1 && vid.last > vid.first) us = (u32)(msOf(vid.last - vid.first) * 1000 / (vid.nIdx - 1) + 0.5);
    if (!us) us = AUTO_US;
    // With a full card the file still plays up to there, just without an index
    const bool ok = !vid.failed;
    if (ok || vid.diskBytes > MOVI_AT) {
        aviHead(vid.sd, ok ? vid.nIdx : vid.diskFrames, us, ok ? movi : vid.diskBytes - MOVI_AT + 4, (ok ? vid.bytes : vid.diskBytes) - 8, ok);
        if ((lseek(vid.fd, 0, SEEK_SET) != 0 || write(vid.fd, vid.sd, MOVI_AT) != MOVI_AT) && ok) { vid.err = errno; vid.failed = true; }
    }
    if (close(vid.fd) && !vid.failed) { vid.err = errno; vid.failed = true; }
    vid.fd = -1;
}

static void addBlank(void) { aviFrame(NULL, 0); vid.missing++; }

static void writerMain(void *arg)
{
    char path[64];
    mkdir(PHOTO_DIR, 0777);
    snprintf(path, sizeof path, PHOTO_DIR "/%s", vid.file);
    vid.fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (vid.fd < 0) { vid.err = errno; vid.failed = true; }
    aviHead(vid.sd, 0, AUTO_US, 4, 0, false);
    vid.sdUsed = vid.bytes = MOVI_AT;
    for (u32 at = 0; ; ) {
        Done *d = &vid.order[at % JOBS];
        if (!__atomic_load_n(&d->ready, __ATOMIC_ACQUIRE)) {
            if (__atomic_load_n(&vid.over, __ATOMIC_ACQUIRE) && at == vid.total) break;
            LightEvent_Wait(&vid.done);
            continue;
        }
        if (!vid.nIdx) vid.first = d->tick;
        else if (vid.even) while (!vid.full && (s64)(d->tick - vid.first) > (s64)vid.nIdx * vid.period + vid.period / 2) aviFrame(NULL, 0);
        else for (s64 gap = (s64)(d->tick - vid.last) - vid.period; !vid.full && gap > vid.period / 2; gap -= vid.period) addBlank();
        vid.last = d->tick;
        if ((u32)d->n > vid.maxBytes) vid.maxBytes = (u32)d->n;
        if (d->n) aviFrame(d->p, (u32)d->n);
        else addBlank();
        d->ready = false;
        LightLock_Lock(&vid.lock);
        vid.out[vid.freeOut++] = d->p;
        LightLock_Unlock(&vid.lock);
        LightSemaphore_Release(&vid.outs, 1);
        at++;
    }
    aviFinish();
    __atomic_store_n(&vid.finished, true, __ATOMIC_RELEASE);
}

// ---- Start and stop

static void freeAll(void)
{
    free(vid.outMem); free(vid.sd);
    for (int i = 0; i < IDX_PARTS; i++) { free(vid.idx[i]); vid.idx[i] = NULL; }
    if (vid.frames) linearFree(vid.frames);
    vid.outMem = vid.sd = NULL;
    vid.frames = NULL;
}

// Camera buffers for as many frames as there's room for
static bool makeFrames(u32 bytes, bool two, int want)
{
    bytes = (bytes + 0x7F) & ~0x7Fu;
    const u32 one = bytes * (two ? 2 : 1), room = linearSpaceFree();
    int n = room > LINEAR_LEFT ? (int)((room - LINEAR_LEFT) / one) : 0;
    if (n > want) n = want;
    while (n >= MIN_FRAMES && !(vid.frames = linearMemAlign((size_t)n * one, 0x80))) n -= n > 2 * MIN_FRAMES ? 2 : 1;
    if (!vid.frames) return false;
    // Whatever was here before could still get written over a camera frame. In pieces, the cameras are running
    for (u32 at = 0, all = (u32)n * one; at < all; at += 128 * 1024)
        camFlush((u8 *)vid.frames + at, all - at < 128 * 1024 ? all - at : 128 * 1024);
    vid.nFrames = n;
    return true;
}

bool videoStart(const Settings *s, char *msg, size_t n)
{
    if (vid.busy) return false;
    Plan p;
    makePlan(s, &p);
    const bool two = isDual(s);
    if (!jpgFastSetup(&jpg, &p.v)) { snprintf(msg, n, " Video doesn't work with this size"); return false; }
    vid.xf = view.rightXf;
    jpgFastRight(&jpg, &vid.xf, &vid.at);
    LightLock_Init(&vid.lock);
    vid.head = vid.tail = vid.total = vid.seen = 0;
    vid.over = vid.finished = vid.failed = vid.full = false;
    memset(vid.order, 0, sizeof vid.order);
    vid.sdUsed = vid.bytes = vid.missing = vid.nIdx = vid.maxBytes = vid.diskBytes = vid.diskFrames = 0;
    vid.first = vid.last = vid.tick0 = vid.tick1 = 0;
    vid.err = 0;
    vid.lostEven = 0;
    vid.why[0] = '\0';
    vid.every = p.every;
    u32 per = camGatePeriod(two ? 0 : s->cam == 1);
    vid.even = !per || s->rate == 1 || s->rate == 2;
    if (vid.even) per = (u32)(AUTO_US * CPU_TICKS_PER_USEC);
    vid.period = per * (u32)p.every;
    // 4 bits a pixel, normal pictures need around 1
    vid.outCap = jpg.cols * 16 * p.v.h / 2 + 4096;

    vid.sd = malloc(SD_BYTES);
    size_t room = heapFreeBytes();
    room = room > HEAP_LEFT ? room - HEAP_LEFT : 0;
    if (room > OUT_ROOM) room = OUT_ROOM;
    int outs = (int)(room / (size_t)vid.outCap);
    if (outs > OUTS) outs = OUTS;
    while (outs > CORES && !(vid.outMem = malloc((size_t)outs * (size_t)vid.outCap))) outs--;
    if (!vid.sd || !vid.outMem || !makeFrames((u32)p.v.srcW * p.v.srcH * 2, two, clampi(p.fps * p.every * 8 / 5, 2 * MIN_FRAMES, PUMP_EXTRA))) {   // 1.6 seconds
        freeAll();
        snprintf(msg, n, " Video: not enough memory, clear RAM");
        return false;
    }
    vid.freeOut = outs;
    for (int i = 0; i < outs; i++) vid.out[i] = vid.outMem + (size_t)i * (size_t)vid.outCap;
    LightSemaphore_Init(&vid.jobs, 0, 1000);
    LightSemaphore_Init(&vid.outs, (s16)outs, 1000);
    LightEvent_Init(&vid.done, RESET_ONESHOT);
    snprintf(vid.file, sizeof vid.file, "POL_%04d%s.avi", photoTakeNumber(), p.v.kind == JPG_PAIR ? "_3D" : "");

    vid.writer = threadOn(writerMain, NULL, 16 * 1024, prioBelow(-1), -2, false);
    int made = 0;
    for (int c = 0; vid.writer && c < (isNew() ? CORES : 2); c++) {
        // Below everything else. Live align shares core 2, it goes first
        vid.enc[c] = threadCreate(encMain, NULL, 16 * 1024, c == 2 ? prioBelow(1) : 0x3F, c, false);
        made += vid.enc[c] != NULL;
    }
    vid.busy = true;
    if (!made) {
        videoStop("no threads");
        videoFinish();
        vid.failed = true;
        snprintf(msg, n, " Video: not enough memory, clear RAM");
        return false;
    }
    u16 *const mem[2] = { two || s->cam != 1 ? vid.frames : NULL,
                          two ? (u16 *)((u8 *)vid.frames + (size_t)vid.nFrames * ((p.v.srcW * p.v.srcH * 2 + 0x7F) & ~0x7F)) : s->cam == 1 ? vid.frames : NULL };
    pumpExtra(mem, ((u32)p.v.srcW * p.v.srcH * 2 + 0x7F) & ~0x7Fu, vid.nFrames);
    vid.drops = pumpDrops();
    vid.overflows = pumpOverflows();
    vid.on = true;
    return true;
}

void videoAdd(const u16 *left, const u16 *right, u64 tick)
{
    // The ones from before it started are somewhere else
    if (!vid.on || !pumpExtraHas(left) || (right && !pumpExtraHas(right))) return;
    if (vid.seen++ % (u32)vid.every) return;
    pumpHold(left);
    if (right) pumpHold(right);
    if (right && memcmp(&vid.xf, &view.rightXf, sizeof vid.xf)) {
        vid.xf = view.rightXf;
        jpgFastRight(&jpg, &vid.xf, &vid.at);
    }
    const u32 h = vid.head;
    vid.job[h % JOBS] = (Job){ left, right, tick, vid.at };
    __atomic_store_n(&vid.head, h + 1, __ATOMIC_RELEASE);
    LightSemaphore_Release(&vid.jobs, 1);
    if (!vid.tick0) vid.tick0 = tick;
    vid.tick1 = tick;
}

static const char *failText(void) { return !vid.nIdx && vid.fd < 0 && !vid.err ? "no frames" : !vid.diskBytes ? "can't write" : vid.err == ENOSPC || !vid.err ? "SD card full" : "SD card error"; }

const char *videoStopReason(void)
{
    if (!vid.on) return NULL;
    if (vid.failed) return failText();
    return vid.full ? "2GB limit" : NULL;
}

static u32 lost(void)
{
    // Nobody can tell from the times if it slows down on its own
    if (vid.on && vid.even) vid.lostEven = pumpDrops() - vid.drops + pumpOverflows() - vid.overflows;
    return vid.missing + vid.lostEven;
}

void videoStop(const char *why)
{
    if (!vid.busy || vid.over) return;
    lost();
    vid.on = false;
    snprintf(vid.why, sizeof vid.why, "%s", why ? why : "");
    pumpExtra(NULL, 0, 0);
    vid.total = vid.head;
    // One more job each, there's nothing behind it
    LightSemaphore_Release(&vid.jobs, CORES);
    __atomic_store_n(&vid.over, true, __ATOMIC_RELEASE);
    if (vid.writer) LightEvent_Signal(&vid.done);
}

bool videoDone(void)
{
    if (!vid.busy || !vid.over || (vid.writer && !__atomic_load_n(&vid.finished, __ATOMIC_ACQUIRE)) || !pumpExtraIdle()) return false;
    // Encoders are out of work before the writer is
    for (int c = 0; c < CORES; c++) threadEnd(&vid.enc[c]);
    threadEnd(&vid.writer);
    freeAll();
    vid.busy = false;
    return true;
}

// Camera buffers stay until the next videoDone
void videoFinish(void)
{
    if (!vid.busy) return;
    videoStop(NULL);
    while (vid.writer && !__atomic_load_n(&vid.finished, __ATOMIC_ACQUIRE)) svcSleepThread(5000000LL);
}

void videoStatusText(char *out, size_t n)
{
    const u32 lostAll = lost();
    const int secs = vid.tick0 ? (int)(msOf(vid.tick1 - vid.tick0 + vid.period) / 1000 + 0.05) : 0, left = waiting();
    if (vid.on) {
        size_t len = snprintf(out, n, " Video %d:%02d  %.1f MB", secs / 60, secs % 60, vid.bytes / 1048576.0);
        if (lostAll && len < n) len += snprintf(out + len, n - len, "  LOST %lu", (unsigned long)lostAll);
        // Falling behind, or the card takes its time
        if (left * 4 > vid.nFrames && len < n) snprintf(out + len, n - len, "  buffer %d%%", left * 100 / vid.nFrames);
    } else if (!vid.finished) snprintf(out, n, " Saving video, %d frames left", left);
    else if (vid.failed && !vid.diskFrames) snprintf(out, n, " Video failed: %s", failText());
    else {
        size_t len = snprintf(out, n, " %s %d:%02d", vid.file, secs / 60, secs % 60);
        if (vid.why[0] && len < n) len += snprintf(out + len, n - len, " (%s)", vid.why);
        if (lostAll && len < n) snprintf(out + len, n - len, ", %lu lost", (unsigned long)lostAll);
    }
}
