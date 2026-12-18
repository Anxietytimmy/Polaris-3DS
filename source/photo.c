// Take pictures

#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>
#include "settings.h"
#include "photo.h"
#include "ramstore.h"
#include "rawdng.h"
#include "postfx.h"
#include <math.h>
#include "workers.h"
#include "thumbs.h"

// Image encoder
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

// Struct for photo config
// Cam mode, resolution, filename
// Save and PNG or JPG
// Image data storage
// Transformation 
// Width
typedef struct {
    int mode, w, h, num;
    bool png;
    u16 *left, *right;
    Affine xf;
    int outW;
    int outX0;
    float feather;
    u8 *rgb;
    bool ram;
    u32 savedBytes;
    u32 ms;
    PostOpts post;
    bool raw;
    bool rawSaved;
    u16 *raw12;
    float rawEv;
    bool fbSide;
} PhotoJob;

static PhotoJob job;
static Thread photoThread = NULL;
//  0 = idle, 1 = saving, 2 = saved, 3 = failed
static volatile int photoState = 0;
static int photoShown = -1;
static int saveSeq = 0;
static int nextPhotoNum = 1;
static int nextRamNum = 1;

// Save progress
// Eyes hurt
enum { PROG_PREP, PROG_RAW, PROG_POST, PROG_ENCODE, PROG_WRITE };
static volatile int progPhase = PROG_PREP, progPct = 0, progPart = 1, progParts = 1;
static volatile u32 progBytes = 0;
#define WRITE_CHUNK (64 * 1024)
#define DNG_CHUNK (256 * 1024)

typedef struct { u32 open, alloc, write, close, post, encode; } SaveTimes;
static volatile SaveTimes saveT[2];
static int folderFiles = -1;
static inline u32 msSince(u64 t) { return (u32)((svcGetSystemTick() - t) / CPU_TICKS_PER_MSEC); }

static FILE *openSized(const char *path, size_t size, volatile SaveTimes *t)
{
    u64 t0 = svcGetSystemTick();
    FILE *f = fopen(path, "wb");
    t->open += msSince(t0);
    if (!f) return NULL;
    t0 = svcGetSystemTick();
    ftruncate(fileno(f), (off_t)size);
    t->alloc += msSince(t0);
    return f;

}

// Allocate a spare file at the max size for raw
#define SPARE_PATH PHOTO_DIR "/POLARIS.SPR"
#define SPARE_BYTES (2u << 20)

enum { SPARE_NONE, SPARE_FILLING, SPARE_READY };
static volatile int spareState = SPARE_NONE;
static LightLock spareLock;

static void spareFillFn(void *arg)
{
    (void)arg;
    struct stat st;
    bool ok = stat(SPARE_PATH, &st) == 0 && (u64)st.st_size >= SPARE_BYTES;   
    if (!ok) {
        mkdir(PHOTO_DIR, 0777);
        FILE *f = fopen(SPARE_PATH, "wb");
        if (f) {
            ok = ftruncate(fileno(f), (off_t)SPARE_BYTES) == 0;
            if (fclose(f) != 0) ok = false;
        }
        if (!ok) remove(SPARE_PATH);
    }
    spareState = ok ? SPARE_READY : SPARE_NONE;
}

// Make a spare file
static void spareStart(void)
{
    LightLock_Lock(&spareLock);
    bool go = spareState == SPARE_NONE;
    if (go) spareState = SPARE_FILLING;
    LightLock_Unlock(&spareLock);
    if (!go) return;
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    prio = prio + 2 > 0x3F ? 0x3F : prio + 2;
    // Ensure its detached so it doesn't hang the UI
    if (!threadCreate(spareFillFn, NULL, 16 * 1024, prio, -2, true)) spareState = SPARE_NONE;
}

void photoPrepareRaw(bool on)
{
    if (on) spareStart();
}

// You wanted this, welcome to my world
static bool spareTake(size_t bytes)
{
    LightLock_Lock(&spareLock);
    bool ok = spareState == SPARE_READY && bytes <= SPARE_BYTES;
    if (ok) spareState = SPARE_NONE;
    LightLock_Unlock(&spareLock);
    return ok;
}

// Open the spare.
static FILE *openDng(const char *dp, size_t total, bool *fromSpare)
{
    *fromSpare = false;
    if (spareTake(total)) {
        u64 t0 = svcGetSystemTick();
        // r+b keeps the space; wb would throw it away
        FILE *f = rename(SPARE_PATH, dp) == 0 ? fopen(dp, "r+b") : NULL;
        saveT[0].alloc += msSince(t0);
        if (f) { *fromSpare = true; return f; }
        remove(dp);
    }
    return openSized(dp, total, &saveT[0]);
}

