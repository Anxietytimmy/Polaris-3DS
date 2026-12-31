// View photos, shocking ability I know

#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <sys/stat.h>
#include "settings.h"
#include "photo.h"     // PHOTO_DIR
#include "render.h"
#include "gallery.h"
#include "ramstore.h"
#include "framerec.h"
#include "gifsave.h"
#include "thumbs.h"
#include "hfralign.h"
#include "workers.h"
#include "reccodec.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_ONLY_GIF
#define STBI_NO_THREAD_LOCALS
#include "stb_image.h"

#define MAX_PHOTOS 30000

static char **galFiles = NULL;   
static int galCount = 0, galIdx = 0, galCap = 0;
static int vImgW = 0, vImgH = 0; 
static int galOrigW = 0, galOrigH = 0, galShrink = 1;
static long galBytes = 0;
static char galErr[40] = "";
static bool galStereo = false;
static bool galGif = false;
static int galTab = 0;
static int tabPos[2] = { -1, -1 };

// Get filename
static bool isImageName(const char *n)
{
    const char *dot = strrchr(n, '.');
    return dot && (!strcasecmp(dot, ".jpg") || !strcasecmp(dot, ".jpeg") || !strcasecmp(dot, ".png") || !strcasecmp(dot, ".gif"));
}

static bool isGifName(const char *n)
{
    const char *dot = strrchr(n, '.');
    return dot && !strcasecmp(dot, ".gif");
}

static int cmpName(const void *a, const void *b)
{
    return strcmp(*(char * const *)a, *(char * const *)b);
}


// Gif playback


// Look man the 3DS is slow as hell
// So this is spread into 3 threads, one loads the contents into a buffer.
// Another decodes and leaves the frames in memory unless it runs out. 
// If we are out of memory then its the same as before, double buffered and frames are dropped when it takes too long
// Main displays frames, but we decode ahead of time 
// Helpers on the other cores unpack the frames after that one, they only depend on each other once drawn
// All of this because no L2 btw.

#define GIF_RING        (1u << 20)          // read buffer
#define GIF_RING_CHUNK  (128 * 1024)        // SD read
#define GIF_KEEP_FREE   (8u * 1024 * 1024)  // Max mem for app 
#define LATE_MS         8                   // Half a refresh, or 60fps skips frames it still has time for
#define GIF_BUFFER_MAX  5000                // max dec time

// If a GIF runs out of memory, then pack its frames so we can store more without falling back into realtime decoding
// Decompress shortly before they're shown
typedef u32 __attribute__((may_alias, aligned(1))) u32a;
#define PLAY_SLOTS 3
#define PLAY_AHEAD 64                       // frames to look for the next packed one

#define DEC_HELPERS 2
#define DEC_JOBS (DEC_HELPERS + 3)          // frames read ahead of the one drawn

// emtpy if x1 <= 0
typedef struct { int x0, y0, x1, y1; } Rect;   

typedef struct { u16 *pic[2]; u64 at; int seq; Rect dirty; volatile bool ready; } AnimSlot;  
// Raw, palette indices, or like recordings
enum { F_RAW, F_INDEX, F_PACKED };
typedef struct { u16 *pic[2]; u16 delay; bool linear; u8 kind; } CachedFrame;
typedef struct { u16 *pic[2]; int seq; volatile bool ready; } PlaySlot;

// 8 Byte code entries, mainly to accomodate O3DS. Header holds 4 bytes to keep noisy gifs full.
// link = prefix code, where last byte << 12 and length << 20
typedef struct { u32 head, link; } LzwEnt;  

// A frame between the file and the canvas
enum { J_FREE, J_READY, J_BUSY, J_DONE };
typedef struct {
    volatile int state;
    int kind;                  // 1 = frame, 0 = file broken, -1 = GIF has only one
    u8 *data, *idx;            // compressed, pallete indicies
    size_t dataCap, idxCap, dn;
    int x, y, w, h, got, minSize;
    int transp, dispose, delay;
    bool interlaced, loop;     // loop = first frame of another pass
    const u16 *pal;
    u16 lpal[256];
    long end;                  // file offset after it
} DecJob;

static struct {
    FILE *f;
    long dataStart, fileEnd;   // frame start
    int w, h;                  // GIF size
    int ow, oh, shrink;        // shown size
    int stride;                // picture row length
    bool linear;               // slots in linear memory
    bool stereo;
    u16 gpal[256];             // colour table as 565
    bool hasGpal;
    u16 *canvas;               // current image data, w x h
    u16 *saved;                // restore previous frame
    // Frames in progress, jobRd is drawn next and jobWr read next
    DecJob job[DEC_JOBS];
    int nJobs;
    u32 jobRd, jobWr;
    bool jobEnd;               // nothing left to read
    LightLock jobLock;
    CondVar jobCv;
    Thread helper[DEC_HELPERS];
    LzwEnt *lzwTab[DEC_HELPERS];
    u32 helped;                // frames they unpacked
    int delay, transp, dispose;     // frame cntrl block
    Rect fr;                        // previous frame rectanlge
    int frDispose;                  // handle previous frame
    int frameDelay;                 // delay between frames
    int firstDelay;                 // frame 0's
    int frames;                     // frames this pass
    bool ours;                      // Saved by this app, 60fps works
    bool looped;                    // loop back to previous frames
    // Read-ahead
    u8 *ring;
    volatile u32 ringWr, ringRd;
    volatile bool ringErr;
    long pos, drawnPos;             // file offset read / drawn
    Thread reader;
    // Frame cache
    CachedFrame *cache;             // 4096 entries
    size_t cacheBudget, cacheUsed;
    volatile int cachedN;           // Frames 0 - X in memory
    volatile bool cacheDone;        // All frames
    u32 loadMs;                     // time that took
    volatile bool live;             // Empty memory, dec as usual
    volatile int liveFrom;
    volatile u32 cacheDelaySum;     // ms of GIF in memory
    volatile u32 p1Ticks;           // Dec time, for buffer time
    // Packed frames
    PlaySlot play[PLAY_SLOTS];
    Thread unpacker;
    s32 playPrio;
    bool noPack, noIndex;
    u8 *packTmp, *colIdx;           // rcEncode scratch, 565 -> palette index
    int packedN;
    size_t packedBytes;
    float packAcc;
    volatile u32 unpackMs;
    // Live playback
    AnimSlot slot[2];
    int show;                       // slot shown next
    AnimSlot *fuse;
    // Showing
    Thread thread;
    volatile bool stop;
    bool playing, started;
    volatile bool forceStart;
    volatile int nextSeq;           // next frame
    u64 due, openT;
    int bufPct;
    char err[32];
    // Stats
    volatile u32 rdTicks, lzwTicks, drawTicks, decCount, delaySum;
    u32 upTicks, shownN, shownDelay, skipN;
    u64 statT0;
    int statFps, statTarget, statRd, statLzw, statDraw, statUp;
} anim;


static inline u16 to565(const u8 *c) { return (u16)(((c[0] >> 3) << 11) | ((c[1] >> 2) << 5) | (c[2] >> 3)); }

static void rectAdd(Rect *r, Rect a)
{
    if (a.x1 <= a.x0 || a.y1 <= a.y0) return;
    if (r->x1 <= r->x0) { *r = a; return; }
    if (a.x0 < r->x0) r->x0 = a.x0;
    if (a.y0 < r->y0) r->y0 = a.y0;
    if (a.x1 > r->x1) r->x1 = a.x1;
    if (a.y1 > r->y1) r->y1 = a.y1;
}

// Give slots corresponding changes
static void markDirty(Rect r) { rectAdd(&anim.slot[0].dirty, r); rectAdd(&anim.slot[1].dirty, r); }

static void shrinkPair(AnimSlot *sl, int oy, int x0, int x1);

static void freePic(u16 *p, bool linear) { if (linear) linearFree(p); else free(p); }

static void animClose(void)
{
    anim.stop = true;
    if (anim.nJobs) {
        LightLock_Lock(&anim.jobLock);
        CondVar_Broadcast(&anim.jobCv);
        LightLock_Unlock(&anim.jobLock);
    }
    threadEnd(&anim.thread);
    for (int i = 0; i < DEC_HELPERS; i++) { threadEnd(&anim.helper[i]); free(anim.lzwTab[i]); }
    threadEnd(&anim.reader);
    threadEnd(&anim.unpacker);
    if (anim.f) fclose(anim.f);
    free(anim.ring);
    free(anim.canvas); free(anim.saved);
    for (int i = 0; i < DEC_JOBS; i++) { free(anim.job[i].idx); free(anim.job[i].data); }
    for (int s = 0; s < 2; s++)
        for (int e = 0; e < 2; e++) freePic(anim.slot[s].pic[e], anim.linear);
    for (int i = 0; i < anim.cachedN; i++)
        for (int e = 0; e < 2; e++) freePic(anim.cache[i].pic[e], anim.cache[i].linear);
    free(anim.cache);
    for (int i = 0; i < PLAY_SLOTS; i++) for (int e = 0; e < 2; e++) linearFree(anim.play[i].pic[e]);
    free(anim.packTmp); free(anim.colIdx);
    memset(&anim, 0, sizeof anim);
}

