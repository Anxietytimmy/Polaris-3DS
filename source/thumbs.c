// Gallery thumbnails, because navigating a UI through a thousand button presses is hell
// Instead of making thumbnails at runtime, we save a cache of previous ones and then write to them whenever a new image is created.

#include <3ds.h>
#include <citro2d.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "settings.h"
#include "photo.h"
#include "ramstore.h"
#include "framerec.h"
#include "gifsave.h"
#include "thumbs.h"
#include "px565.h"
#include "stb_image.h" 

// index.bin is a list of names and slots
// pixels.bin contains the thumbnail data
#define THUMB_BYTES (THUMB_W * THUMB_H * 2)
#define THUMB_DIR PHOTO_DIR "/.thumbs"
#define IDX_PATH THUMB_DIR "/index.bin"
#define PIX_PATH THUMB_DIR "/pixels.bin"
// Amount of thumbnails loaded in memory, will test later with varying sizes
#define KEEP 48
#define KEY_MAX 80
#define NAME_MAX_SD 40
#define TEX_SIZE 256

typedef struct { char name[NAME_MAX_SD]; u32 slot; u32 spare; } IdxEnt;
static FILE *idxF, *pixF;
static IdxEnt *idx;
static int idxN, idxCap;
static u32 pixSlots;
static LightLock fileLock;

// Memory
enum { T_EMPTY, T_QUEUED, T_WORKING, T_READY, T_FAILED };
typedef struct {
    char key[KEY_MAX];
    u16 *pix;
    int state;
    u32 want;
    int pri;
    u32 used;
} Ent;

static Ent ent[KEEP];
static LightLock memLock;
static u32 gen = 1, useClock;
static volatile bool workerBusy, quit;
static LightEvent wake;
static Thread worker;

// Texture
static C3D_Tex tex;
static bool texOk;
static Tex3DS_SubTexture sub[THUMB_PAGE];
static char cellKey[THUMB_PAGE][KEY_MAX];
static int cellState[THUMB_PAGE];
static int pageN;

static bool isStereoName(const char *n) { return strstr(n, "_3D") || strstr(n, "_3d"); }

// Shrinking 

// Fit sw x sh = 64x48 
static void fitSize(int sw, int sh, int *ow, int *oh)
{
    if (sw * THUMB_H >= sh * THUMB_W) { *ow = THUMB_W; *oh = sh * THUMB_W / sw; }
    else { *oh = THUMB_H; *ow = sw * THUMB_H / sh; }
    if (*ow < 1) *ow = 1;
    if (*oh < 1) *oh = 1;
}

// Source column/row where drawing begins, ranges[n] = end
static void spans(int src, int out, int *s)
{
    for (int i = 0; i <= out; i++) s[i] = i * src / out;
    for (int i = 0; i < out; i++) if (s[i + 1] <= s[i]) s[i + 1] = s[i] + 1 <= src ? s[i] + 1 : src;
}

// Divider for a box, the last two are kept since boxes in a row only come in two sizes
typedef struct { u32 area[2], m[2]; } BoxDiv;
static inline u32 boxDiv(BoxDiv *d, u32 area)
{
    if (d->area[0] == area) return d->m[0];
    if (d->area[1] != area) { d->area[1] = area; d->m[1] = recip31(area); }
    u32 a = d->area[0], m = d->m[0];
    d->area[0] = area; d->m[0] = d->m[1];
    d->area[1] = a; d->m[1] = m;
    return d->m[0];
}

// average RGB888 to scale to thumbnail size
// Sums run along whole source rows so memory is read once and in order
static void shrink888(const u8* src, int stride, int sw, int sh, u16 *out)
{
    int ow, oh, xs[THUMB_W + 1], ys[THUMB_H + 1];
    fitSize(sw, sh, &ow, &oh);
    spans(sw, ow, xs);
    spans(sh, oh, ys);
    int ox = (THUMB_W - ow) / 2, oy = (THUMB_H - oh) / 2;
    memset(out, 0, THUMB_BYTES);
    BoxDiv bd = { { 0, 0 }, { 0, 0 } };
    u32 acc[THUMB_W][3];
    for (int y = 0; y < oh; y++) {
        memset(acc, 0, sizeof acc);
        for (int yy = ys[y]; yy < ys[y + 1]; yy++) {
            const u8 *p = src + ((size_t)yy * stride + xs[0]) * 3;
            for (int x = 0; x < ow; x++) {
                u32 r = 0, g = 0, b = 0;
                for (int xx = xs[x]; xx < xs[x + 1]; xx++, p += 3) {
                    r += p[0];
                    g += p[1];
                    b += p[2];
                }
                acc[x][0] += r; acc[x][1] += g; acc[x][2] += b;
            }
        }
        for (int x = 0; x < ow; x++) {
            u32 m = boxDiv(&bd, (u32)((xs[x + 1] - xs[x]) * (ys[y + 1] - ys[y])));
            u32 r = mulDiv(acc[x][0], m), g = mulDiv(acc[x][1], m), b = mulDiv(acc[x][2], m);
            out[(oy + y) * THUMB_W + ox + x] = (u16)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        }
    }
}

