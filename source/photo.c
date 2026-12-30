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
#include "px565.h"
#include "hfralign.h"
#include "imgenc.h"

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
    int quality;     // JPG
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
#define WRITE_CHUNK (256 * 1024)
#define DNG_CHUNK (256 * 1024)

typedef struct { u32 open, alloc, write, close, post, encode; } SaveTimes;
static volatile SaveTimes saveT[2];
static int folderFiles = -1;

// Write in chunks as we go
static FILE *openSized(const char *path, volatile SaveTimes *t)
{
    u64 t0 = svcGetSystemTick();
    FILE *f = fopen(path, "wb");
    t->open += msSince(t0);
    if (f) setvbuf(f, NULL, _IONBF, 0);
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
    // Ensure its detached so it doesn't hang the UI
    if (!threadCreate(spareFillFn, NULL, 16 * 1024, prioBelow(2), -2, true)) spareState = SPARE_NONE;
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
    return openSized(dp, &saveT[0]);
}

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
    scanPhotoNumbers();
}

static void waitScan(void)
{
    threadEnd(&scanThread);
}

void photoInit(void)
{
    scanThread = threadCreate(scanThreadFn, NULL, 16 * 1024, prioBelow(1), -2, false);
    if (!scanThread) scanPhotoNumbers();
    LightLock_Init(&spareLock);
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
// Instead we use two tables and fixed point sampling, both in px565.h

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
    bool quiet;          // not a photo, leave its progress alone
} ResampleJob;

// Make sure to hold one frame for threads, prevents running out of memory when saving in 3D
static __thread struct { u8 *p; size_t cap; bool on, used; } keep;

void picHold(bool on)
{
    if (!on) { picTrim(); keep.p = NULL; keep.used = false; }
    keep.on = on;
}

void picTrim(void)
{
    if (keep.p && !keep.used) { free(keep.p); keep.p = NULL; }
}

u8 *picAlloc(size_t n)
{
    if (!keep.on) return malloc(n);
    if (keep.p && !keep.used && n > keep.cap) picTrim();
    if (keep.p) {
        if (keep.used) return malloc(n);
        keep.used = true;
        return keep.p;
    }
    keep.p = malloc(n);
    keep.cap = n;
    keep.used = keep.p != NULL;
    return keep.p;
}

void picFree(u8 *p)
{
    if (p && p == keep.p) keep.used = false;
    else free(p);
}

// Output (ow x h RGB) -> split load on cores
static u8 *runRows(ResampleJob *rj, int ow, int h, int chunk, RangeFn fn)
{
    rj->rgb = picAlloc((size_t)ow * h * 3);
    if (!rj->rgb) return NULL;
    rowsDone = 0;
    parallelFor(h, chunk, fn, rj);
    return rj->rgb;
}

static void to888Rows(int y0, int y1, int slot, void *arg)
{
    const ResampleJob *rj = (const ResampleJob *)arg;
    int w = rj->ew;
    row565(rj->rgb + (size_t)y0 * w * 3, rj->j->left + (size_t)y0 * w, (y1 - y0) * w);
    rowsProgress(y1 - y0, rj->j->h);
}

// convert 565 to RGB8
static u8 *to888(const u16 *src, int w, int h)
{
    PhotoJob j = { .left = (u16 *)src, .h = h };
    ResampleJob rj = { .j = &j, .ew = w };
    return runRows(&rj, w, h, 16, to888Rows);
}

static void stitchRows(int y0, int y1, int slot, void *arg)
{
    const ResampleJob *rj = (const ResampleJob *)arg;
    const PhotoJob *j = rj->j;
    int w = j->w, h = j->h, ow = j->outW, fadeX = rj->fadeX;
    int leftEnd = fadeX < ow ? fadeX : ow;

    for (int y = y0; y < y1; y++) {
        u8 *o = rj->rgb + (size_t)y * ow * 3;
        const u16 *l = j->left + y * w;
        // Left camera only
        row565(o, l, leftEnd);
        o += leftEnd * 3;
        // Feather into the right camera, then right only past the left frame
        s64 u, v;
        rowStart(&rj->xf, leftEnd, y, &u, &v);
        int fadeEnd = w < ow ? w : ow;
        for (int x = leftEnd; x < fadeEnd; x++, o += 3, u += rj->xf.dU, v += rj->xf.dV) {
            u32 R[3];
            bool has = sample565(j->right, w, h, u, v, R);
            u16 p = l[x];
            u32 L0 = E5[p >> 11], L1 = E6[(p >> 5) & 63], L2 = E5[p & 31];
            if (!has) { o[0] = (u8)L0; o[1] = (u8)L1; o[2] = (u8)L2; continue; }
            // left * (1 - a) + right * a, a out of 1024 and right scaled by 2^14: tops out just under 2^32
            u32 a = rj->alpha[x - fadeX], la = (1024 - a) << 14;
            o[0] = (u8)((L0 * la + R[0] * a + (1u << 23)) >> 24);
            o[1] = (u8)((L1 * la + R[1] * a + (1u << 23)) >> 24);
            o[2] = (u8)((L2 * la + R[2] * a + (1u << 23)) >> 24);
        }
        if (fadeEnd < ow) warpRow(o, j->right, w, h, u, v, rj->xf.dU, rj->xf.dV, ow - fadeEnd);
    }
    if (!rj->quiet) rowsProgress(y1 - y0, h);
}