static void initExpand(void);
static bool numbersScanned = false;

static void scanPhotoNumbers(void)
{
    mkdir(PHOTO_DIR, 0777);
    int highest = 0, count = 0;
    DIR *d = opendir(PHOTO_DIR);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            const char *n = e->d_name;
            count++;
            if (strncmp(n, "POL_", 4) != 0) continue;
            int num = 0, digits = 0;
            while (digits < 4 && n[4 + digits] >= '0' && n[4 + digits] <= '9') num = num * 10 + (n[4 + digits++] - '0');
            if (digits == 4 && num > highest) highest = num;
        }
        closedir(d);
    }
    nextPhotoNum = highest + 1;
    folderFiles = count;
    numbersScanned = true;
}

static Thread scanThread = NULL;

static void scanThreadFn(void *arg)
{
    (void)arg;
    scanPhotoNumbers();
}

static void waitScan(void)
{
    if (scanThread) {
        threadJoin(scanThread, U64_MAX);
        threadFree(scanThread);
        scanThread = NULL;
    }
}

void photoInit(void)
{
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (prio < 0x3F) prio++;
    scanThread = threadCreate(scanThreadFn, NULL, 16 * 1024, prio, -2, false);
    if (!scanThread) scanPhotoNumbers();
    LightLock_Init(&spareLock);
    initExpand();
}

static int takePhotoNumber(void)
{
    waitScan();
    if (!numbersScanned) scanPhotoNumbers();
    if (nextPhotoNum > 9999) nextPhotoNum = 9999; 
    return nextPhotoNum++;
}


// convert 565 data to RGB8
// Floats to int is slow
// Instead we use two tables and fixed point sampling
// Where tables (v * 255 / 31 and v * 255 / 63)
static u8 E5[32], E6[64];
static void initExpand(void)
{
    if (E5[31]) return;
    for (int i = 0; i < 64; i++) E6[i] = (u8)(i * 255 / 63);
    for (int i = 0; i < 32; i++) E5[i] = (u8)(i * 255 / 31);
}

// Resampling into floats required a conversion to int
// Which isn't amazing, so now positions are fixed point
// Steps along rows are done in adds, and blend uses 11 bit weights within 1 level of float
#define FIX_ONE 4294967296.0
static inline s64 toFix(double v) { return (s64)(v * FIX_ONE + (v < 0 ? -0.5 : 0.5)); }

// Inverse of RCAM transform and output pixel step distance
typedef struct {
    double ia, ib, ic, id, tx, ty;
    s64 dU, dV;
} InvXf;

static void invXf(const Affine *m, InvXf *x)
{
    double det = (double)m->a * m->d - (double)m->b * m->c;
    x->ia = m->d / det; x->ib = -m->b / det; x->ic = -m->c / det; x->id = m->a / det;
    x->tx = m->tx; x->ty = m->ty;
    x->dU = toFix(x->ia);
    x->dV = toFix(x->ic);
}

// Output to be sampled
static inline void rowStart(const InvXf *x, int sx, int y, s64 *u, s64 *v)
{
    double dx = sx - x->tx, dy = y - x->ty;
    *u = toFix(x->ia * dx + x->ib * dy);
    *v = toFix(x->ic * dx + x->id * dy);
}




// Get samples of the camera 
// Bilinear at u, v is 32.32 fixed point
// Samples are then scaled by 2^14 without rounding.
static inline bool sample565(const u16 *img, int w, int h, s64 u, s64 v, u32 out[3])
{
    if (u < 0 || v < 0 || u > ((s64)(w - 1) << 32) || v > ((s64)(h - 1) << 32))
    return false;
    int x0 = (int)(u >> 32), y0 = (int)(v >> 32);
    u32 fx = (u32)(u >> 21) & 2047, fy = (u32)(v >> 21) & 2047;
    const u16 *r0 = img + y0 * w + x0;
    int sx = x0 + 1 < w ? 1 : 0;
    const u16 *r1 = y0 + 1 < h ? r0 + w : r0;
    u32 p00 = r0[0], p10 = r0[sx], p01 = r1[0], p11 = r1[sx];
    // Weights add to 2^22, so everything fits fine.
    u32 w00 = (2048 - fx) * (2048 - fy), w10 = fx * (2048 - fy), w01 = (2048 - fx) * fy, w11 = fx * fy;
    out[0] = (E5[p00 >> 11] * w00 + E5[p10 >> 11] * w10 + E5[p01 >> 11] * w01 + E5[p11 >> 11] * w11) >> 8;
    out[1] = (E6[(p00 >> 5) & 63] * w00 + E6[(p10 >> 5) & 63] * w10 + E6[(p01 >> 5) & 63] * w01 + E6[(p11 >> 5) & 63] * w11) >> 8;
    out[2] = (E5[p00 & 31] * w00 + E5[p10 & 31] * w10 + E5[p01 & 31] * w01 + E5[p11 & 31] * w11) >> 8;
    return true;
}
#define ROUND14(v) ((u8)(((v) + 8192) >> 14))