// Read-ahead

// Read from SD, wrap into first frame and file end
static bool ringFill(void)
{
    u32 at = anim.ringWr & (GIF_RING - 1), n = GIF_RING - at < GIF_RING_CHUNK ? GIF_RING - at : GIF_RING_CHUNK;
    // Read until we run out of memory
    size_t got = fread(anim.ring + at, 1, n, anim.f);   
    if (got == 0) {
        if (!feof(anim.f)) return false;
        clearerr(anim.f);
        return fseek(anim.f, anim.dataStart, SEEK_SET) == 0;
    }
    // Sync bytes
    __sync_synchronize();   
    anim.ringWr += (u32)got;
    return true;
}

// I sure do wonder
static void readerFn(void *arg)
{
    while (!anim.stop) {
        if (GIF_RING - (anim.ringWr - anim.ringRd) < GIF_RING_CHUNK) { svcSleepThread(1000000LL); continue; }
        if (!ringFill()) { anim.ringErr = true; break; }
    }
}

// n bytes from stream
static bool gRead(u8 *dst, u32 n)
{
    while (n) {
        u32 have;
        while ((have = anim.ringWr - anim.ringRd) == 0) {
            if (anim.ringErr || anim.stop) return false;
            if (!anim.reader) { if (!ringFill()) { anim.ringErr = true; return false; } }
            else svcSleepThread(500000LL);
        }
        __sync_synchronize();
        u32 at = anim.ringRd & (GIF_RING - 1), k = n < have ? n : have;
        if (k > GIF_RING - at) k = GIF_RING - at;
        if (dst) { memcpy(dst, anim.ring + at, k); dst += k; }
        __sync_synchronize();
        anim.ringRd += k;
        anim.pos += k;
        n -= k;
    }
    return true;
}

static int gByte(void) { u8 c; return gRead(&c, 1) ? c : -1; }

static bool readPal(u16 *pal, int n)
{
    u8 c[768];
    if (!gRead(c, (u32)n * 3)) return false;
    for (int i = 0; i < n; i++) pal[i] = to565(c + i * 3);
    return true;
}

static bool skipBlocks(void)
{
    int n;
    while ((n = gByte()) > 0) if (!gRead(NULL, (u32)n)) return false;
    return n == 0;
}

// ent has 4097 entries, [4096]: where adds go once the table is full
static __attribute__((noinline)) int lzwDecode(LzwEnt *ent, const u8 *d, size_t dn, int minSize, u8 *out, int n)
{
    if (minSize < 2 || minSize > 8) return 0;
    int clear = 1 << minSize, eoi = clear + 1;
    for (int i = 0; i < clear; i++) { ent[i].head = (u32)i; ent[i].link = ((u32)i << 12) | (1u << 20); }
    int size = minSize + 1, bump = 1 << size, next = clear + 2, prev = -1, pos = 0;
    u32 mask = (u32)bump - 1;
    size_t bit = 0, bits = dn * 8;
    while (pos < n) {
        // A code is at most 12 bits starting anywhere in a byte: 3 bytes always hold it
        if (bit + (size_t)size > bits) break;
        const u8 *q = d + (bit >> 3);
        int code = (int)((((u32)q[0] | ((u32)q[1] << 8) | ((u32)q[2] << 16)) >> (bit & 7)) & mask);
        bit += (size_t)size;
        if ((unsigned)(code - clear) <= 1u) {   // clear or end
            if (code == eoi) break;
            size = minSize + 1; bump = 1 << size; mask = (u32)bump - 1; next = clear + 2; prev = -1;
            continue;
        }
        if (__builtin_expect(prev < 0, 0)) {   // first code after a clear: a plain byte, nothing to add
            if (code >= clear) break;
        } else {
            if (code > next) break;   // corrupt
            // New entry: the previous string plus the first byte of this one (for code == next, that's the string itself)
            LzwEnt pe = ent[prev];
            u32 pl = pe.link >> 20, first = code < next ? (ent[code].head & 0xFF) : (pe.head & 0xFF);
            LzwEnt *ne = &ent[next];
            ne->head = pl < 4 ? pe.head | (first << (8 * pl)) : pe.head;
            ne->link = (u32)prev | (first << 12) | ((pl + 1) << 20);
            if (++next >= bump) {
                if (size < 12) { size++; bump <<= 1; mask = (u32)bump - 1; }
                else next = 4096;   // full: later adds go to the spare entry and are never used
            }
        }
        prev = code;
        LzwEnt e = ent[code];
        int L = (int)(e.link >> 20);
        if (pos + L <= n) {   // the 4 byte copy may spill into the spare bytes, later output covers it
            memcpy(out + pos, &e.head, 4);
            if (L > 4) {
                u32 lk = e.link;
                for (int i = pos + L - 1; i >= pos + 4; i--) { out[i] = (u8)(lk >> 12); lk = ent[lk & 0xFFF].link; }
            }
        } else {
            u32 lk = e.link;
            int i = pos + L - 1;
            while (i >= n) { lk = ent[lk & 0xFFF].link; i--; }   // clip when the frame ends
            for (; i >= pos; i--) { out[i] = (u8)(lk >> 12); lk = ent[lk & 0xFFF].link; }
        }
        pos += L;
    }
    return pos < n ? pos : n;

}

// undo the last frame if needed
static void applyDisposal(void)
{
    Rect r = anim.fr;
    if (r.x1 <= r.x0 || (anim.frDispose != 2 && anim.frDispose != 3)) return;
    int rw = r.x1 - r.x0;
    for (int y = r.y0; y < r.y1; y++) {
        u16 *dst = anim.canvas + (size_t)y * anim.w + r.x0;
        if (anim.frDispose == 3 && anim.saved) memcpy(dst, anim.saved + (size_t)(y - r.y0) * rw, (size_t)rw * 2);
        else memset(dst, 0, (size_t)rw * 2); 
    }
    markDirty(r);
}

// Read the next frame, 0 if the file is broken or closing, -1 if there's only one
static int parseFrame(DecJob *j)
{
    j->loop = false;
    for (;;) {
        int tag = anim.pos >= anim.fileEnd ? 0x3B : gByte();   
        if (tag == 0x21) {
            int label = gByte();
            if (label == 0xF9) {
                u8 b[6];
                if (!gRead(b, 6) || b[0] != 4) return 0;
                anim.dispose = (b[1] >> 2) & 7;
                anim.delay = (b[2] | (b[3] << 8)) * 10;
                anim.transp = (b[1] & 1) ? b[4] : -1;
                if (b[5] && (!gRead(NULL, b[5]) || !skipBlocks())) return 0;
            } else if (label < 0 || !skipBlocks()) {
                return 0;
            }
            continue;
        }
        if (tag == 0x2C) {
            u8 b[9];
            if (!gRead(b, 9)) return 0;
            j->x = b[0] | (b[1] << 8); j->y = b[2] | (b[3] << 8); j->w = b[4] | (b[5] << 8); j->h = b[6] | (b[7] << 8);
            j->pal = anim.gpal;
            if (b[8] & 0x80) {
                if (!readPal(j->lpal, 2 << (b[8] & 7))) return 0;
                j->pal = j->lpal;
            } else if (!anim.hasGpal) {
                return 0;
            }
            j->interlaced = b[8] & 0x40;
            j->minSize = gByte();
            // Gather data
            u64 t0 = svcGetSystemTick();
            size_t dn = 0;
            int n;
            while ((n = gByte()) > 0) {
                // 3 spare bytes for the last code
                if (dn + 255 + 3 > j->dataCap) {
                    size_t cap = j->dataCap ? j->dataCap * 2 : 64 * 1024;
                    u8 *p = realloc(j->data, cap);
                    if (!p) return 0;
                    j->data = p; j->dataCap = cap;
                }
                if (!gRead(j->data + dn, (u32)n)) return 0;
                dn += (size_t)n;
            }
            if (n < 0) return 0;
            if (dn) j->data[dn] = j->data[dn + 1] = j->data[dn + 2] = 0;
            j->dn = dn;
            // Clip to image
            if (!dn || j->x >= anim.w || j->y >= anim.h || j->w <= 0 || j->h <= 0) j->w = j->h = 0;
            // Frames can claim to be larger than the GIF itself
            size_t need = (size_t)j->w * j->h + 4;
            if (need > j->idxCap) {
                u8 *p = realloc(j->idx, need);
                if (!p) return 0;
                j->idx = p; j->idxCap = need;
            }
            anim.rdTicks += (u32)(svcGetSystemTick() - t0);
            j->transp = anim.transp; j->dispose = anim.dispose;
            j->delay = anim.delay >= (anim.ours ? 10 : 20) ? anim.delay : 100;   // 10ms
            j->end = anim.pos;
            anim.dispose = 0; anim.delay = 0; anim.transp = -1;      
            anim.frames++;
            return 1;
        }
        if (tag == 0x3B) {
            if (anim.frames <= 1) return -1;
            // Loop
            if (anim.pos < anim.fileEnd && !gRead(NULL, (u32)(anim.fileEnd - anim.pos))) return 0;
            anim.pos = anim.dataStart;
            anim.frames = 0;
            j->loop = true;
            continue;
        }
        return 0;
    }
}