// If dual mode is active, stretch the camera frame
// How can I be sure im here
static bool stitchSetup(ResampleJob *rj)
{
    const PhotoJob *j = rj->j;
    int w = j->w;
    float fadeStart = (float)w - j->feather;
    float invFeather = 1.0f / j->feather;
    invXf(&j->xf, &rj->xf);
    // first column at or past fadeStart
    int fadeX = (int)fadeStart;
    if ((float)fadeX < fadeStart) fadeX++;
    if (fadeX < 0) fadeX = 0;
    if (fadeX > w) fadeX = w;
    u16 *alpha = malloc((size_t)(w - fadeX + 1) * sizeof *alpha);
    if (!alpha) return false;
    for (int x = fadeX; x < w; x++) alpha[x - fadeX] = (u16)((x - fadeStart) * invFeather * 1024.0f + 0.5f);
    rj->fadeX = fadeX;
    rj->alpha = alpha;
    return true;
}

static u8 *stitch(const PhotoJob *j)
{
    ResampleJob rj = { .j = j };
    if (!stitchSetup(&rj)) return NULL;
    u8 *rgb = runRows(&rj, j->outW, j->h, 8, stitchRows);
    free((void *)rj.alpha);
    return rgb;

}

static int fbGap(int w ) 
{
    return (w * 4 + 99) / 198;
}

static void sideBySideFBRows(int y0, int y1, int slot, void *arg)
{
    const ResampleJob *rj = (const ResampleJob *)arg;
    const PhotoJob *j = rj->j;
    int w = j->w, gap = rj->ew - 2 * w;
    for (int y = y0; y < y1; y++) {
        u8 *o = rj->rgb + (size_t)y * rj->ew * 3;
        row565(o, j->left + (size_t)y * w, w);
        // the gap is black
        memset(o + w * 3, 0, (size_t)gap * 3);
        row565(o + (w + gap) * 3, j->right + (size_t)y * w, w);
    }
    rowsProgress(y1 - y0, j->h);
}

// its funny
// For all the progress I've made it feels like theres parts stuck
// I don't know what i'll do tomorrow
static u8 *sideBySideFB(const PhotoJob *j, int *outW)
{
    int w = j->w, h = j->h, gap = fbGap(w), ow = 2 * w + gap;
    ResampleJob rj = { .j = j, .ew = ow };
    *outW = ow;
    return runRows(&rj, ow, h, 16, sideBySideFBRows);
}


// Between anyone who reads this dumpster fire and me for a sec
// Theres plenty of times where I wanted to give up, and I don't mean just now.
// Plenty of things have happened to make me want to give up 
// I have had feelings of suicide down to not many things keeping me going 
// except one thing, getting better
// don't give up. You're going through hell, why stop in it? - Adam


static void sideBySideRows(int y0, int y1, int slot, void *arg)
{
    const ResampleJob *rj = (const ResampleJob *)arg;
    const PhotoJob *j = rj->j;
    int w = j->w, h = j->h, x0 = j->outX0, ew = rj->ew;

    for (int y = y0; y < y1; y++) {
        u8 *oL = rj->rgb + (size_t)y * ew * 6;
        u8 *oR = oL + (size_t)ew * 3;
        row565(oL, j->left + y * w + x0, ew);
        s64 u, v;
        rowStart(&rj->xf, x0, y, &u, &v);
        warpRow(oR, j->right, w, h, u, v, rj->xf.dU, rj->xf.dV, ew);
    }
    if (!rj->quiet) rowsProgress(y1 - y0, h);
}


// Use calibration data to properly display a 3D image
static u8 *sideBySide(const PhotoJob *j)
{
    int h = j->h, ew = j->outW - j->outX0;
    if (ew <= 0) return NULL;
    ResampleJob rj = { .j = j, .ew = ew };
    invXf(&j->xf, &rj.xf);
    return runRows(&rj, ew * 2, h, 8, sideBySideRows);
}