// Split rows over workers
static volatile int rowsDone;
static void rowsProgress(int n, int h)
{
    int d = __atomic_add_fetch(&rowsDone, n, __ATOMIC_RELAXED);
    __atomic_store_n(&progPct, d * 100 / h, __ATOMIC_RELAXED);
}

typedef struct {
    const PhotoJob *j;
    u8 *rgb;
    InvXf xf;
    int ew;             
    int fadeX;          
    const u16 *alpha;    
} ResampleJob;



// convert 565 to RGB8
static u8 *to888(const u16 *src, int w, int h)
{
    u8 *rgb = malloc((size_t)w * h * 3);
    if (!rgb) return NULL;
    for (int y = 0; y < h; y++) {
        progPct = y * 100 / h;
        for (int i = y * w; i < (y + 1) * w; i++) {  
            u16 p = src[i];
            u8 r = (p >> 11) & 31, g = (p >> 5) & 63, b = p & 31;
            rgb[i * 3 + 0] = (r << 3) | (r >> 2);
            rgb[i * 3 + 1] = (g << 2) | (g >> 4);
            rgb[i * 3 + 2] = (b << 3) | (b >> 2);
        }
    }
    return rgb;
}

static void stitchRows(int y0, int y1, int slot, void *arg)
{
    (void)slot;
    const ResampleJob *rj = (const ResampleJob *)arg;
    const PhotoJob *j = rj->j;
    int w = j->w, h = j->h, ow = j->outW, fadeX = rj->fadeX;
    int leftEnd = fadeX < ow ? fadeX : ow;

    for (int y = y0; y < y1; y++) {
        u8 *o = rj->rgb + (size_t)y * ow * 3;
        const u16 *l = j->left + y * w;
        // Left camera only
        for (int x = 0; x < leftEnd; x++, o += 3) {
            u16 p = l[x];
            o[0] = E5[p >> 11]; o[1] = E6[(p >> 5) & 63]; o[2] = E5[p & 31];
        }
        // Feather into the right camera, then right only past the left frame
        s64 u, v;
        rowStart(&rj->xf, leftEnd, y, &u, &v);
        for (int x = leftEnd; x < ow; x++, o += 3, u += rj->xf.dU, v += rj->xf.dV) {
            u32 R[3];
            bool has = sample565(j->right, w, h, u, v, R);
            if (x >= w) {
                if (has) { o[0] = ROUND14(R[0]); o[1] = ROUND14(R[1]); o[2] = ROUND14(R[2]); }
                else o[0] = o[1] = o[2] = 0;
                continue;
            }
            u16 p = l[x];
            u32 L0 = E5[p >> 11], L1 = E6[(p >> 5) & 63], L2 = E5[p & 31];
            if (!has) { o[0] = (u8)L0; o[1] = (u8)L1; o[2] = (u8)L2; continue; }
            // left * (1 - a) + right * a, a out of 1024 and right scaled by 2^14: tops out just under 2^32
            u32 a = rj->alpha[x - fadeX], la = (1024 - a) << 14;
            o[0] = (u8)((L0 * la + R[0] * a + (1u << 23)) >> 24);
            o[1] = (u8)((L1 * la + R[1] * a + (1u << 23)) >> 24);
            o[2] = (u8)((L2 * la + R[2] * a + (1u << 23)) >> 24);
        }
    }
    rowsProgress(y1 - y0, h);
}


// If dual mode is active, stretch the camera frame
// How can I be sure im here
static u8 *stitch(const PhotoJob *j)
{
    int w = j->w, h = j->h, ow = j->outW;
    u8 *rgb = malloc((size_t)ow * h * 3);
    if (!rgb) return NULL;
    float fadeStart = (float)w - j->feather;
    float invFeather = 1.0f / j->feather;

    ResampleJob rj = { .j = j, .rgb = rgb };
    invXf(&j->xf, &rj.xf);
    // first column at or past fadeStart
    int fadeX = (int)fadeStart;
    if ((float)fadeX < fadeStart) fadeX++;
    if (fadeX < 0) fadeX = 0;
    if (fadeX > w) fadeX = w;
    u16 *alpha = malloc((size_t)(w - fadeX + 1) * sizeof *alpha);
    if (!alpha) { free(rgb); return NULL; }
    for (int x = fadeX; x < w; x++) alpha[x - fadeX] = (u16)((x - fadeStart) * invFeather * 1024.0f + 0.5f);
    rj.fadeX = fadeX;
    rj.alpha = alpha;

    initExpand();
    rowsDone = 0;
    parallelFor(h, 8, stitchRows, &rj);
    free(alpha);
    return rgb;

}