// Unpack, any core
static void unpackFrame(DecJob *j, LzwEnt *tab)
{
    u64 t0 = svcGetSystemTick();
    workersMark(true);
    j->got = j->w ? lzwDecode(tab, j->data, j->dn, j->minSize, j->idx, j->w * j->h) : 0;
    workersMark(false);
    __atomic_fetch_add(&anim.lzwTicks, (u32)(svcGetSystemTick() - t0), __ATOMIC_RELAXED);
}

// Oldest frame waiting to be unpacked, with jobLock held
static DecJob *claimJob(void)
{
    for (u32 q = anim.jobRd; q != anim.jobWr; q++) {
        DecJob *j = &anim.job[q % anim.nJobs];
        if (j->state == J_READY) { j->state = J_BUSY; return j; }
    }
    return NULL;
}

static void setJob(DecJob *j, int state)
{
    LightLock_Lock(&anim.jobLock);
    __atomic_store_n(&j->state, state, __ATOMIC_RELEASE);   // checked without the lock
    CondVar_Broadcast(&anim.jobCv);
    LightLock_Unlock(&anim.jobLock);
}

static void helperFn(void *arg)
{
    LightLock_Lock(&anim.jobLock);
    while (!anim.stop) {
        // A core busy with new thumbnails would leave the frame half done
        DecJob *j = osGetTime() - anim.openT < 100 || thumbsBusy() ? NULL : claimJob();
        if (!j) { CondVar_Wait(&anim.jobCv, &anim.jobLock); continue; }
        LightLock_Unlock(&anim.jobLock);
        unpackFrame(j, arg);
        setJob(j, J_DONE);
        LightLock_Lock(&anim.jobLock);
        anim.helped++;
    }
    LightLock_Unlock(&anim.jobLock);
}

// Get one step ahead of drawing, false if there's nothing to do
static bool decodeAhead(bool unpack)
{
    static LzwEnt tab[4097];
    if (!anim.jobEnd && anim.jobWr - anim.jobRd < (u32)anim.nJobs) {
        DecJob *j = &anim.job[anim.jobWr % anim.nJobs];
        j->kind = parseFrame(j);
        anim.jobEnd = j->kind != 1;
        LightLock_Lock(&anim.jobLock);
        j->state = j->kind == 1 ? J_READY : J_DONE;
        anim.jobWr++;
        CondVar_Broadcast(&anim.jobCv);
        LightLock_Unlock(&anim.jobLock);
        return true;
    }
    if (!unpack) return false;
    LightLock_Lock(&anim.jobLock);
    DecJob *j = claimJob();
    LightLock_Unlock(&anim.jobLock);
    if (!j) return false;
    unpackFrame(j, tab);
    setJob(j, J_DONE);
    return true;
}

static bool nextDone(void)
{
    return anim.jobRd != anim.jobWr && __atomic_load_n(&anim.job[anim.jobRd % anim.nJobs].state, __ATOMIC_ACQUIRE) == J_DONE;
}

// Draw a frame on the canvas
static void drawJob(const DecJob *j)
{
    if (j->loop) {
        memset(anim.canvas, 0, (size_t)anim.w * anim.h * 2);
        markDirty((Rect){ 0, 0, anim.w, anim.h });
    } else applyDisposal();
    const int x = j->x, y = j->y, w = j->w, h = j->h, got = j->got;
    const u16 *pal = j->pal;
    int cw = x + w > anim.w ? anim.w - x : w, ch = y + h > anim.h ? anim.h - y : h;
    u64 t2 = svcGetSystemTick();
    Rect r = { x, y, x + cw, y + ch };
    if (j->dispose == 3 && cw > 0 && ch > 0) {
        if (!anim.saved) anim.saved = malloc((size_t)anim.w * anim.h * 2);
        if (anim.saved)
            for (int yy = 0; yy < ch; yy++)
                memcpy(anim.saved + (size_t)yy * cw, anim.canvas + (size_t)(y + yy) * anim.w + x, (size_t)cw * 2);
    }
    // Shrink rows on writebacks
    AnimSlot *fs = anim.fuse;
    bool fuse = fs && anim.shrink == 2 && !j->interlaced && cw > 0 && ch > 0 && fs->dirty.x1 <= fs->dirty.x0;
    // skip unchanged pixels
    int tr = j->transp, row = 0, pass = 0, step = j->interlaced ? 8 : 1, yy = 0;
    for (; row < h; row++) {
        if (yy < ch && row * w < got) {
            const u8 *src = j->idx + (size_t)row * w;
            u16 *dst = anim.canvas + (size_t)(y + yy) * anim.w + x;
            int lim = got - row * w < cw ? got - row * w : cw;
            for (int i = 0; i < lim; i++) {
                int c = src[i];
                if (c != tr) dst[i] = pal[c];
            }
        }
        if (fuse && yy < ch && (((y + yy) & 1) || yy == ch - 1)) shrinkPair(fs, (y + yy) >> 1, x, x + cw);
        yy += step;
        while (j->interlaced && yy >= h && pass < 3) {
            pass++;
            yy = pass == 1 ? 4 : pass == 2 ? 2 : 1;
            step = pass == 1 ? 8 : pass == 2 ? 4 : 2;
        }
    }
    anim.drawTicks += (u32)(svcGetSystemTick() - t2);
    markDirty(r);
    if (fuse) fs->dirty.x1 = 0;
    anim.fr = r;
    anim.frDispose = j->dispose;
    anim.frameDelay = j->delay;
    anim.drawnPos = j->end;
}

// Decode the next frame, once = stop when the GIF starts over
static int animDecode(bool once)
{
    DecJob *j;
    for (;;) {
        if (anim.stop) return 0;
        j = &anim.job[anim.jobRd % anim.nJobs];
        // Already have all of them
        anim.looped = once && anim.jobRd != anim.jobWr && j->loop;
        if (anim.looped) return 1;
        if (nextDone()) break;
        if (decodeAhead(true)) continue;
        // With a helper
        LightLock_Lock(&anim.jobLock);
        while (!anim.stop && j->state == J_BUSY) CondVar_Wait(&anim.jobCv, &anim.jobLock);
        LightLock_Unlock(&anim.jobLock);
    }
    if (j->kind != 1) return j->kind;
    workersMark(true);
    drawJob(j);
    workersMark(false);
    LightLock_Lock(&anim.jobLock);
    j->state = J_FREE;
    anim.jobRd++;
    LightLock_Unlock(&anim.jobLock);
    return 1;
}

//2x2 avg of canvas rows 2*oy and 2*oy_1. for colums x0...x1-1 into oy
static void shrinkPair(AnimSlot *sl, int oy, int x0, int x1)
{
    if (oy >= anim.oh) return;
    int ew = anim.ow * 2;
    /// 3 channels, green at top 1/2
    #define SPREAD(p) (((u32)(p) | ((u32)(p) << 16)) & 0x07E0F81Fu)
    for (int e = 0; e < (anim.stereo ? 2 : 1); e++) {
        int ex = e ? anim.w / 2 : 0;
        int sx0 = (x0 > ex ? x0 : ex) - ex, sx1 = (x1 < ex + ew ? x1 : ex + ew) - ex;
        if (sx1 <= sx0) continue;
        int ox0 = sx0 / 2, ox1 = (sx1 + 1) / 2;
        if (ox1 > anim.ow) ox1 = anim.ow;
        const u16 *a = anim.canvas + (size_t)(oy * 2) * anim.w + ex, *b = a + anim.w;
        u16 *o = sl->pic[e] + (size_t)oy * anim.stride;
        for (int x = ox0; x < ox1; x++) {
            u32 s = SPREAD(a[2 * x]) + SPREAD(a[2 * x + 1]) + SPREAD(b[2 * x]) + SPREAD(b[2 * x + 1]);
            s = ((s + 0x00401002u) >> 2) & 0x07E0F81Fu;
            o[x] = (u16)(s | (s >> 16));
        }
    }
    #undef SPREAD
}