// Crop Cam1 into shared area, then warp cam2 into first 
static u8 *hfrPhoto(const PhotoJob *j)
{
    int ow;
    rowsDone = 0;
    return hfrCompose(j->left, j->left ? NULL : j->right, NULL, NULL, j->w, j->h, &j->xf, j->outX0, j->outW, &ow, &rowsDone, &progPct);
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
    int ok;
    if (j->png) {
        // imgenc
        int len = 0;
        m.data = pngEncode(rgb, w, h, 6, &len);
        ok = m.data != NULL && len > 0;
        m.size = m.cap = ok ? (size_t)len : 0;
        progBytes = (u32)m.size;
    } else {
        // Start near final size to save an extra copy as buffer grows
        size_t guess = (size_t)w * h * 3 / (j->quality > 95 ? 2 : 4) + 4096;
        if ((m.data = malloc(guess))) m.cap = guess;
        ok = jpgEncode(memWrite, &m, w, h, rgb, j->quality);
        // Its row buffers may have been what was in the way, stb needs none
        if (ok && m.fail && m.data) { m.size = 0; m.fail = false; ok = stbi_write_jpg_to_func(memWrite, &m, w, h, 3, rgb, j->quality); }
    }
    saveT[1].encode += msSince(te);
    if (!ok || m.fail) { free(m.data); return false; }
    j->savedBytes += (u32)m.size;
    if (j->ram) {
        u8 *fit = realloc(m.data, m.size);   
        if (fit) m.data = fit;
        return ramStoreAdd(path, m.data, m.size);
    }
    progPhase = PROG_WRITE;
    FILE *f = openSized(path, &saveT[1]);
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
    PhotoJob *j = &job;
    const char *ext = j->png ? "png" : "jpg", *suffix;
    char path[64];
    bool ok = true;
    // SD card: full path. RAM: just a name, RAM_0001.jpg
    const char *pre = j->ram ? "RAM_" : PHOTO_DIR "/POL_";
    u64 t0 = svcGetSystemTick();
    j->rawSaved = false;
    j->savedBytes = 0;
    memset((void *)saveT, 0, sizeof saveT);


    // I came out of a bender holy FUCK AM I FUCKIN JOHN ELSE IF 
    if (j->rgb) {
        // On low light stacks, save directly since most of our work is done already.
        snprintf(path, sizeof path, "%s%04d.%s", pre, j->num, ext);
        ok = writeImage(j, path, j->w, j->h, j->rgb);
        free(j->rgb);
        j->rgb = NULL;
        free(j->raw12);
        j->raw12 = NULL;
    } else for (int part = 0; part < progParts; part++) {
        int w, h;
        progPart = part + 1; progPhase = PROG_PREP; progPct = 0;
        u8 *rgb = photoCompose(part, j->mode, j->fbSide, j->left, j->right, j->w, j->h, &j->xf, j->outX0, j->outW, &w, &h, &suffix);
        snprintf(path, sizeof path, "%s%04d%s.%s", pre, j->num, suffix, ext);
        ok = writeImage(j, path, w, h, rgb) && ok;
        free(rgb);
    }
    free(j->left);
    free(j->right);
    j->left = j->right = NULL;
    j->ms = msSince(t0);
    photoState = ok ? 2 : 3;

    if (j->raw) spareStart();

}


void waitPhotoThread(void)
{
    waitScan();
    threadEnd(&photoThread);
}

static void launchWorker(void)
{
    // Runs on Core2 on N3DS in theory, on O3DS I'll probably move parts of the camera to Core1
    // Split on workers
    photoThread = threadCreate(photoWorker, NULL, 64 * 1024, prioBelow(1), -2, false);
    if (!photoThread) photoWorker(NULL);  

}

// Settings for saves
static void jobSettings(const Settings *s)
{
    job.ram = s->saveRam == SAVE_RAM;
    job.post = s->post;
    job.quality = s->jpgQuality;
    job.raw = s->raw && !job.ram;
}