static int fbGap(int w ) 
{
    return (w * 4 + 99) / 198;
}

// its funny
// For all the progress I've made it feels like theres parts stuck
// I don't know what i'll do tomorrow
static u8 *sideBySideFB(const PhotoJob *j, int *outW)
{
    int w = j->w, h = j->h, gap = fbGap(w), ow = 2 * w + gap;
    u8 *rgb = calloc((size_t)ow * h * 3, 1);   // calloc: the gap is black
    if (!rgb) return NULL;
    for (int y = 0; y < h; y++) {
        progPct = y * 100 / h;
        for (int side = 0; side < 2; side++) {
            const u16 *src = (side ? j->right : j->left) + (size_t)y * w;
            u8 *o = rgb + ((size_t)y * ow + (side ? w + gap : 0)) * 3;
            for (int x = 0; x < w; x++) {
                u16 p = src[x];
                u8 r = (p >> 11) & 31, g = (p >> 5) & 63, b = p & 31;
                o[x * 3 + 0] = (r << 3) | (r >> 2);
                o[x * 3 + 1] = (g << 2) | (g >> 4);
                o[x * 3 + 2] = (b << 3) | (b >> 2);
            }
        }
    }
    *outW = ow;
    return rgb;
}


// Between anyone who reads this dumpster fire and me for a sec
// Theres plenty of times where I wanted to give up, and I don't mean just now.
// Plenty of things have happened to make me want to give up 
// I have had feelings of suicide down to not many things keeping me going 
// except one thing, getting better
// don't give up. You're going through hell, why stop in it? - Adam


static void sideBySideRows(int y0, int y1, int slot, void *arg)
{
    (void)slot;
    const ResampleJob *rj = (const ResampleJob *)arg;
    const PhotoJob *j = rj->j;
    int w = j->w, h = j->h, x0 = j->outX0, ew = rj->ew;

    for (int y = y0; y < y1; y++) {
        u8 *oL = rj->rgb + (size_t)y * ew * 6;
        u8 *oR = oL + (size_t)ew * 3;
        const u16 *l = j->left + y * w + x0;
        s64 u, v;
        rowStart(&rj->xf, x0, y, &u, &v);
        for (int x = 0; x < ew; x++, oL += 3, oR += 3, u += rj->xf.dU, v += rj->xf.dV) {
            u16 p = l[x];
            oL[0] = E5[p >> 11]; oL[1] = E6[(p >> 5) & 63]; oL[2] = E5[p & 31];
            u32 R[3];
            if (sample565(j->right, w, h, u, v, R)) { oR[0] = ROUND14(R[0]); oR[1] = ROUND14(R[1]); oR[2] = ROUND14(R[2]); }
            else oR[0] = oR[1] = oR[2] = 0;
        }
    }
    rowsProgress(y1 - y0, h);
}


// Use calibration data to properly display a 3D image
static u8 *sideBySide(const PhotoJob *j)
{
    int h = j->h, ew = j->outW - j->outX0;
    if (ew <= 0) return NULL;
    u8 *rgb = malloc((size_t)ew * 2 * h * 3);
    if (!rgb) return NULL;

    ResampleJob rj = { .j = j, .rgb = rgb, .ew = ew };
    invXf(&j->xf, &rj.xf);
    initExpand();
    rowsDone = 0;
    parallelFor(h, 8, sideBySideRows, &rj);
    return rgb;
}

// Crop Cam1 into shared area, then warp cam2 into first 
static void hfrRows(int y0, int y1, int slot, void *arg)
{
    (void)slot;
    const ResampleJob *rj = (const ResampleJob *)arg;
    const PhotoJob *j = rj->j;
    int w = j->w, h = j->h, x0 = j->outX0, ew = rj->ew;

    for (int y = y0; y < y1; y++) {
        u8 *o = rj->rgb + (size_t)y * ew * 3;
        if (j->left) {
            const u16 *l = j->left + y * w + x0;
            for (int x = 0; x < ew; x++, o += 3) {
                u16 p = l[x];
                o[0] = E5[p >> 11]; o[1] = E6[(p >> 5) & 63]; o[2] = E5[p & 31];
            }
        } else {
            s64 u, v;
            rowStart(&rj->xf, x0, y, &u, &v);
            for (int x = 0; x < ew; x++, o += 3, u += rj->xf.dU, v += rj->xf.dV) {
                u32 R[3];
                if (sample565(j->right, w, h, u, v, R)) { o[0] = ROUND14(R[0]); o[1] = ROUND14(R[1]); o[2] = ROUND14(R[2]); }
                else o[0] = o[1] = o[2] = 0;
            }
        }
    }
    rowsProgress(y1 - y0, h);
}