// Same but for usual 565 frames
static void shrink565(const u16 *src, int stride, int sw, int sh, u16 *out)
{
    int ow, oh, xs[THUMB_W + 1], ys[THUMB_H + 1];
    fitSize(sw, sh, &ow, &oh);
    spans(sw, ow, xs);
    spans(sh, oh, ys);
    int ox = (THUMB_W - ow) / 2, oy = (THUMB_H - oh) / 2;
    memset(out, 0, THUMB_BYTES);
    BoxDiv bd = { { 0, 0 }, { 0, 0 } };
    u32 acc[THUMB_W][3];
    for (int y = 0; y < oh; y++) {
        memset(acc, 0, sizeof acc);
        for (int yy = ys[y]; yy < ys[y + 1]; yy++) {
            const u16 *p = src + (size_t)yy * stride + xs[0];
            for (int x = 0; x < ow; x++) {
                u32 r = 0, g = 0, b = 0;
                for (int xx = xs[x]; xx < xs[x + 1]; xx++, p++) {
                    r += *p >> 11;
                    g += (*p >> 5) & 63;
                    b += *p & 31;
                }
                acc[x][0] += r; acc[x][1] += g; acc[x][2] += b;
            }
        }
        for (int x = 0; x < ow; x++) {
            u32 m = boxDiv(&bd, (u32)((xs[x + 1] - xs[x]) * (ys[y + 1] - ys[y])));
            out[(oy + y) * THUMB_W + ox + x] = (u16)((mulDiv(acc[x][0], m) << 11) | (mulDiv(acc[x][1], m) << 5) | mulDiv(acc[x][2], m));
        }
    }
}

static void fromRGB(const char *name, const u8 *rgb, int w, int h, u16 *out)
{
    int sw= isStereoName(name) && w >= 2 ? w / 2 : w;
    shrink888(rgb, w, sw, h, out);
}

// HFR thumbnails, crop cam1 
static void thumbHfr(const RecSetup *su, const u16 *L, const u16 *R, u16 *out)
{
    int w = su->w, h = su->h, x0 = su->outX0, ew = su->outW - su->outX0;
    if (ew <= 0 || x0 < 0 || su->outW > w) { shrink565(L ? L : R, w, w, h, out); return; }
    if (L) { shrink565(L + x0, w, ew, h, out); return; }
    int ow, oh;
    fitSize(ew, h, &ow, &oh);
    int k = 4;
    while (k > 1 && (ow * k > ew || oh * k > h)) k--;
    int sw = ow * k, sh = oh * k;
    u8 *pic = malloc((size_t)sw * sh * 3);
    if (!pic) { shrink565(R, w, w, h, out); return; }
    InvXf x;
    invXf(&su->xf, &x);
    double fx = (double)ew / sw, fy = (double)h / sh;
    s64 du = toFix(x.ia * fx), dv = toFix(x.ic * fx);
    u8 *o = pic;
    for (int y = 0; y < sh; y++) {
        // Centre of sub pixels, -> cam 2
        double dx = x0 + 0.5 * fx - 0.5 - x.tx, dy = (y + 0.5) * fy - 0.5 - x.ty;
        s64 u = toFix(x.ia * dx + x.ib * dy), v = toFix(x.ic * dx + x.id * dy);
        for (int i = 0; i < sw; i++, o += 3, u += du, v += dv) {
            u32 c[3];
            if (sample565(R, w, h, u, v, c)) { o[0] = ROUND14(c[0]); o[1] = ROUND14(c[1]); o[2] = ROUND14(c[2]); }
            else o[0] = o[1] = o[2] = 0;
        }
    }
    shrink888(pic, sw, sw, sh, out);
    free(pic);
}

// SD cache
static FILE *openRW(const char *path)
{
    FILE *f = fopen(path, "r+b");
    if (!f) f = fopen(path, "w+b");
    return f;
}