// Set canvas to slot size
static void copyToSlot(AnimSlot *sl)
{
    Rect d = sl->dirty;
    sl->dirty.x1 = 0;
    if (d.x1 <= d.x0) return;
    int f = anim.shrink, ew = anim.ow * f;
    for (int e = 0; e < (anim.stereo ? 2 : 1); e++) {
        int ex = e ? anim.w / 2 : 0;
        int sx0 = (d.x0 > ex ? d.x0 : ex) - ex, sx1 = (d.x1 < ex + ew ? d.x1 : ex + ew) - ex;
        if (sx1 <= sx0) continue;
        int ox0 = sx0 / f, ox1 = (sx1 + f - 1) / f, oy0 = d.y0 / f, oy1 = (d.y1 + f - 1) / f;
        if (ox1 > anim.ow) ox1 = anim.ow;
        if (oy1 > anim.oh) oy1 = anim.oh;
        u16 *pic = sl->pic[e];
        if (f == 1) {
            for (int y = oy0; y < oy1; y++)
                memcpy(pic + (size_t)y * anim.stride + ox0, anim.canvas + (size_t)y * anim.w + ex + ox0, (size_t)(ox1 - ox0) * 2);
            continue;
        }
        if (f == 2) {   // 2x2 average
            for (int y = oy0; y < oy1; y++) shrinkPair(sl, y, ex + 2 * ox0, ex + 2 * ox1);
            continue;
        }
        u32 m = recip31((u32)(f * f));
        for (int y = oy0; y < oy1; y++)
            for (int x = ox0; x < ox1; x++) {
                u32 r = 0, g = 0, b = 0;
                for (int j = 0; j < f; j++) {
                    const u16 *src = anim.canvas + (size_t)(y * f + j) * anim.w + ex + x * f;
                    for (int i = 0; i < f; i++) { u16 p = src[i]; r += p >> 11; g += (p >> 5) & 63; b += p & 31; }
                }
                pic[(size_t)y * anim.stride + x] = (u16)((mulDiv(r, m) << 11) | (mulDiv(g, m) << 5) | mulDiv(b, m));
            }
    }
}

// Frame -> Texture by GPU
static void uploadPics(u16 *const pic[2], bool linear)
{
    for (int e = anim.stereo ? 1 : 0; e >= 0; e--) {
        if (linear) renderUploadPictureLinear(pic[e], anim.stride, anim.oh, e);
        else renderUploadPicture(pic[e], anim.stride, anim.oh, e);
    }
}

static size_t freeMemory(void) { return heapFreeBytes() + linearSpaceFree(); }

static CachedFrame *cachedAt(int seq) { return &anim.cache[anim.cacheDone ? seq % anim.cachedN : seq]; }

// n pixels <-> palette indices
static __attribute__((noinline)) u32 toIndex(const u16 *px, u8 *o, int n, const u8 *idx, const u16 *pal)
{
    u32 bad = 0;
    for (; n >= 4; n -= 4, px += 4, o += 4) {
        __builtin_prefetch(px + 48);
        u32 ab = *(const u32a *)px, cd = *(const u32a *)(px + 2);
        u32 a = idx[ab & 0xFFFF], b = idx[ab >> 16], c = idx[cd & 0xFFFF], d = idx[cd >> 16];
        *(u32a *)o = a | b << 8 | c << 16 | d << 24;
        bad |= ((u32)pal[a] | (u32)pal[b] << 16) ^ ab;
        bad |= ((u32)pal[c] | (u32)pal[d] << 16) ^ cd;
    }
    for (; n > 0; n--) { u8 c = idx[*px]; bad |= pal[c] ^ *px++; *o++ = c; }
    return bad;
}

static __attribute__((noinline)) void fromIndex(const u8 *in, u16 *o, int n, const u16 *pal)
{
    for (; n >= 4; n -= 4, in += 4, o += 4) {
        __builtin_prefetch(in + 64);
        u32 v = *(const u32a *)in;
        u32 a = pal[v & 255], b = pal[v >> 8 & 255], c = pal[v >> 16 & 255], d = pal[v >> 24];
        *(u32a *)o = a | b << 16;
        *(u32a *)(o + 2) = c | d << 16;
    }
    for (; n > 0; n--) *o++ = pal[*in++];
}

// Picture -> frame
static u16 *const *playPic(int seq, bool *linear)
{
    CachedFrame *cf = cachedAt(seq);
    *linear = cf->kind || cf->linear;
    if (!cf->kind) return cf->pic;
    for (int i = 0; i < PLAY_SLOTS; i++) if (anim.play[i].ready && anim.play[i].seq == seq) { __sync_synchronize(); return anim.play[i].pic; }
    return NULL;
}

// Next packed frame, only if it can be decompressed in time
static int unpackNext(int after)
{
    int s = anim.nextSeq, last = s + PLAY_AHEAD;
    if (!anim.cacheDone) { int end = anim.live ? anim.liveFrom : anim.cachedN; if (last > end) last = end; }
    u64 now = osGetTime(), d = anim.due;
    if (anim.started && now > d && now - d <= 100)
        while (s < last && now + anim.unpackMs > d + cachedAt(s)->delay) d += cachedAt(s++)->delay;
    if (s <= after) s = after + 1;
    while (s < last && !cachedAt(s)->kind) s++;
    return s < last ? s : -1;
}

static void unpackerFn(void *arg)
{
    int last = -1;
    while (!anim.stop && !(anim.live && anim.nextSeq >= anim.liveFrom)) {
        PlaySlot *ps = NULL;
        for (int i = 0; i < PLAY_SLOTS && !ps; i++) if (!anim.play[i].ready || anim.play[i].seq < anim.nextSeq) ps = &anim.play[i];
        int s = ps ? unpackNext(last) : -1;
        if (s < 0) { svcSleepThread(2000000LL); continue; }
        ps->ready = false;
        __sync_synchronize();
        const CachedFrame *cf = cachedAt(s);
        u64 t0 = svcGetSystemTick();
        // C1 will always be busy until frames are fully decoded
        workersAllow(anim.cacheDone ? 0xFFFFFFFFu : 0xCu);
        for (int e = 0; e < (anim.stereo ? 2 : 1); e++) {
            const u8 *in = (const u8 *)cf->pic[e];
            if (cf->kind == F_PACKED) { rcDecodeSplit(in, in, rcStrips(anim.oh), anim.stride, anim.oh, ps->pic[e]); continue; }
            for (int y = 0; y < anim.oh; y++) fromIndex(in + (size_t)y * anim.ow, ps->pic[e] + (size_t)y * anim.stride, anim.ow, anim.gpal);
        }
        u32 ms = (u32)((svcGetSystemTick() - t0) / CPU_TICKS_PER_MSEC) + 1;
        anim.unpackMs = anim.unpackMs ? (anim.unpackMs * 3 + ms + 3) / 4 : ms;
        ps->seq = last = s;
        __sync_synchronize();
        ps->ready = true;
    }
}

// Setup for decompressing
static bool packStart(void)
{
    if (anim.noPack || anim.unpacker) return !anim.noPack;
    size_t bytes = (size_t)anim.stride * anim.oh * 2, tmp = rcBound(anim.stride, anim.oh);
    anim.noPack = true;
    for (int i = 0; i < PLAY_SLOTS; i++)
        for (int e = 0; e < (anim.stereo ? 2 : 1); e++) {
            if (!(anim.play[i].pic[e] = linearAlloc(bytes))) return false;
            anim.cacheUsed += bytes;
        }
    if (!(anim.packTmp = malloc(tmp))) return false;
    anim.cacheUsed += tmp;
    // Only uncompressed frames have pallette colors
    anim.noIndex = anim.shrink != 1 || !anim.hasGpal || !(anim.colIdx = calloc(1, 65536));
    if (!anim.noIndex) for (int i = 0; i < 256; i++) anim.colIdx[anim.gpal[i]] = (u8)i;
    if (!(anim.unpacker = threadCreate(unpackerFn, NULL, 8 * 1024, anim.playPrio, 0, false))) return false;
    anim.noPack = false;
    return true;
}

// Saves about half the memory
static bool packFrame(CachedFrame *cf, const AnimSlot *sl)
{
    const size_t raw = (size_t)anim.stride * anim.oh * 2, all = (size_t)anim.ow * anim.oh;
    size_t used = 0;
    for (int e = 0; e < (anim.stereo ? 2 : 1); e++) {
        size_t n = all;
        if (anim.noIndex) {
            workersAllow(0xCu);
            n = rcEncode(sl->pic[e], anim.stride, anim.oh, anim.packTmp) + 4;
            if (n > raw / 8 * 7) goto fail;
        }
        // Use linear for GPU data
        cf->linear = e ? cf->linear : heapFreeBytes() < 2 * raw + 4u * 1024 * 1024;
        if (anim.cacheUsed + used + n > anim.cacheBudget || !(cf->pic[e] = cf->linear ? linearAlloc(n) : malloc(n))) goto fail;
        used += n;
        if (anim.noIndex) { rcCopyOut(anim.packTmp, anim.stride, anim.oh, 0, rcStrips(anim.oh), (u8 *)cf->pic[e]); continue; }
        u32 bad = 0;
        for (int y = 0; y < anim.oh; y++) bad |= toIndex(sl->pic[e] + (size_t)y * anim.stride, (u8 *)cf->pic[e] + (size_t)y * anim.ow, anim.ow, anim.colIdx, anim.gpal);
        // Used if frame has color data of its own
        if (bad) { anim.noIndex = true; goto fail; }
    }
    cf->kind = anim.noIndex ? F_PACKED : F_INDEX;
    anim.cacheUsed += used;
    anim.packedBytes += used;
    anim.packedN++;
    return true;
fail:
    for (int e = 0; e < 2; e++) { if (cf->pic[e]) freePic(cf->pic[e], cf->linear); cf->pic[e] = NULL; }
    return false;
}