static u8 *hfrCompose(const PhotoJob *j)
{
    int h = j->h, ew = j->outW - j->outX0;
    if (ew <= 0 || (!j->left && !j->right)) return NULL;
    u8 *rgb = malloc((size_t)ew * h * 3);
    if (!rgb) return NULL;

    ResampleJob rj = { .j = j, .rgb = rgb, .ew = ew };
    invXf(&j->xf, &rj.xf);
    initExpand();
    rowsDone = 0;
    parallelFor(h, 8, hfrRows, &rj);
    return rgb;
}


typedef struct { u8 *data; size_t size, cap; bool fail; } MemOut;
static void memWrite(void *ctx, void *data, int size)
{
    MemOut *m = (MemOut *)ctx;
    if (m->fail || size <= 0) return;
    if (m->size + (size_t)size > m->cap) {
        size_t cap = m->cap ? m->cap * 2 : 256 * 1024;
        while (cap < m->size + (size_t)size) cap *= 2;
        u8 *p = realloc(m->data, cap);
        if (!p) { m->fail = true; return; }
        m->data = p;
        m->cap = cap;
    }
    memcpy(m->data + m->size, data, (size_t)size);
    m->size += (size_t)size;
    progBytes = (u32)m->size;
}


// When this world is no more
// The moon is all well see
static bool writeDng(const char *path, int w, int h, const u8 *rgb, const u16 *raw12, float ev)
{
    char dp[64];
    snprintf(dp, sizeof dp, "%s", path);
    char *dot = strrchr(dp, '.');
    if (!dot || (size_t)(dot - dp) + 5 > sizeof dp) return false;
    strcpy(dot, ".dng");

    progPhase = PROG_RAW; progPct = 0;
    int bits = raw12 ? 12 : 8;
    u8 *buf = malloc(DNG_CHUNK);
    if (!buf) return false;
    u32 hdr = dngHeader(buf, w, h, bits, ev);
    u32 rowBytes = dngRowBytes(w, bits);
    size_t total = hdr + (size_t)rowBytes * h;
    bool fromSpare;
    FILE *f = openDng(dp, total, &fromSpare);
    if (!f) { free(buf); return false; }
    u64 t0 = svcGetSystemTick();
    bool good = fwrite(buf, 1, hdr, f) == hdr;
    int rowsPer = DNG_CHUNK / rowBytes;
    if (rowsPer < 1) rowsPer = 1;  
    for (int y = 0; good && y < h; y += rowsPer) {
        int y1 = y + rowsPer < h ? y + rowsPer : h;
        size_t n = (size_t)(y1 - y) * rowBytes;
        const u8 *src = rgb + (size_t)y * rowBytes;
        if (raw12) { dngPack12(raw12, w, y, y1, buf); src = buf; }
        if (fwrite(src, 1, n, f) != n) good = false;
        progPct = y1 * 100 / h;
    }
    if (good && fromSpare && fflush(f) == 0) good = ftruncate(fileno(f), (off_t)total) == 0;
    saveT[0].write += msSince(t0);
    t0 = svcGetSystemTick();
    if (fclose(f) != 0) good = false;
    saveT[0].close += msSince(t0);
    free(buf);
    if (!good) remove(dp);
    return good;
    // Ill ask you to fly away with me

}