static void cacheOpen(void)
{
    mkdir(PHOTO_DIR, 0777);
    mkdir(THUMB_DIR, 0777);
    pixF = openRW(PIX_PATH);
    idxF = openRW(IDX_PATH);
    if(!pixF || !idxF) {
        if (pixF) fclose(pixF);
        if (idxF) fclose(idxF);
        pixF = idxF = NULL;
        return;
    }
    fseek(pixF, 0, SEEK_END);
    pixSlots = (u32)(ftell(pixF) / THUMB_BYTES);
    fseek(idxF, 0, SEEK_END);
    long n = ftell(idxF) / (long)sizeof(IdxEnt);
    idxCap = (int)n + 64;
    idx = malloc((size_t)idxCap * sizeof(IdxEnt));
    if (!idx) {
        // If an index is not present, drop cache, we would overwrite otherwise
        fclose(pixF);
        fclose(idxF);
        pixF = idxF = NULL;
        idxCap = 0;
        return;
    }
    fseek(idxF, 0, SEEK_SET);
    n = (long)fread(idx, sizeof(IdxEnt), (size_t)n, idxF);
    // Keep entries until a corrupt one is reached
    // by then, overwrite
    int i = 0;
    while (i < n && idx[i].slot < pixSlots && memchr(idx[i].name, 0, NAME_MAX_SD)) i++;
    idxN = i;
}

static int idxFind(const char *name)
{
    for (int i = idxN - 1; i >= 0; i--)
        if (!strncmp(idx[i].name, name, NAME_MAX_SD)) return i;
    return -1;
}

// Read cache, lock and unlock access
static bool cacheRead(const char *name, u16 *out)
{
    bool ok = false;
    LightLock_Lock(&fileLock);
    int i = pixF ? idxFind(name) : -1;
    if (i >= 0 && fseek(pixF, (long)idx[i].slot * THUMB_BYTES, SEEK_SET) == 0)
        ok = fread(out, 1, THUMB_BYTES, pixF) == THUMB_BYTES;
    LightLock_Unlock(&fileLock);
    return ok;
}

// Write caches
static void cacheWrite(const char *name, const u16 *pix)
{
    if (strlen(name) >= NAME_MAX_SD) return;
    LightLock_Lock(&fileLock);
    if (pixF && idxF && idxN >= idxCap) {
        IdxEnt *p = realloc(idx, (size_t)(idxCap + 256) * sizeof *p);
        if (p) {
            idx = p;
            idxCap += 256;
        }
    }
    if (pixF && idxF && idxN < idxCap) {
        IdxEnt e;
        memset(&e, 0, sizeof e);
        strcpy(e.name, name);
        e.slot = pixSlots;
        // write image data first
        bool ok = fseek(pixF, (long)pixSlots * THUMB_BYTES, SEEK_SET) == 0 && fwrite(pix, 1, THUMB_BYTES, pixF) == THUMB_BYTES && fflush(pixF) == 0;
        if (ok) ok = fseek(idxF, (long)idxN * (long)sizeof e, SEEK_SET) == 0 && fwrite(&e, sizeof e, 1, idxF) == 1 && fflush(idxF) == 0;
        if (ok) {
            idx[idxN++] = e;
            pixSlots++;
        }
    }
    LightLock_Unlock(&fileLock);
}

void thumbsAddRGB(const char *name, const u8 *rgb, int w, int h)
{
    if (!rgb || w <= 0 || h <= 0) return;
    u16 *pix = malloc(THUMB_BYTES);
    if (!pix) return;
    fromRGB(name, rgb, w, h, pix);
    cacheWrite(name, pix);
    free(pix);
}

// Thumbnail creation