// Pack as few frames as possible and spread them out to reduce the latency penalty 
static bool wantPacked(size_t raw)
{
    if (anim.cachedN < 1 || anim.drawnPos <= anim.dataStart) return false;
    float left = 1.1f * (float)(anim.fileEnd - anim.drawnPos) / (float)(anim.drawnPos - anim.dataStart) * (float)(anim.cachedN + 1) + 1.0f;
    float room = anim.cacheBudget > anim.cacheUsed ? (float)(anim.cacheBudget - anim.cacheUsed) / left : 0.0f;
    if (room >= (float)raw) return false;
    float packed = anim.packedN ? (float)anim.packedBytes / (float)anim.packedN : raw * 0.55f;
    anim.packAcc += room <= packed ? 1.0f : ((float)raw - room) / ((float)raw - packed);
    if (anim.packAcc < 1.0f) return false;
    anim.packAcc -= 1.0f;
    return true;
}

// Keep frame0 unless memory is full
static bool cacheAdd(int delay)
{
    int i = anim.cachedN;
    if (i >= 4096 || !anim.cache) return false;
    size_t bytes = (size_t)anim.stride * anim.oh * 2;
    int eyes = anim.stereo ? 2 : 1;
    CachedFrame *cf = &anim.cache[i];
    memset(cf, 0, sizeof *cf);
    // Frame0 is always shown
    bool pack = i && (wantPacked(bytes * eyes) || anim.cacheUsed + bytes * eyes > anim.cacheBudget);
    if (pack && packStart() && (packFrame(cf, &anim.slot[0]) || (anim.noIndex && packFrame(cf, &anim.slot[0])))) goto added;
    if (anim.cacheUsed + bytes * eyes > anim.cacheBudget) return false;
    // Run into linear, then heap until full
    cf->linear = linearSpaceFree() > bytes * eyes + 4u * 1024 * 1024;
    for (int e = 0; e < eyes; e++) {
        cf->pic[e] = cf->linear ? linearAlloc(bytes) : malloc(bytes);
        if (!cf->pic[e]) { for (int k = 0; k < e; k++) freePic(cf->pic[k], cf->linear); return false; }
        memcpy(cf->pic[e], anim.slot[0].pic[e], bytes);
    }
    anim.cacheUsed += bytes * eyes;
added:
    cf->delay = (u16)delay;
    anim.cacheDelaySum += (u32)delay;
    __sync_synchronize();   
    anim.cachedN = i + 1;
    return true;
}

static void cacheFull(void)
{
    anim.loadMs = (u32)(osGetTime() - anim.openT);
    __sync_synchronize();
    anim.cacheDone = true;
}

static void animThreadFn(void *arg)
{
    int k = 0, seq = 1;      
    u64 at = 0, lastShown = 0;
    while (!anim.stop) {
        bool caching = !anim.live;
        AnimSlot *sl = &anim.slot[k];
        // Cache both frames
        if (!caching && sl->ready) { if (!decodeAhead(!nextDone())) svcSleepThread(2000000LL); continue; }   
        u64 t0 = svcGetSystemTick();
        anim.fuse = caching ? &anim.slot[0] : NULL;
        int r = animDecode(caching);
        // One frame
        if (r < 0 && caching) { cacheFull(); break; }  
        if (r <= 0) break;
        // Stop once gif is done.
        if (caching && anim.looped) { cacheFull(); break; }       
        int dl = anim.frameDelay;
        anim.decCount++;
        anim.delaySum += (u32)dl;
        if (caching) {
            u64 tc = svcGetSystemTick();
            workersMark(true);
            copyToSlot(&anim.slot[0]);
            workersMark(false);
            anim.drawTicks += (u32)(svcGetSystemTick() - tc);
            if (cacheAdd(dl)) {
                anim.p1Ticks += (u32)(svcGetSystemTick() - t0);
                seq++;
                continue;
            }
            // When we run out of memory, then decode in real time as a fallback
            // Hi, Ray
            // You won't ever see this
            // But, thanks for being here
            u32 ahead = 0;
            for (int i = anim.nextSeq; i < anim.cachedN; i++) ahead += anim.cache[i].delay;
            anim.liveFrom = seq;
            anim.forceStart = true;
            __sync_synchronize();
            anim.live = true;
            at = (anim.started ? anim.due : osGetTime()) + ahead;
            lastShown = osGetTime();
            // slot 0 assigned this frame, give slot1 the next
            sl = &anim.slot[0]; k = 0;
        } else {
            u64 now = osGetTime();
            if (at == 0) at = anim.openT + (u64)anim.firstDelay;   
            // After frame0, drop frames that take too long, and force whatever after 200ms
            if (now >= at + (u64)dl + LATE_MS && now - lastShown < 200) { at += (u64)dl; seq++; continue; }
            if (now > at + 1000) at = now;
            lastShown = now;
            u64 tc = svcGetSystemTick();
            workersMark(true);
            copyToSlot(sl);
            workersMark(false);
            anim.drawTicks += (u32)(svcGetSystemTick() - tc);
            // hey there little jackie
        }
        sl->at = at;
        sl->seq = seq++;
        at += (u64)dl;
        __sync_synchronize();    
        sl->ready = true;
        k ^= 1;
    }
}

// Main barely uses C0 here on N3DS, so it gets one below it. C1 on both
static void helpersStart(bool n3ds, s32 prio)
{
    int n = 0;
    for (int core = n3ds ? 0 : 1; core < 2; core++) {
        if (!(anim.lzwTab[n] = malloc(4097 * sizeof(LzwEnt)))) break;
        anim.helper[n] = threadCreate(helperFn, anim.lzwTab[n], 8 * 1024, prio, core, false);
        if (anim.helper[n]) n++;
        else { free(anim.lzwTab[n]); anim.lzwTab[n] = NULL; }
    }
    // One frame each, one waiting and one to read into
    size_t bytes = (size_t)anim.w * anim.h + 4;
    LightLock_Lock(&anim.jobLock);
    while (n && anim.nJobs < n + 3 && heapFreeBytes() > GIF_KEEP_FREE + bytes) {
        if (!(anim.job[anim.nJobs].idx = malloc(bytes))) break;
        anim.job[anim.nJobs++].idxCap = bytes;
    }
    LightLock_Unlock(&anim.jobLock);
}