// I mean I have no idea what this does but if I squint I think it says save image?
// oh mah gaw
static bool writeImage(PhotoJob *j, const char *path, int w, int h, u8 *rgb)
{
    if (!rgb) return false;
    // Raw writing first
    if (j->raw) {
        if (!writeDng(path, w, h, rgb, j->raw12, j->rawEv)) return false;
        j->rawSaved = true;
    }
    // Post process 
    if (postActive(&j->post)) {
        progPhase = PROG_POST; progPct = 0;
        u64 tp = svcGetSystemTick();
        postProcess(rgb, w, h, &j->post, &progPct);
        saveT[1].post += msSince(tp);
    }

    // floating in between
    if (!j->ram) {
        const char *slash = strrchr(path, '/');
        thumbsAddRGB(slash ? slash + 1 : path, rgb, w, h);
    }

    // Encode into RAM first before writing into SD
    progPhase = PROG_ENCODE; progPct = 0; progBytes = 0;
    MemOut m = { NULL, 0, 0, false };
    u64 te = svcGetSystemTick();
    int ok = j->png ? stbi_write_png_to_func(memWrite, &m, w, h, 3, rgb, w * 3) : stbi_write_jpg_to_func(memWrite, &m, w, h, 3, rgb, 92);
    saveT[1].encode += msSince(te);
    if (!ok || m.fail) { free(m.data); return false; }
    j->savedBytes += (u32)m.size;
    if (j->ram) {
        u8 *fit = realloc(m.data, m.size);   
        if (fit) m.data = fit;
        return ramStoreAdd(path, m.data, m.size);
    }
    progPhase = PROG_WRITE;
    FILE *f = openSized(path, m.size, &saveT[1]);
    if (!f) { free(m.data); return false; }
    u64 t0 = svcGetSystemTick();
    size_t done = 0;
    bool good = true;
    while (done < m.size) {
        size_t n = m.size - done;
        if (n > WRITE_CHUNK) n = WRITE_CHUNK;
        if (fwrite(m.data + done, 1, n, f) != n) { good = false; break; }
        done += n;
        progPct = (int)((u64)done * 100 / m.size);
    }
    saveT[1].write += msSince(t0);
    t0 = svcGetSystemTick();
    if (fclose(f) != 0) good = false;
    saveT[1].close += msSince(t0);
    free(m.data);
    if (!good) remove(path);   
    return good;

}

// photo thread
static void photoWorker(void *arg)
{
    (void)arg;
    PhotoJob *j = &job;
    const char *ext = j->png ? "png" : "jpg";
    char path[64];
    bool ok;
    u8 *rgb;
    // SD card: full path. RAM: just a name, RAM_0001.jpg
    const char *pre = j->ram ? "RAM_" : PHOTO_DIR "/POL_";
    u64 t0 = svcGetSystemTick();
    j->rawSaved = false;
    j->savedBytes = 0;
    memset((void *)saveT, 0, sizeof saveT);
    progPart = 1;
    progParts = (!j->rgb && (j->mode == MODE_ALIGN || (j->mode == MODE_FB && !j->fbSide))) ? 2 : 1;
    progPhase = PROG_PREP; progPct = 0; progBytes = 0;


    // I came out of a bender holy FUCK AM I FUCKIN JOHN ELSE IF 
    if (j->rgb) {
        // On low light stacks, save directly since most of our work is done already.
        snprintf(path, sizeof path, "%s%04d.%s", pre, j->num, ext);
        ok = writeImage(j, path, j->w, j->h, j->rgb);
        free(j->rgb);
        j->rgb = NULL;
        free(j->raw12);
        j->raw12 = NULL;
    } else if (j->mode == MODE_3D) {
        rgb = sideBySide(j);
        snprintf(path, sizeof path, "%s%04d_3D.%s", pre, j->num, ext);
        ok = writeImage(j, path, 2 * (j->outW - j->outX0), j->h, rgb);
        free(rgb);
    } else if (j->mode == MODE_DUAL) {
        rgb = stitch(j);
        snprintf(path, sizeof path, "%s%04d.%s", pre, j->num, ext);
        ok = writeImage(j, path, j->outW, j->h, rgb);
        free(rgb);
    } else if (j->mode == MODE_FB && j->fbSide && j->right) {
        int ow = 0;
        rgb = sideBySideFB(j, &ow);
        snprintf(path, sizeof path, "%s%04d_FB.%s", pre, j->num, ext);
        ok = writeImage(j, path, ow, j->h, rgb);
        free(rgb);
    } else if (j->mode == MODE_HFR) {
        rgb = hfrCompose(j);
        snprintf(path, sizeof path, "%s%04d.%s", pre, j->num, ext);
        ok = writeImage(j, path, j->outW - j->outX0, j->h, rgb);
        free(rgb);
    } else if (j->mode == MODE_ALIGN || j->mode == MODE_FB) {
        bool fb = j->mode == MODE_FB;
        rgb = to888(j->left, j->w, j->h);
        snprintf(path, sizeof path, "%s%04d%s.%s", pre, j->num, fb ? "_B" : "_L", ext);
        ok = writeImage(j, path, j->w, j->h, rgb);
        free(rgb);
        progPart = 2; progPhase = PROG_PREP; progPct = 0;
        rgb = to888(j->right, j->w, j->h);
        snprintf(path, sizeof path, "%s%04d%s.%s", pre, j->num, fb ? "_F" : "_R", ext);
        ok = writeImage(j, path, j->w, j->h, rgb) && ok;
        free(rgb);
    } else {
        rgb = to888(j->left, j->w, j->h);
        snprintf(path, sizeof path, "%s%04d.%s", pre, j->num, ext);
        ok = writeImage(j, path, j->w, j->h, rgb);
        free(rgb);
    }
    free(j->left);
    free(j->right);
    j->left = j->right = NULL;
    j->ms = (u32)((svcGetSystemTick() - t0) / CPU_TICKS_PER_MSEC);
    photoState = ok ? 2 : 3;

    if (j->raw) spareStart();

}