static bool makeThumb(const char *key, u16 *out)
{
    if (!strncmp(key, "rec:", 4)) {
        const RecSetup *su = recSetup();
        int i = atoi(key + 4);
        const u16 *L = recLeft(i), *R = recRight(i);
        if ( !L || su->w <=0 || su->h <= 0) return false;
         bool hfr = su->mode == MODE_HFR;
        // Warp frames
        if (hfr && recCam(i)) { R = L; L = NULL; }
        if (hfr) { thumbHfr(su, L, R, out); return true; }
        // Share the same layout as the gallery for modes which use 2 cameras
        // Every feeling that I get
        if (R && su->mode != MODE_3D) {
            int pw, ph;
            const char *suffix;
            int mode = su->mode == MODE_DUAL ? MODE_DUAL : MODE_FB;
            u8 *pic = photoCompose(0, mode, true, L, R, su->w, su->h, &su->xf, su->outX0, su->outW, &pw, &ph, &suffix);
            if (pic) {
                shrink888(pic, pw, pw, ph, out);
                free(pic);
                return true;
            }
        }
        shrink565(L ? L : R, su->w, su->w, su->h, out);
        return true;
    }

    int w, h, comp;
    u8 *rgb;
    if (!strncmp(key, "ram:", 4)) {
        const RamPhoto *rp = ramStoreFind(key + 4);
        if (!rp) return false;
        rgb = stbi_load_from_memory(rp->data, (int)rp->size, &w, &h, &comp, 3);
        if (!rgb) return false;
        fromRGB(key + 4, rgb, w, h, out);
        stbi_image_free(rgb);
        return true;
    }
    if (cacheRead(key, out)) return true;
    char path[96];
    snprintf(path, sizeof path, PHOTO_DIR "/%s", key);
    rgb = stbi_load(path, &w, &h, &comp, 3);
    if (!rgb) return false;
    fromRGB(key, rgb, w, h, out);
    stbi_image_free(rgb);
    cacheWrite(key, out);
    return true;
}

static void workerFn(void *arg)
{
    (void)arg;
    while (!quit) {
        // if a gif is being saved then give it extra time and memory
        if (gifBusy()) {
            svcSleepThread(50 * 1000000LL);
            continue;
        }
        LightLock_Lock(&memLock);
        Ent *job = NULL;
        for (int i = 0; i < KEEP; i++) {
            Ent *e = &ent[i];
            if (e->state != T_QUEUED) continue;
            if (!job || e->want > job->want || (e->want == job->want && e->pri < job->pri)) job = e;
        }
        if (!job) {
            LightLock_Unlock(&memLock);
            LightEvent_WaitTimeout(&wake, 200 * 1000000LL);
            continue;
        }
        char key[KEY_MAX];
        memcpy(key, job->key, KEY_MAX);
        job->state = T_WORKING;
        workerBusy = true;
        LightLock_Unlock(&memLock);

        u16 *pix = malloc(THUMB_BYTES);
        bool ok = pix && makeThumb(key, pix);

        LightLock_Lock(&memLock);
        // Make sure to keep currently working entries
        if (ok) {
            job->pix = pix;
            job->state = T_READY;
        }
        else {
            free(pix);
            job->state = T_FAILED;
        }
        workerBusy = false;
        LightLock_Unlock(&memLock);
    }
}

void thumbsInit(void)
{
    LightLock_Init(&fileLock);
    LightLock_Init(&memLock);
    LightEvent_Init(&wake, RESET_ONESHOT);
    cacheOpen();
    texOk = C3D_TexInit(&tex, TEX_SIZE, TEX_SIZE, GPU_RGB565);
    if (texOk) {
        C3D_TexSetFilter(&tex, GPU_LINEAR, GPU_LINEAR);
        memset(tex.data, 0, tex.size);
        C3D_TexFlush(&tex);
    }
    for (int i = 0; i < THUMB_PAGE; i++) {
        int cx = i % THUMB_COLS, cy = i / THUMB_COLS;
        sub[i].width = THUMB_W;
        sub[i].height = THUMB_H;
        sub[i].left = (float)(cx * THUMB_W) / TEX_SIZE;
        sub[i].right = (float)((cx + 1) * THUMB_W) / TEX_SIZE;
        sub[i].top = 1.0f - (float)(cy * THUMB_H) / TEX_SIZE;
        sub[i].bottom = 1.0f - (float)((cy + 1) * THUMB_H) / TEX_SIZE;
    }
    // C1 on O3DS, C3 on N3DS
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    prio = prio + 2 > 0x3F ? 0x3F : prio + 2;
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    // 64KB
    worker = threadCreate(workerFn, NULL, 64 * 1024, prio, n3ds ? 3 : 1, false);
    if (!worker) worker = threadCreate(workerFn, NULL, 64 * 1024, prio, -2, false);
}

void thumbsExit(void)
{
    quit = true;
    LightEvent_Signal(&wake);
    if (worker) {
        threadJoin(worker, U64_MAX);
        threadFree(worker);
        worker = NULL;
    }
    for (int i = 0; i < KEEP; i++) {
        free(ent[i].pix);
        memset(&ent[i], 0, sizeof ent[i]);
    }
    if (pixF) fclose(pixF);
    if (idxF) fclose(idxF);
    pixF = idxF = NULL;
    free(idx);
    idx = NULL;
    idxN = idxCap = 0;
    if (texOk) C3D_TexDelete(&tex);
    texOk = false;
}

// page