// Open gif and show 1st frame
static bool animOpen(const char *path, bool stereo, bool ours, bool play)
{
    animClose();
    anim.ours = ours;
    snprintf(anim.err, sizeof anim.err, "not a GIF");
    anim.f = fopen(path, "rb");
    if (!anim.f) { snprintf(anim.err, sizeof anim.err, "can't open file"); return false; }
    setvbuf(anim.f, NULL, _IONBF, 0);  
    fseek(anim.f, 0, SEEK_END);
    anim.fileEnd = ftell(anim.f);
    fseek(anim.f, 0, SEEK_SET);
    u8 hd[13];
    if (fread(hd, 1, 13, anim.f) != 13 || memcmp(hd, "GIF8", 4)) return false;
    anim.w = hd[6] | (hd[7] << 8);
    anim.h = hd[8] | (hd[9] << 8);
    if (anim.w <= 0 || anim.h <= 0) return false;
    anim.hasGpal = hd[10] & 0x80;
    if (anim.hasGpal) {
        int n = 2 << (hd[10] & 7);
        u8 c[768];
        if (fread(c, 3, (size_t)n, anim.f) != (size_t)n) return false;
        for (int i = 0; i < n; i++) anim.gpal[i] = to565(c + i * 3);
    }
    anim.dataStart = anim.pos = ftell(anim.f);
    anim.transp = -1;

    // Set shown size to screen H res
    anim.stereo = stereo && anim.w >= 2;
    int ew = anim.stereo ? anim.w / 2 : anim.w, f = 1;
    while (anim.h / (f + 1) >= TOP_H) f++;
    while ((ew / f) > TEX_W || (anim.h / f) > TEX_H) f++;
    anim.shrink = f; anim.ow = ew / f; anim.oh = anim.h / f;
    snprintf(anim.err, sizeof anim.err, "out of memory");
    anim.ring = malloc(GIF_RING);
    anim.canvas = calloc((size_t)anim.w * anim.h, 2);
    if (!anim.ring || !anim.canvas) return false;
    anim.stride = (anim.ow + 7) & ~7;
    size_t bytes = (size_t)anim.stride * anim.oh * 2;
    int eyes = anim.stereo ? 2 : 1;
    // Linear memory -> heap
    anim.linear = true;
    for (int s = 0; s < 2 && anim.linear; s++)
        for (int e = 0; e < eyes; e++)
            if (!(anim.slot[s].pic[e] = linearAlloc(bytes))) { anim.linear = false; break; }
    if (!anim.linear) {
        for (int s = 0; s < 2; s++)
            for (int e = 0; e < 2; e++) { linearFree(anim.slot[s].pic[e]); anim.slot[s].pic[e] = NULL; }
        for (int s = 0; s < 2; s++)
            for (int e = 0; e < eyes; e++)
                if (!(anim.slot[s].pic[e] = malloc(bytes))) return false;
    }
    markDirty((Rect){ 0, 0, anim.w, anim.h });

    // Thread priority. Dec on C2 N3DS
    s32 pr1 = prioBelow(1), pr2 = prioBelow(2);
    anim.reader = threadOn(readerFn, NULL, 8 * 1024, pr1, 1, false);

    // First frame 
    snprintf(anim.err, sizeof anim.err, "corrupt GIF");
    LightLock_Init(&anim.jobLock);
    CondVar_Init(&anim.jobCv);
    anim.nJobs = 1;
    if (animDecode(false) != 1) return false;
    copyToSlot(&anim.slot[0]);
    uploadPics(anim.slot[0].pic, anim.linear);
    anim.openT = anim.statT0 = osGetTime();
    anim.firstDelay = anim.frameDelay;
    anim.nextSeq = 1;
    anim.playPrio = pr1;
    if (!play) { anim.stop = true; return true; }  
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    helpersStart(n3ds, pr2);
    anim.cache = calloc(4096, sizeof(CachedFrame));
    size_t fm = freeMemory();
    anim.cacheBudget = fm > GIF_KEEP_FREE ? fm - GIF_KEEP_FREE : 0;
    if (!cacheAdd(anim.frameDelay)) { anim.live = true; anim.liveFrom = 1; anim.forceStart = true; }

    if (n3ds) anim.thread = threadCreate(animThreadFn, NULL, 32 * 1024, pr1, 2, false);
    if (!anim.thread) anim.thread = threadCreate(animThreadFn, NULL, 32 * 1024, pr2, -2, false);
    anim.playing = anim.thread != NULL;
    return true;
}

// Check if buffer is sufficient to play without running into dec.
static bool bufferedEnough(u64 now)
{
    if (anim.cacheDone || anim.live || anim.forceStart) return true;
    int n = anim.cachedN;
    u32 el = (u32)(now - anim.openT);
    if (n < 4 || anim.drawnPos <= anim.dataStart) { anim.bufPct = (int)(el * 100 / GIF_BUFFER_MAX); return el >= GIF_BUFFER_MAX; }   // too few frames
    float bytesPer = (float)(anim.drawnPos - anim.dataStart) / (float)n;
    float rest = (float)(anim.fileEnd - anim.drawnPos) / bytesPer;                       // frames remaining
    float decMs = (float)anim.p1Ticks / (float)(n - 1) / (float)CPU_TICKS_PER_MSEC;  // frame 0 not timed
    float playMs = (float)anim.cacheDelaySum * (1.0f + rest / (float)n);            
    float waitMs = rest * decMs * 1.25f - playMs;                                    // 25% to spare
    int pct = waitMs <= 0.0f ? 100 : (int)(100.0f * el / (el + waitMs));
    int capPct = (int)(el * 100 / GIF_BUFFER_MAX);
    anim.bufPct = pct > capPct ? pct : capPct;
    return waitMs <= 0.0f || el >= GIF_BUFFER_MAX;
}


bool galleryTick(void)
{
    if (!anim.playing) return false;
    u64 now = osGetTime();
    bool changed = false;
    if (!anim.started) {
        int was = anim.bufPct;
        if (!bufferedEnough(now)) return anim.bufPct / 5 != was / 5;
        anim.started = true;
        u64 first = anim.openT + (u64)anim.firstDelay;   
        anim.due = first > now ? first : now;
        anim.statT0 = now;
        anim.shownN = anim.shownDelay = anim.skipN = 0;
        changed = true;
    }
    int n = anim.cachedN;
    bool fromCache = anim.cacheDone || anim.nextSeq < (anim.live ? anim.liveFrom : n);
    if (fromCache && n > 0) {
        if (now >= anim.due) {
            __sync_synchronize();
            // Set if frametime passed skip, and if its still packed
            const int end = anim.live ? anim.liveFrom : n;
            const bool late = now - anim.due > 100;
            u16 *const *pic = NULL;
            bool linear = false;
            int show = 0;
            u64 at = anim.due, d = at;
            for (int s = anim.nextSeq; s < anim.nextSeq + PLAY_AHEAD; s++) {
                bool lin;
                u16 *const *p = playPic(s, &lin);
                if (p) { pic = p; linear = lin; show = s; at = d; }
                u16 dl = cachedAt(s)->delay;
                if ((!anim.cacheDone && s + 1 >= end) || (late ? p != NULL : now < d + dl + (p ? LATE_MS : 0))) break;
                d += dl;
            }
            if (pic) {
                u16 dl = cachedAt(show)->delay;
                u64 t0 = svcGetSystemTick();
                uploadPics(pic, linear);
                anim.upTicks += (u32)(svcGetSystemTick() - t0);
                anim.skipN += (u32)(show - anim.nextSeq);
                anim.shownDelay += (u32)(at - anim.due) + dl;
                anim.due = (late ? now : at) + dl;
                __sync_synchronize();
                anim.nextSeq = show + 1;
                anim.shownN++;
            }
        }
    } else if (anim.live) {
        AnimSlot *sl = &anim.slot[anim.show];
        if (sl->ready && now >= sl->at) {
            __sync_synchronize();
            u64 t0 = svcGetSystemTick();
            uploadPics(sl->pic, anim.linear);
            anim.upTicks += (u32)(svcGetSystemTick() - t0);
            anim.nextSeq = sl->seq + 1;
            anim.due = now;
            anim.shownN++;
            sl->ready = false;
            anim.show ^= 1;
        }
    }

    if (now - anim.statT0 < 1000) return changed;
    u32 el = (u32)(now - anim.statT0), dc = anim.decCount, ds = anim.delaySum, sn = anim.shownN;
    anim.statFps = (int)((sn * 1000 + el / 2) / el);
    if (anim.cacheDone) anim.statTarget = anim.shownDelay ? (int)(((sn + anim.skipN) * 1000 + anim.shownDelay / 2) / anim.shownDelay) : 0;
    else anim.statTarget = ds ? (int)((dc * 1000 + ds / 2) / ds) : 0;
    anim.statRd = dc ? (int)(anim.rdTicks / dc / CPU_TICKS_PER_MSEC + 0.5) : 0;
    anim.statLzw = dc ? (int)(anim.lzwTicks / dc / CPU_TICKS_PER_MSEC + 0.5) : 0;
    anim.statDraw = dc ? (int)(anim.drawTicks / dc / CPU_TICKS_PER_MSEC + 0.5) : 0;
    anim.statUp = sn ? (int)(anim.upTicks / sn / CPU_TICKS_PER_MSEC + 0.5) : 0;
    anim.rdTicks = anim.lzwTicks = anim.drawTicks = anim.upTicks = 0;
    anim.decCount = 0; anim.shownN = 0; anim.delaySum = 0; anim.shownDelay = 0; anim.skipN = 0;
    anim.statT0 = now;
    return true;
}

static void picCacheFree(void);
void galleryClose(void) { thumbsIdle(); animClose(); picCacheFree(); renderGalleryDone(); }

// Free slots
static void freeNames(void)
{
    for (int i = 0; i < galCount; i++) free(galFiles[i]);
    free(galFiles);
    galFiles = NULL;
    galCount = galCap = 0;
}

// Add names if needed by list
static bool addName(const char *n)
{
    if (galCount >= MAX_PHOTOS) return false;
    if (galCount == galCap) {
        int cap = galCap ? galCap * 2 : 256;
        char **p = realloc(galFiles, (size_t)cap * sizeof(char *));
        if (!p) return false;
        galFiles = p;
        galCap = cap;
    }
    char *d = strdup(n);
    if (!d) return false;
    galFiles[galCount++] = d;
    return true;
}

void galleryFree(void)
{
    animClose();
    freeNames();
}

#define RAM_PREFIX "ram:"
static bool isRam(const char *n) { return !strncmp(n, RAM_PREFIX, 4); }