void waitPhotoThread(void)
{
    waitScan();
    if (photoThread) {
        threadJoin(photoThread, U64_MAX);
        threadFree(photoThread);
        photoThread = NULL;
    }
}

static void launchWorker(void)
{
    // Runs on Core2 on N3DS in theory, on O3DS I'll probably move parts of the camera to Core1
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (prio < 0x3F) prio++;
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    if (n3ds) photoThread = threadCreate(photoWorker, NULL, 64 * 1024, prio, 2, false);
    if (!photoThread) photoThread = threadCreate(photoWorker, NULL, 64 * 1024, prio, -2, false);
    if (!photoThread) photoWorker(NULL);  

}

// Give frames to worker 
static void startPhotoFrom(const Settings *s, const u16 *left, const u16 *right, int w, int h, const Affine *xf, int outX0, int outW, bool camDma)
{
    if (photoState == 1) return;   // still saving the previous photo
    waitPhotoThread();

    size_t bytes = (size_t)w * h * 2;
    job.mode = s->mode; job.w = w; job.h = h; job.png = s->png;
    job.fbSide = s->fbSide;
    job.xf = *xf; job.outW = outW; job.outX0 = outX0; job.feather = 24.0f * w / 640.0f;
    job.left  = left ? malloc(bytes) : NULL;
    job.right = right ? malloc(bytes) : NULL;
    if ((!left && !right) || (left && !job.left) || (right && !job.right)) {
        free(job.left); free(job.right);
        job.left = job.right = NULL;
        photoState = 3;
        return;
    }

    // Camera already wrote a previous frame so invalidate
    if (left) {
        if (camDma) GSPGPU_InvalidateDataCache(left, bytes);
        memcpy(job.left, left, bytes);
    }
    if (right) { if (camDma) GSPGPU_InvalidateDataCache(right, bytes); memcpy(job.right, right, bytes); }

    job.ram = s->saveRam == SAVE_RAM;
    job.post = s->post;
    job.raw = s->raw && !job.ram;
    job.raw12 = NULL;
    job.rawEv = 0.0f;
    if (job.ram) {
        job.num = nextRamNum++;
    } else {
        job.num = takePhotoNumber();
    }

    if (s->shutter) CAMU_PlayShutterSound(SHUTTER_SOUND_TYPE_NORMAL);
    progPart = 1; progParts = (job.mode == MODE_ALIGN || (job.mode == MODE_FB && !job.fbSide)) ? 2 : 1;
    progPhase = PROG_PREP; progPct = 0; progBytes = 0;
    saveSeq++;
    photoState = 1;

    launchWorker();
}

void startPhoto(const Settings *s, const u16 *left, const u16 *right, int w, int h, const Affine *xf, int outX0, int outW)
{
    startPhotoFrom(s, left, right, w, h, xf, outX0, outW, true);
}


void startPhotoFrames(const Settings *s, const u16 *left, const u16 *right, int w, int h, const Affine *xf, int outX0, int outW)
{
    startPhotoFrom(s, left, right, w, h, xf, outX0, outW, false);
}

// and we go to the farthest reaches
bool photoLastFailed(void) { return photoState == 3; }


// indicate if saving actually worked
const char *photoStatusText(void)
{
    static char msg[48] = "";
    int st = photoState;
    if (st == 1) {
        char part[8] = "";
        if (progParts > 1) snprintf(part, sizeof part, " %d/%d", progPart, progParts);
        unsigned long kb = (unsigned long)(progBytes + 1023) / 1024;
        if (progPhase == PROG_PREP)        
        snprintf(msg, sizeof msg, "Photo%s: preparing %d%%", part, progPct);
        else if (progPhase == PROG_RAW)
        snprintf(msg, sizeof msg, "Photo%s: writing RAW %d%%", part, progPct);
        else if (progPhase == PROG_POST)
        snprintf(msg, sizeof msg, "Photo%s: filters %d%%", part, progPct);
        else if (progPhase == PROG_ENCODE) 
        snprintf(msg, sizeof msg, "Photo%s: encoding %lu KB", part, kb);
        else                               
        snprintf(msg, sizeof msg, "Photo%s: writing %d%% of %lu KB", part, progPct, kb);
        photoShown = -1;
        return msg;
    }
    int key = saveSeq * 4 + st;   
    if (key == photoShown) return msg;
    photoShown = key;
    msg[0] = '\0';
    if (st == 1) snprintf(msg, sizeof msg, "Photo: saving...");
    else if (st == 2) snprintf(msg, sizeof msg, "Photo: %s_%04d  %lu KB%s  %lu ms", job.ram ? "RAM" : "saved POL",
    job.num, (unsigned long)(job.savedBytes + 1023) / 1024, job.rawSaved ? " +DNG" : "", (unsigned long)job.ms);
    else if (st == 3) snprintf(msg, sizeof msg, "Photo: save failed");
    return msg;
}