// Number file, then restart
static void jobGo(int parts, int phase)
{
    job.num = job.ram ? nextRamNum++ : takePhotoNumber();
    progPart = 1; progParts = parts;
    progPhase = phase; progPct = 0; progBytes = 0;
    saveSeq++;
    photoState = 1;
    launchWorker();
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

    jobSettings(s);
    job.raw12 = NULL;
    job.rawEv = 0.0f;
    if (s->shutter) CAMU_PlayShutterSound(SHUTTER_SOUND_TYPE_NORMAL);
    jobGo(photoComposeParts(job.mode, job.fbSide, true), PROG_PREP);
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
    if (st == 2) snprintf(msg, sizeof msg, "Photo: %s_%04d  %lu KB%s  %lu ms", job.ram ? "RAM" : "saved POL",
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
    jobSettings(s);
    if (!job.raw) { free(raw12); raw12 = NULL; }
    job.raw12 = raw12;
    job.rawEv = rawGain > 1.0f ? log2f(rawGain) : 0.0f;
    jobGo(1, PROG_ENCODE);
}

int photoTakeNumber(void) { return takePhotoNumber(); }

int photoComposeParts(int mode, bool fbSide, bool hasRight)
{
    return hasRight && (mode == MODE_ALIGN || (mode == MODE_FB && !fbSide)) ? 2 : 1;
}

// 3D and dual pictures in runs of rows, without ever having all of it in RAM
struct PicRows { PhotoJob j; ResampleJob rj; RangeFn fn; int picW; bool thin; };

// Half the columns, used for half rows
static void halveCols(const u8 *in, u8 *o, int w)
{
    for (int x = 0; x < w; x++, in += 6, o += 3) {
        // 2 pxiels = 6B, the 2nd load starts at 2 to ensure it never goes past them
        u32 a = load32(in), b = load32(in + 2) >> 8;
        a = (a | b) - ((a ^ b) >> 1 & 0x7F7F7F7Fu);
        o[0] = (u8)a; o[1] = (u8)(a >> 8); o[2] = (u8)(a >> 16);
    }
}

PicRows *picRowsBegin(int mode, const u16 *left, const u16 *right, int w, int h, const Affine *xf, int outX0, int outW, int *picW, int *picH, const char **suffix)
{
    if ((mode != MODE_3D && mode != MODE_DUAL) || !left || !right || outW <= outX0 || outW <= 0) return NULL;
    PicRows *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->j = (PhotoJob){ .mode = mode, .w = w, .h = h, .left = (u16 *)left, .right = (u16 *)right, .xf = *xf, .outX0 = outX0, .outW = outW, .feather = 24.0f * w / 640.0f };
    r->rj.j = &r->j;
    r->rj.quiet = true;
    if (mode == MODE_3D) {
        r->rj.ew = outW - outX0;
        invXf(xf, &r->rj.xf);
        r->fn = sideBySideRows;
        r->picW = 2 * r->rj.ew;
    } else {
        if (!stitchSetup(&r->rj)) { free(r); return NULL; }
        r->fn = stitchRows;
        r->picW = outW;
    }
    r->thin = isSquashed(w, h);
    if (r->thin && r->picW > 2 * MAX_CAM_W) { picRowsEnd(r); return NULL; }
    *picW = r->thin ? r->picW / 2 : r->picW; *picH = h; *suffix = mode == MODE_3D ? "_3D" : "";
    return r;
}

void picRowsDraw(const PicRows *r, int y0, int y1, u8 *out)
{
    ResampleJob rj = r->rj;
    if (r->thin) {
        u8 row[2 * MAX_CAM_W * 3];
        for (int y = y0; y < y1; y++, out += r->picW / 2 * 3) {
            rj.rgb = row - (size_t)y * r->picW * 3;
            r->fn(y, y + 1, 0, &rj);
            halveCols(row, out, r->picW / 2);
        }
        return;
    }
    rj.rgb = out - (size_t)y0 * r->picW * 3;   // row y0 goes to out
    r->fn(y0, y1, 0, &rj);
}

void picRowsEnd(PicRows *r)
{
    if (!r) return;
    free((void *)r->rj.alpha);
    free(r);
}

u8 *photoCompose(int part, int mode, bool fbSide, const u16 *left, const u16 *right, int w, int h,
                 const Affine *xf, int outX0, int outW, int *picW, int *picH, const char **suffix)
{
    u8 *rgb = photoComposeRaw(part, mode, fbSide, left, right, w, h, xf, outX0, outW, picW, picH, suffix);
    if (!rgb || !isSquashed(w, h)) return rgb;
    // Fill in the missing rows from the ones around them
    const size_t row = (size_t)*picW * 3;
    u8 *full = realloc(rgb, row * h * 2);
    if (!full) { free(rgb); return NULL; }
    for (int y = h - 1; y >= 0; y--) {
        const u8 *a = full + y * row, *b = y < h - 1 ? full + (2 * y + 2) * row : a;
        u8 *o = full + (2 * y + 1) * row;
        for (size_t x = 0; x < row; x++) o[x] = (u8)((a[x] + b[x] + 1) >> 1);
        if (y) memcpy(full + 2 * y * row, a, row);
    }
    *picH = 2 * h;
    return full;
}

u8 *photoComposeRaw(int part, int mode, bool fbSide, const u16 *left, const u16 *right, int w, int h,
                    const Affine *xf, int outX0, int outW, int *picW, int *picH, const char **suffix)
{
    PhotoJob j = { .mode = mode, .w = w, .h = h, .left = (u16 *)left, .right = (u16 *)right, .xf = *xf, .outX0 = outX0, .outW = outW, .feather = 24.0f * w / 640.0f };
    *picW = w; *picH = h; *suffix = "";
    if (mode == MODE_HFR) {
        *picW = outW - outX0;
        *suffix = "_HFR";
        return hfrPhoto(&j);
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