#define REC_PREFIX "rec:"
static bool isRec(const char *n) { return !strncmp(n, REC_PREFIX, 4); }



static void galleryScan(void)
{
    freeNames();
    thumbsDropRam();
    DIR *d = galTab == 0 ?  opendir(PHOTO_DIR) : NULL;
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL)
            if (isImageName(e->d_name) && !addName(e->d_name)) break;
        closedir(d);
        if (galCount > 1) qsort(galFiles, galCount, sizeof(char *), cmpName);
    }
    for (int i = 0; galTab == 1 && i < ramStoreCount(); i++) {
        char n[40];
        snprintf(n, sizeof n, RAM_PREFIX "%s", ramStoreGet(i)->name);
        if (!addName(n)) break;
    }
    // Dont show currently working frames
    for (int i = 0; galTab == 1 && !recLive() && i < recCount(); i++) {
        char n[16];
        snprintf(n, sizeof n, REC_PREFIX "%04d", i);
        if (!addName(n)) break;
    }

}

// Converts picture data to textures
// rgb = scrW width, uploads W x H region at column X0
// Shrunk to fit as 565, return NULL if we're out of memory
static u16 *shrinkPicture(const u8 *rgb, int scrW, int x0, int w, int h, int *outW, int *outH, int *outF)
{
    int f = 1;
    while ((w / f) > TEX_W || (h / f) > TEX_H) f++;
    int ow = w / f, oh = h / f;
    u16 *pic = malloc((size_t)ow * oh * 2);
    if (!pic) return NULL;

    u32 m = recip31((u32)(f * f));
    for (int y = 0; y < oh; y++)
        for (int x = 0; x < ow; x++) {
            u32 r = 0, g = 0, b = 0;
            for (int j = 0; j < f; j++) {
                const u8 *src = rgb + ((size_t)(y * f + j) * scrW + x0 + x * f) * 3;
                for (int i = 0; i < f; i++) { r += src[0]; g += src[1]; b += src[2]; src += 3; }
            }
            r = mulDiv(r, m);
            g = mulDiv(g, m);
            b = mulDiv(b, m);
            pic[y * ow + x] = (u16)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        }
    *outW = ow; *outH = oh; *outF = f;
    return pic;
}

// Right eye first
static void showPicture(u16 *const pic[2], int ow, int oh, int f)
{
    if (pic[1]) renderUploadPicture(pic[1], ow, oh, 1);
    renderUploadPicture(pic[0], ow, oh, 0);
    vImgW = ow; 
    vImgH = oh; 
    galShrink = f;
}

static void uploadPicture(const u8 *rgb, int scrW, int x0, int w, int h, int eye)
{
    int ow, oh, f;
    u16 *pic = shrinkPicture(rgb, scrW, x0, w, h, &ow, &oh, &f);
    if (!pic) { snprintf(galErr, sizeof galErr, "Out of memory"); return; }
    renderUploadPicture(pic, ow, oh, eye);  
    free(pic);
    vImgW = ow; 
    vImgH = oh; 
    galShrink = f;
}

// Cache the most recently loaded images in the gallery to avoid having to decode them again
// Freed when closed, and not used when saving/GIFs are loaded
#define PIC_CACHE_MAX   64
#define PIC_KEEP_FREE   (8u * 1024 * 1024)   
typedef struct { char *name; u16 *pic[2]; int ow, oh, f, origW, origH; long bytes; u32 used; } CachedPic;
static CachedPic picCache[PIC_CACHE_MAX];
static int picCacheN;
static u32 picClock;

static bool picCacheAllowed(void) { return recCount() == 0 && !recActive() && !gifBusy() && !photoBusy(); }

static void picDrop(int i)
{
    free(picCache[i].name); free(picCache[i].pic[0]); free(picCache[i].pic[1]);
    picCache[i] = picCache[--picCacheN];
}

static void picCacheFree(void) { while (picCacheN) picDrop(picCacheN - 1); }

static bool picDropOldest(void)
{
    if (!picCacheN) return false;
    int o = 0;
    for (int i = 1; i < picCacheN; i++) if (picCache[i].used < picCache[o].used) o = i;
    picDrop(o);
    return true;
}

static CachedPic *picFind(const char *name)
{
    for (int i = 0; i < picCacheN; i++)
        if (!strcmp(picCache[i].name, name)) { picCache[i].used = ++picClock; return &picCache[i]; }
    return NULL;
}

// Keep shown pictures, or free the oldest one if we're out of room
static void picKeep(const char *name, u16 *pic[2], int ow, int oh, int f, int origW, int origH, long bytes)
{
    char *n = picCacheAllowed() ? strdup(name) : NULL;
    while (n && heapFreeBytes() < PIC_KEEP_FREE && picDropOldest()) {}
    if (!n || heapFreeBytes() < PIC_KEEP_FREE || (picCacheN == PIC_CACHE_MAX && !picDropOldest())) {
        free(n); free(pic[0]); free(pic[1]);
        return;
    }
    picCache[picCacheN++] = (CachedPic){ n, { pic[0], pic[1] }, ow, oh, f, origW, origH, bytes, ++picClock };
}

void galleryInfoText(char *out, size_t n)
{
    size_t len = 0;
    out[0] = '\0';
    #define ADD(...) do { if (len < n) len += snprintf(out + len, n - len, __VA_ARGS__); } while (0)
    if (galCount == 0) {
        if (galTab == 0) ADD("No photos in %s yet.\n", PHOTO_DIR);
        else ADD("Nothing in RAM.\nSave to: RAM/GIF saves here.\n");
    } else {
        ADD("%s %d / %d\n", galTab ? "RAM" : "Photo", galIdx + 1, galCount);
        if (isRec(galFiles[galIdx]))      ADD("Recorded frame %d / %d  (in RAM)\n", atoi(galFiles[galIdx] + 4) + 1, recCount());
        else if (isRam(galFiles[galIdx])) ADD("%.30s  (in RAM)\n", galFiles[galIdx] + 4);
        else ADD("%.38s\n", galFiles[galIdx]);
        if (galErr[0]) {
            ADD("%s\n", galErr);
        } else {
            if (galStereo) ADD("%d x %d x2 (3D)   %ld KB\n", galOrigW / 2, galOrigH, (galBytes + 1023) / 1024);
            else ADD("%d x %d   %ld KB\n", galOrigW, galOrigH, (galBytes + 1023) / 1024);
            if (galGif) {
                if (!anim.playing) ADD("GIF (paused while a GIF saves)\n");
                else if (!anim.started) ADD("GIF buffering %d%%  (%d frames)\n", anim.bufPct > 99 ? 99 : anim.bufPct, anim.cachedN);
                else if (anim.cacheDone) ADD("GIF %d/%dfps  %d frames in %.1f s, %d packed\n", anim.statFps, anim.statTarget, anim.cachedN, anim.loadMs / 1000.0, anim.packedN);
                else if (anim.statFps) ADD("GIF %d/%dfps rd %d lzw %d drw %d up %d ms\n", anim.statFps, anim.statTarget,
                                           anim.statRd, anim.statLzw, anim.statDraw, anim.statUp);
                else ADD("GIF\n");
            }
            if (isRec(galFiles[galIdx])) ADD("Y: save all %d frames to SD\nA: save as GIF\n", recCount());

        }
    }
    #undef ADD
}


// Path + file size
static long photoPath(char *path, size_t n, const char *name)
{
    snprintf(path, n, PHOTO_DIR "/%s", name);
    struct stat st;
    return stat(path, &st) == 0 ? (long)st.st_size : 0;
}

// Recorded frame, L/R view
static void loadRec(int i, const u16 *L, const u16 *R)
{
    const RecSetup *su = recSetup();
    bool hfr = su->mode == MODE_HFR;
    // Get 2 frames to warp HFR
    if (hfr && recCam(i)) { R = L; L = NULL; }
    // Every time we lie awake
    const bool squashed = isSquashed(su->w, su->h);
    if (squashed && R && su->mode == MODE_3D) {
        // Both eyes at their real height
        for (int e = 1; e >= 0; e--) {
            int pw, ph;
            const char *suffix;
            u8 *pic = photoCompose(0, MODE_SINGLE, false, e ? R : L, NULL, su->w, su->h, &su->xf, 0, su->w, &pw, &ph, &suffix);
            if (!pic) { snprintf(galErr, sizeof galErr, "Out of memory"); return; }
            galOrigW = pw * 2; galOrigH = ph;
            uploadPicture(pic, pw, 0, pw, ph, e);
            free(pic);
        }
        galBytes = (long)su->w * su->h * 4;
        galStereo = true;
        return;
    }
    if (hfr || squashed || (R && su->mode != MODE_3D)) {
        int pw, ph;
        const char *suffix;
        int mode = hfr ? MODE_HFR : !R ? MODE_SINGLE : su->mode == MODE_DUAL ? MODE_DUAL : MODE_FB;
        // Replicate lined up frames
        u8 *pic = hfr ? hfrComposeRec(i, &pw, &ph) : photoCompose(0, mode, true, L, R, su->w, su->h, &su->xf, su->outX0, su->outW, &pw, &ph, &suffix);
        if (pic) {
            galOrigW = pw; galOrigH = ph;
            galBytes = (long)su->w * su->h * (hfr || !R ? 2 : 4);
            uploadPicture(pic, pw, 0, pw, ph, 0);
            free(pic);
            return;
        }
        // If we run out of memory, then only show one camera
    }
    // Unwarped frame
    if (hfr) { if (!L) L = R; R = NULL; }

    if (su->w > TEX_W || su->h > TEX_H) { snprintf(galErr, sizeof galErr, "Frame too big to show"); return; }

    galOrigW = su->w; galOrigH = su->h;
    galBytes = (long)su->w * su->h * 2 * (R ? 2 : 1);
    galShrink = 1;
    galStereo = su->mode == MODE_3D && R;
    if (galStereo) { renderUploadPicture(R, su->w, su->h, 1); galOrigW = su->w * 2; }
    renderUploadPicture(L, su->w, su->h, 0);
    vImgW = su->w; vImgH = su->h;
    return;
}