const char *photoTimingText(void)
{
    static char out[160];
    out[0] = '\0';
    if (photoState < 2) return out;
    size_t len = 0;
    const char *ext = job.png ? "PNG" : "JPG";
    if (job.rawSaved)
        len += snprintf(out + len, sizeof out - len, "DNG ms: open %lu alloc %lu wr %lu close %lu\n",
                        (unsigned long)saveT[0].open, (unsigned long)saveT[0].alloc, (unsigned long)saveT[0].write, (unsigned long)saveT[0].close);
    if (len < sizeof out)
        len += snprintf(out + len, sizeof out - len, "%s ms: filters %lu encode %lu\n", ext,
                        (unsigned long)saveT[1].post, (unsigned long)saveT[1].encode);
    if (len < sizeof out)
        len += snprintf(out + len, sizeof out - len, "%s ms: open %lu alloc %lu wr %lu close %lu\n", ext,
                        (unsigned long)saveT[1].open, (unsigned long)saveT[1].alloc, (unsigned long)saveT[1].write, (unsigned long)saveT[1].close);
    if (folderFiles >= 0 && len < sizeof out)
        snprintf(out + len, sizeof out - len, "Photo folder: %d files\n", folderFiles);
    return out;
}


bool photoBusy(void)
{
    return photoState == 1;
}



// Save already finished image
void startPhotoRGB(const Settings *s, u8 *rgb, u16 *raw12, int w, int h, float rawGain)
{
    if (photoState == 1) { free(rgb);  free(raw12); return; }   
    waitPhotoThread();
    job.mode = MODE_SINGLE; job.w = w; job.h = h; job.png = s->png;
    job.fbSide = false;
    job.left = job.right = NULL;
    job.rgb = rgb;
    job.ram = s->saveRam == SAVE_RAM;
    job.post = s->post;
    job.raw = s->raw && !job.ram;
    if (!job.raw) { free(raw12); raw12 = NULL; }
    job.raw12 = raw12;
    job.rawEv = rawGain > 1.0f ? log2f(rawGain) : 0.0f;
    if (job.ram) {
        job.num = nextRamNum++;
    } else {
        job.num = takePhotoNumber();
    }
    progPart = 1; progParts = 1;
    progPhase = PROG_ENCODE; progPct = 0; progBytes = 0;
    saveSeq++;
    photoState = 1;
    launchWorker();

}

int photoTakeNumber(void) { return takePhotoNumber(); }

int photoComposeParts(int mode, bool fbSide, bool hasRight)
{
    return hasRight && (mode == MODE_ALIGN || (mode == MODE_FB && !fbSide)) ? 2 : 1;
}

u8 *photoCompose(int part, int mode, bool fbSide, const u16 *left, const u16 *right, int w, int h,
                 const Affine *xf, int outX0, int outW, int *picW, int *picH, const char **suffix)
{
    PhotoJob j;
    memset(&j, 0, sizeof j);
    j.mode = mode; j.w = w; j.h = h; j.fbSide = fbSide;
    j.left = (u16 *)left; j.right = (u16 *)right;
    j.xf = *xf; j.outX0 = outX0; j.outW = outW; j.feather = 24.0f * w / 640.0f;
    *picW = w; *picH = h; *suffix = "";
    if (mode == MODE_HFR) {
        *picW = outW - outX0;
        *suffix = "_HFR";
        return hfrCompose(&j);
    }
    if (mode == MODE_3D && right) {
        *picW = 2 * (outW - outX0); *suffix = "_3D";
        return sideBySide(&j);
    }
    if (mode == MODE_DUAL && right) {
        *picW = outW;
        return stitch(&j);
    }
    if (mode == MODE_FB && fbSide && right) {
        *suffix = "_FB";
        return sideBySideFB(&j, picW);
    }
    if ((mode == MODE_ALIGN || mode == MODE_FB) && right) {
        bool fb = mode == MODE_FB;
        *suffix = part ? (fb ? "_F" : "_R") : (fb ? "_B" : "_L");
        return to888(part ? right : left, w, h);
    }
    return to888(left, w, h);
}