static Ent *findEnt(const char *key)
{
    for (int i = 0; i < KEEP; i++)
        if (ent[i].state != T_EMPTY && !strcmp(ent[i].key, key)) return &ent[i];
    return NULL;
}

// Free entry or oldest shown not on page/being made
static Ent *takeEnt(void)
{
    Ent *best = NULL;
    for (int i = 0; i < KEEP; i++) {
        Ent *e = &ent[i];
        if (e->state == T_EMPTY) return e;
        if (e->state == T_WORKING || e->used == useClock) continue;
        if (!best || e->used < best->used) best = e;
    }
    if (best) {
        free(best->pix); 
        best->pix = NULL;
        best->state = T_EMPTY;
    }
    return best;
}

// 8x8 tiles in Z order
static void swizzle(const u16 *pix, int cell)
{
    u16 *dst = (u16 *)tex.data;
    int x0 = (cell % THUMB_COLS) * THUMB_W, y0 = (cell / THUMB_COLS) * THUMB_H;
    for (int y = 0; y < THUMB_H; y++) {
        int Y = y0 + y;
        for (int x = 0; x < THUMB_W; x++) {
            int X = x0 + x;
            u32 tile = (u32)((Y >> 3) * (TEX_SIZE >> 3) + (X >> 3));
            u32 m = (X & 1) | ((Y & 1) << 1) | ((X & 2) << 1) | ((Y & 2) << 2) | ((X & 4) << 2) | ((Y & 4) << 3);
            dst[(tile << 6) + m] = pix[y * THUMB_W + x];
        }
    }
}

bool thumbsPage(const char *const *keys, int n)
{
    if (n > THUMB_PAGE) n = THUMB_PAGE;
    if (n < 0) n = 0;
    bool redraw = false, queued = false, flush = false;
    LightLock_Lock(&memLock);
    bool same = n == pageN;
    for (int i = 0; same && i < n; i++) same = !strncmp(cellKey[i], keys[i], KEY_MAX -1);
    if (!same) {
        gen++;
        for (int i = 0; i < THUMB_PAGE; i++) {
            cellState[i] = 0;
            if (i < n) snprintf(cellKey[i], KEY_MAX, "%s", keys[i]);
            else cellKey[i][0] = '\0';
        }
        pageN = n;
        redraw = true;
    }
    useClock++;
    // Mark what we've finished so we dont drop current or past ones
    Ent *have[THUMB_PAGE];
    for (int i = 0; i < n; i++) 
        if ((have[i] = findEnt(cellKey[i])) != NULL) have[i]->used = useClock;
    for (int i = 0; i < n; i++) {
        Ent *e = have[i];
        if (!e && (e = takeEnt()) != NULL) {
            memcpy(e->key, cellKey[i], KEY_MAX);
            e->state = T_QUEUED;
        }
        if (!e) continue;
        e->used = useClock;
        if (e->state == T_QUEUED) {
            e->want = gen;
            e->pri = i;
            queued = true;
        }
        int st = e->state == T_READY ? 1 : e->state == T_FAILED ? 2 : 0;
        if (st != cellState[i]) {
            if (st == 1 && texOk) {
                swizzle(e->pix, i);
                flush = true;
            }
            cellState[i] = st;
            redraw = true;
        }
    }
    LightLock_Unlock(&memLock);
    if (flush) C3D_TexFlush(&tex);
    if (queued) LightEvent_Signal(&wake);
    return redraw;
}

int thumbsCellState(int cell)
{
    return cell >= 0 && cell < pageN ? cellState[cell] : 0;
}

bool thumbsCellImage(int cell, C2D_Image *img)
{
    if (!texOk || thumbsCellState(cell) != 1) return false;
    img->tex = &tex;
    img->subtex = &sub[cell];
    return true;
}

void thumbsDropRam(void)
{
    LightLock_Lock(&memLock);
    for (int i = 0; i < KEEP; i++) {
        Ent *e = &ent[i];
        if (e->state == T_EMPTY || e->state == T_WORKING) continue;
        if (strncmp(e->key, "ram:", 4) && strncmp(e->key, "rec:", 4)) continue;
        free(e->pix);
        memset(e, 0, sizeof *e);
    }
    // Clear textures when switching
    pageN = -1;
    LightLock_Unlock(&memLock);
}

void thumbsIdle(void)
{
    LightLock_Lock(&memLock);
    for (int i = 0; i < KEEP; i++)
        if (ent[i].state == T_QUEUED) ent[i].state = T_EMPTY;
    LightLock_Unlock(&memLock);
    while (workerBusy) svcSleepThread(1000000LL);

}