static void galleryLoad(int idx)
{
    animClose();
    galErr[0] = '\0';
    vImgW = vImgH = 0;
    galStereo = false;
    galGif = false;
    // Once a memory save arrived, free the memory they used
    if (!picCacheAllowed()) picCacheFree();
    if (galCount == 0) return;
    int w, h, comp;
    u8 *rgb;
    if (isRec(galFiles[idx])) {
        // Unpack RGB565 
        RecView v;
        int i = atoi(galFiles[idx] + 4);
        if (!recView(i, &v)) { snprintf(galErr, sizeof galErr, "No longer in RAM"); return; }
        loadRec(i, v.px, recSetup()->both ? v.px + (size_t)recSetup()->w * recSetup()->h : NULL);
        recViewEnd(&v);
        return;
    }
    if (isGifName(galFiles[idx])) {
        picCacheFree();
        char path[96];
        galBytes = photoPath(path, sizeof path, galFiles[idx]);
        bool stereo = isStereoName(galFiles[idx]);
        // Saving a GIF needs the free RAM, so only show the first frame meanwhile
        // Ours mean it when they say 10ms, others are played like everywhere else
        bool ours = strncmp(galFiles[idx], "POL_", 4) == 0;
        if (!animOpen(path, stereo, ours, !gifBusy())) {
            snprintf(galErr, sizeof galErr, "Can't open: %.26s", anim.err);
            animClose();
            return;
        }
        galGif = true;
        galOrigW = anim.w; galOrigH = anim.h;
        galStereo = anim.stereo;
        galShrink = anim.shrink;
        vImgW = anim.ow; vImgH = anim.oh;
        return;
    }
    // Get shown data from memory
    CachedPic *cp = picCacheAllowed() ? picFind(galFiles[idx]) : NULL;
    if (cp) {
        galOrigW = cp->origW; galOrigH = cp->origH;
        galBytes = cp->bytes;
        galStereo = cp->pic[1] != NULL;
        showPicture(cp->pic, cp->ow, cp->oh, cp->f);
        return;
    }
    // Give decoding priority over saved data
    for (int tries = 0; ; tries++) {
        if (isRam(galFiles[idx])) {
            // Decode straight from the copy in memory
            const RamPhoto *rp = ramStoreFind(galFiles[idx] + 4);
            if (!rp) { snprintf(galErr, sizeof galErr, "No longer in RAM"); return; }
            galBytes = (long)rp->size;
            rgb = stbi_load_from_memory(rp->data, (int)rp->size, &w, &h, &comp, 3);
        } else {
            char path[96];
            galBytes = photoPath(path, sizeof path, galFiles[idx]);
            rgb = stbi_load(path, &w, &h, &comp, 3);
        }
        if (rgb || tries || !picCacheN) break;
        picCacheFree();
    }
    if (!rgb) {
        snprintf(galErr, sizeof galErr, "Can't open: %.26s", stbi_failure_reason());
        return;
    }
    galOrigW = w; galOrigH = h;

    // Upload 3D data if the image is actually 3D, insane concept I know
    galStereo = isStereoName(galFiles[idx]) && w >= 2;
    int sw = galStereo ? w / 2 : w, ow = 0, oh = 0, f = 1;
    u16 *pic[2] = { NULL, NULL };
    for (int e = galStereo ? 1 : 0; e >= 0; e--) {
        pic[e] = shrinkPicture(rgb, w, e ? w / 2 : 0, sw, h, &ow, &oh, &f);
        while (!pic[e] && picDropOldest()) pic[e] = shrinkPicture(rgb, w, e ? w / 2 : 0, sw, h, &ow, &oh, &f);
    }
    stbi_image_free(rgb);
    if (!pic[0] || (galStereo && !pic[1])) {
        free(pic[0]); free(pic[1]);
        snprintf(galErr, sizeof galErr, "Out of memory");
        return;
    }
    showPicture(pic, ow, oh, f);
    picKeep(galFiles[idx], pic, ow, oh, f, galOrigW, galOrigH, galBytes);
}



// List the photos and show the newest one (the cameras must already be off)
// Prefer ram sets default to images in memory
void galleryOpen(bool preferRam)
{
    if (preferRam) galTab = 1;
    tabPos[0] = tabPos[1] = -1;
    galleryScan();
    galIdx = galCount > 0 ? galCount - 1 : 0;
    galleryLoad(galIdx);
}

// switch between photos/ram lists
void gallerySetTab(int tab)
{
    if (tab < 0 || tab > 1 || tab == galTab) return;
    tabPos[galTab] = galIdx;
    galTab = tab;
    galleryScan();
    int at = tabPos[galTab];
    galIdx = at >= 0 && at < galCount ? at : (galCount > 0 ? galCount - 1 : 0);
    galleryLoad(galIdx);
}

int galleryTab(void) { return galTab; }
int galleryCount(void) { return galCount; }
int galleryIndex(void) { return galIdx; }
const char *galleryKey(int i) { return i >= 0 && i < galCount ? galFiles[i] : ""; }

// Show picture i 
void gallerySelect(int i)
{
    if (i < 0 || i >= galCount) return;
    galIdx = i;
    galleryLoad(galIdx);
}

// Stats one line under grid
void galleryStatusLine(char *out, size_t n)
{
    if (galCount == 0) { snprintf(out, n, "%s", galTab ? "Nothing in RAM" : "No photos"); return; }
    const char *name = galFiles[galIdx];
    if (isRam(name)) name += 4;
    char what[48];
    if (isRec(name)) snprintf(what, sizeof what, "Frame %d of %d", atoi(name + 4) + 1, recCount());
    else snprintf(what, sizeof what, "%.30s", name);
    if (galErr[0]) snprintf(out, n, "%d/%d  %s  %s", galIdx + 1, galCount, what, galErr);
    else if (galStereo) snprintf(out, n, "%d/%d  %s  %dx%d 3D", galIdx + 1, galCount, what, galOrigW / 2, galOrigH);
    else snprintf(out, n, "%d/%d  %s  %dx%d", galIdx + 1, galCount, what, galOrigW, galOrigH);
}



// List to keep track of the correct number after frames are deleted
// If a gif is playing then it stays on picture displaying, otherwise shows GIF saved, photo # and gifnum
// Otherwise just gets the newest data
void galleryRescan(int gifNum)
{
    char *cur = galCount > 0 && !isRec(galFiles[galIdx]) ? strdup(galFiles[galIdx]) : NULL;
    if (!cur && galTab == 1) { tabPos[1] = -1; galTab = 0;}
    galleryScan();
    int pick = -1;
    for (int i = 0; cur && i < galCount; i++)
        if (!strcmp(galFiles[i], cur)) {
            pick = i;
            break;
        }
    free(cur);
    if (pick >= 0) {
        galIdx = pick;
        return;
    }
    char pre[12];
    snprintf(pre, sizeof pre, "POL_%04d", gifNum);
    for (int i = 0; i < galCount; i++)
        if (!strncmp(galFiles[i], pre, 8) && isGifName(galFiles[i])) {
            pick = i;
            break;
        }
    galIdx = pick >= 0 ? pick : (galCount > 0 ? galCount - 1 : 0);
    galleryLoad(galIdx);
}

// Size of the picture currently in the texture; false if there isn't one
bool galleryPictureSize(int *w, int *h)
{
    *w = vImgW; *h = vImgH;
    return vImgW > 0 && vImgH > 0;
}

// 3D if true
bool galleryIsStereo(void)
{
    return galStereo && vImgW > 0;
}

bool galleryOnRecording(void)
{
    return galCount > 0 && isRec(galFiles[galIdx]);
}
