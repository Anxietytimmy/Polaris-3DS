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

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_THREAD_LOCALS
#include "stb_image.h"

#define MAX_PHOTOS 1000

static char **galFiles = NULL;   
static int galCount = 0, galIdx = 0;
static int vImgW = 0, vImgH = 0; 
static int galOrigW = 0, galOrigH = 0, galShrink = 1;
static long galBytes = 0;
static char galErr[40] = "";
static bool galStereo = false;
static bool galGif = false;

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
typedef struct { int x0, y0, x1, y1; } Rect;

typedef struct { u16 *pic[2]; u64 at; Rect dirty; volatile bool ready; } AnimSlot;   // at: when to show it (osGetTime)
static struct {
    FILE *f;
    char *vbuf;
    long dataStart;            // first block after the header, to loop back to
    int w, h;                  // GIF size
    int ow, oh, shrink;        // shown size, per eye
    int stride;                // slot picture row length
    bool linear;               // slot in linear memory
    bool stereo;
    u16 gpal[256], lpal[256];  // colour tables as 565
    bool hasGpal;
    u16 *canvas;               // the picture so far, w x h
    u16 *saved;                // under a "restore previous" frame
    u8 *idx;                   // one frame's palette indices
    u8 *data;                  // one frame's compressed data
    size_t dataCap;
    int delay, transp, dispose;     // from the frame's control block
    Rect fr;                        // last frame's rectangle
    int frDispose;                  // and what to do with it before the next one
    int frameDelay;                 // how long it stays, ms
    int frames;                     // frames this pass
    AnimSlot slot[2];
    int show;                  // slot shown next
    u64 due;                   // when the 2nd frame is due
    Thread thread;
    volatile bool stop;
    bool playing;
    char err[32];
    // Stats for framerate vs gif rate, dec time
    volatile u32 rdTicks, lzwTicks, drawTicks, decCount, delaySum;
    u32 upTicks, shownN;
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

// Canvas changes
static void markDirty(Rect r) { rectAdd(&anim.slot[0].dirty, r); rectAdd(&anim.slot[1].dirty, r); }

static void animClose(void)
{
    if (anim.thread) {
        anim.stop = true;
        threadJoin(anim.thread, U64_MAX);
        threadFree(anim.thread);
    }
    if (anim.f) fclose(anim.f);
    free(anim.vbuf);
    free(anim.canvas); free(anim.saved); free(anim.idx); free(anim.data);
    for (int s = 0; s < 2; s++) 
        for (int e = 0; e < 2; e++) {
        if (anim.linear) linearFree(anim.slot[s].pic[e]);
        else free(anim.slot[s].pic[e]);
    }
    memset(&anim, 0, sizeof anim);
}

static bool readPal(u16 *pal, int n)
{
    u8 c[3];
    for (int i = 0; i < n; i++) {
        if (fread(c, 1, 3, anim.f) != 3) return false;
        pal[i] = to565(c);
    }
    return true;
}

static void skipBlocks(void)
{
    int n;
    while ((n = fgetc(anim.f)) > 0) fseek(anim.f, n, SEEK_CUR);
}

// Use 8 byte entries
// LZW, keep 4B of string so noisy GIFs come out as 4B copy
// Out needs 4 spare bytes past n

typedef struct { u32 head, link; } LzwEnt; 

static int lzwDecode(const u8 *d, size_t dn, int minSize, u8 *out, int n)
{
    static LzwEnt ent[4096];
    if (minSize < 2 || minSize > 8) return 0;
    int clear = 1 << minSize, eoi = clear + 1;
    for (int i = 0; i < clear; i++) { ent[i].head = (u32)i; ent[i].link = ((u32)i << 12) | (1u << 20); }
    int size = minSize + 1, mask = (1 << size) - 1, next = clear + 2, prev = -1, pos = 0;
    u32 acc = 0;
    int nb = 0;
    size_t p = 0;
    while (pos < n) {
        while (nb < size) {
            if (p >= dn) return pos;
            acc |= (u32)d[p++] << nb;
            nb += 8;
        }
        int code = (int)(acc & (u32)mask);
        acc >>= size;
        nb -= size;
        if (code == clear) { size = minSize + 1; mask = (1 << size) - 1; next = clear + 2; prev = -1; continue; }
        if (code == eoi) break;
        if (prev < 0) {
            if (code >= clear) break;
            out[pos++] = (u8)code;
            prev = code;
            continue;
        }
        if (code > next || (code == next && next >= 4096)) break;   // corrupt
        // New entry gets last string plus 1st byte of current.
        if (next < 4096) {
            LzwEnt pe = ent[prev];
            u32 pl = pe.link >> 20, first = code < next ? (ent[code].head & 0xFF) : (pe.head & 0xFF);
            ent[next].head = pl < 4 ? pe.head | (first << (8 * pl)) : pe.head;
            ent[next].link = (u32)prev | (first << 12) | ((pl + 1) << 20);
            next++;
            if (next > mask && size < 12) { size++; mask = (1 << size) - 1; }
        }
        LzwEnt e = ent[code];
        int L = (int)(e.link >> 20);
        if (pos + L <= n) {   // cover 4 by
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
        prev = code;
    }
    return pos < n ? pos : n;
}


// Before the next frame arrives, undo the last one if rewquired.

static void applyDisposal(void)
{
    Rect r = anim.fr;
    if (r.x1 <= r.x0 || (anim.frDispose != 2 && anim.frDispose != 3)) return;
    int rw = r.x1 - r.x0;
    for (int y = r.y0; y < r.y1; y++) {
        u16 *dst = anim.canvas + (size_t)y * anim.w + r.x0;
        if (anim.frDispose == 3 && anim.saved) memcpy(dst, anim.saved + (size_t)(y - r.y0) * rw, (size_t)rw * 2);
        else memset(dst, 0, (size_t)rw * 2);   // "background": black
    }
    markDirty(r);
}

// Decode.
static int animDecode(void)
{
    FILE *f = anim.f;
    applyDisposal();
    anim.fr.x1 = 0;
    for (;;) {
        int tag = fgetc(f);
        if (tag == 0x21) {
            int label = fgetc(f);
            if (label == 0xF9) {
                u8 b[6];
                if (fread(b, 1, 6, f) != 6 || b[0] != 4) return 0;
                anim.dispose = (b[1] >> 2) & 7;
                anim.delay = (b[2] | (b[3] << 8)) * 10;
                anim.transp = (b[1] & 1) ? b[4] : -1;
                if (b[5]) { fseek(f, b[5], SEEK_CUR); skipBlocks(); }
            } else {
                skipBlocks();
            }
            continue;
        }
        if (tag == 0x2C) {
            u8 b[9];
            if (fread(b, 1, 9, f) != 9) return 0;
            int x = b[0] | (b[1] << 8), y = b[2] | (b[3] << 8), w = b[4] | (b[5] << 8), h = b[6] | (b[7] << 8);
            const u16 *pal = anim.gpal;
            if (b[8] & 0x80) {
                if (!readPal(anim.lpal, 2 << (b[8] & 7))) return 0;
                pal = anim.lpal;
            } else if (!anim.hasGpal) {
                return 0;
            }
            bool interlaced = b[8] & 0x40;
            int minSize = fgetc(f);
            // Gather the data blocks
            u64 t0 = svcGetSystemTick();
            size_t dn = 0;
            int n;
            while ((n = fgetc(f)) > 0) {
                if (dn + 255 > anim.dataCap) {
                    size_t cap = anim.dataCap ? anim.dataCap * 2 : 64 * 1024;
                    u8 *p = realloc(anim.data, cap);
                    if (!p) return 0;
                    anim.data = p; anim.dataCap = cap;
                }
                if (fread(anim.data + dn, 1, (size_t)n, f) != (size_t)n) return 0;
                dn += (size_t)n;
            }
            // Clip to the picture
            if (x >= anim.w || y >= anim.h || w <= 0 || h <= 0) { w = h = 0; }
            int cw = x + w > anim.w ? anim.w - x : w, ch = y + h > anim.h ? anim.h - y : h;
            u64 t1 = svcGetSystemTick();
            int got = w && h ? lzwDecode(anim.data, dn, minSize, anim.idx, w * h) : 0;
            u64 t2 = svcGetSystemTick();
            anim.rdTicks += (u32)(t1 - t0);
            anim.lzwTicks += (u32)(t2 - t1);
            Rect r = { x, y, x + cw, y + ch };
            if (anim.dispose == 3 && cw > 0 && ch > 0) {
                if (!anim.saved) anim.saved = malloc((size_t)anim.w * anim.h * 2);
                if (anim.saved)
                    for (int yy = 0; yy < ch; yy++)
                        memcpy(anim.saved + (size_t)yy * cw, anim.canvas + (size_t)(y + yy) * anim.w + x, (size_t)cw * 2);
            }
            // skip unchanged pixels
            int tr = anim.transp, row = 0, pass = 0, step = interlaced ? 8 : 1, yy = 0;
            for (; row < h; row++) {
                if (yy < ch && row * w < got) {
                    const u8 *src = anim.idx + (size_t)row * w;
                    u16 *dst = anim.canvas + (size_t)(y + yy) * anim.w + x;
                    int lim = got - row * w < cw ? got - row * w : cw;
                    for (int i = 0; i < lim; i++) {
                        int c = src[i];
                        if (c != tr) dst[i] = pal[c];
                    }
                }
                yy += step;
                while (interlaced && yy >= h && pass < 3) {
                    pass++;
                    yy = pass == 1 ? 4 : pass == 2 ? 2 : 1;
                    step = pass == 1 ? 8 : pass == 2 ? 4 : 2;
                }
            }
            anim.drawTicks += (u32)(svcGetSystemTick() - t2);
            markDirty(r);
            anim.fr = r;
            anim.frDispose = anim.dispose;
            anim.frameDelay = anim.delay >= 20 ? anim.delay : 100;   
            anim.dispose = 0; anim.delay = 0; anim.transp = -1;     
            anim.frames++;
            return 1;
        }
        if (tag == 0x3B || tag == EOF) {
            if (anim.frames <= 1) return -1;
            // Loop
            if (fseek(f, anim.dataStart, SEEK_SET) != 0) return 0;
            memset(anim.canvas, 0, (size_t)anim.w * anim.h * 2);
            markDirty((Rect){ 0, 0, anim.w, anim.h });
            anim.frDispose = 0;
            anim.frames = 0;
            continue;
        }
        return 0;
    }
}

// Scale and copy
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
        if (f == 2) {   
            for (int y = oy0; y < oy1; y++) {
                const u16 *a = anim.canvas + (size_t)(y * 2) * anim.w + ex, *b = a + anim.w;
                u16 *o = pic + (size_t)y * anim.stride;
                for (int x = ox0; x < ox1; x++) {
                    u16 p0 = a[2 * x], p1 = a[2 * x + 1], p2 = b[2 * x], p3 = b[2 * x + 1];
                    u32 r = (u32)(p0 >> 11) + (p1 >> 11) + (p2 >> 11) + (p3 >> 11);
                    u32 g = (u32)((p0 >> 5) & 63) + ((p1 >> 5) & 63) + ((p2 >> 5) & 63) + ((p3 >> 5) & 63);
                    u32 bl = (u32)(p0 & 31) + (p1 & 31) + (p2 & 31) + (p3 & 31);
                    o[x] = (u16)((((r + 2) >> 2) << 11) | (((g + 2) >> 2) << 5) | ((bl + 2) >> 2));
                }
            }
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

// Copy decodes to VRAM
static void animUpload(AnimSlot *sl)
{
    for (int e = anim.stereo ? 1 : 0; e >= 0; e--) {
        if (anim.linear) renderUploadPictureLinear(sl->pic[e], anim.stride, anim.oh, e);
        else renderUploadPicture(sl->pic[e], anim.stride, anim.oh, e);
    }
}


static void animThreadFn(void *arg)
{
    (void)arg;
    int k = 0;
    // when a decoded frame should appear
    u64 at = anim.due;   
    u64 lastShown = osGetTime();
    while (!anim.stop) {
        AnimSlot *sl = &anim.slot[k];
        // Wait for both frames 
        if (sl->ready) { svcSleepThread(2000000LL); continue; }   
        if (animDecode() <= 0) break;
        int dl = anim.frameDelay;
        anim.decCount++;
        anim.delaySum += (u32)dl;
        u64 now = osGetTime();
        // If we are running slow, then keep showing the previous frame but minimum show a new frame in 200ms
        // If dec is slower than 200ms, then playback slower to compensate.
        if (now >= at + (u64)dl && now - lastShown < 200) { at += (u64)dl; continue; }
        if (now > at + 1000) at = now;
        lastShown = now;
        u64 t0 = svcGetSystemTick();
        copyToSlot(sl);
        anim.drawTicks += (u32)(svcGetSystemTick() - t0);
        sl->at = at;
        at += (u64)dl;
        // Sync, also ensure that image is in memory.
        __sync_synchronize();  
        sl->ready = true;
        k ^= 1;
    }

}

// Open a gif, display the first frame, then decode the rest
static bool animOpen(const char *path, bool stereo, bool play)
{
    animClose();
    snprintf(anim.err, sizeof anim.err, "not a GIF");
    anim.f = fopen(path, "rb");
    if (!anim.f) { snprintf(anim.err, sizeof anim.err, "can't open file"); return false; }
    anim.vbuf = malloc(64 * 1024);
    if (anim.vbuf) setvbuf(anim.f, anim.vbuf, _IOFBF, 64 * 1024);
    u8 hd[13];
    if (fread(hd, 1, 13, anim.f) != 13 || memcmp(hd, "GIF8", 4)) return false;
    anim.w = hd[6] | (hd[7] << 8);
    anim.h = hd[8] | (hd[9] << 8);
    if (anim.w <= 0 || anim.h <= 0) return false;
    anim.hasGpal = hd[10] & 0x80;
    if (anim.hasGpal && !readPal(anim.gpal, 2 << (hd[10] & 7))) return false;
    anim.dataStart = ftell(anim.f);
    anim.transp = -1;

    anim.stereo = stereo && anim.w >= 2;
    int ew = anim.stereo ? anim.w / 2 : anim.w, f = 1;
    while ((ew / f) > TEX_W || (anim.h / f) > TEX_H) f++;
    anim.shrink = f; anim.ow = ew / f; anim.oh = anim.h / f;
    snprintf(anim.err, sizeof anim.err, "out of memory");
    anim.canvas = calloc((size_t)anim.w * anim.h, 2);
    // Alloc 4 bytes for dec
    anim.idx = malloc((size_t)anim.w * anim.h + 4);  
    if (!anim.canvas || !anim.idx) return false;
    anim.stride = (anim.ow + 7) & ~7;
    size_t bytes = (size_t)anim.stride * anim.oh * 2;
    int eyes = anim.stereo ? 2 : 1;
    // Linear memory if there's room (the GPU can read it), else the normal heap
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

    // First frame right away, through slot 0
    snprintf(anim.err, sizeof anim.err, "corrupt GIF");
    if (animDecode() != 1) return false;
    AnimSlot *sl = &anim.slot[0];
    copyToSlot(sl);
    animUpload(sl);
    anim.due = osGetTime() + (u64)anim.frameDelay;
    anim.statT0 = osGetTime();
    if (!play) return true;

    // Decode ahead, use C2 on N3DS
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (prio < 0x3F) prio++;
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    if (n3ds) anim.thread = threadCreate(animThreadFn, NULL, 32 * 1024, prio, 2, false);
    if (!anim.thread) anim.thread = threadCreate(animThreadFn, NULL, 32 * 1024, prio, -2, false);
    anim.playing = anim.thread != NULL;
    return true;

}

bool galleryTick(void)
{
    if (!anim.playing) return false;
    u64 now = osGetTime();
    AnimSlot *sl = &anim.slot[anim.show];
    if (sl->ready && now >= sl->at) {
        __sync_synchronize();
        u64 t0 = svcGetSystemTick();
        animUpload(sl);
        anim.upTicks += (u32)(svcGetSystemTick() - t0);
        anim.shownN++;
        sl->ready = false;
        anim.show ^= 1;
    }
    if (now - anim.statT0 < 1000) return false;
    u32 el = (u32)(now - anim.statT0), dc = anim.decCount, ds = anim.delaySum, sn = anim.shownN;
    anim.statFps = (int)((sn * 1000 + el / 2) / el);
    anim.statTarget = ds ? (int)((dc * 1000 + ds / 2) / ds) : 0;
    anim.statRd = dc ? (int)(anim.rdTicks / dc / CPU_TICKS_PER_MSEC + 0.5) : 0;
    anim.statLzw = dc ? (int)(anim.lzwTicks / dc / CPU_TICKS_PER_MSEC + 0.5) : 0;
    anim.statDraw = dc ? (int)(anim.drawTicks / dc / CPU_TICKS_PER_MSEC + 0.5) : 0;
    anim.statUp = sn ? (int)(anim.upTicks / sn / CPU_TICKS_PER_MSEC + 0.5) : 0;
    anim.rdTicks = anim.lzwTicks = anim.drawTicks = anim.upTicks = 0;
    anim.decCount = 0; anim.shownN = 0; anim.delaySum = 0;
    anim.statT0 = now;
    return true;

}


void galleryClose(void) { animClose(); }

// Free slots
void galleryFree(void)
{
    animClose();
    for (int i = 0; i < galCount; i++) free(galFiles[i]);
    free(galFiles);
    galFiles = NULL;
    galCount = 0;
}

#define RAM_PREFIX "ram:"
static bool isRam(const char *n) { return !strncmp(n, RAM_PREFIX, 4); }

#define REC_PREFIX "rec:"
static bool isRec(const char *n) { return !strncmp(n, REC_PREFIX, 4); }



static void galleryScan(void)
{
    galleryFree();
    galFiles = malloc(MAX_PHOTOS * sizeof(char *));
    if (!galFiles) return;
    DIR *d = opendir(PHOTO_DIR);
    if (d) {
        struct dirent *e;
        while (galCount < MAX_PHOTOS && (e = readdir(d)) != NULL)
            if (isImageName(e->d_name)) galFiles[galCount++] = strdup(e->d_name);
        closedir(d);
        if (galCount > 1) qsort(galFiles, galCount, sizeof(char *), cmpName);
    }
    for (int i = 0; i < ramStoreCount() && galCount < MAX_PHOTOS; i++) {
        char n[40];
        snprintf(n, sizeof n, RAM_PREFIX "%s", ramStoreGet(i)->name);
        galFiles[galCount++] = strdup(n);
    }
    for (int i = 0; i < recCount() && galCount < MAX_PHOTOS; i++) {
        char n[16];
        snprintf(n, sizeof n, REC_PREFIX "%04d", i);
        galFiles[galCount++] = strdup(n);
    }

}

// Converts picture data to textures
// rgb = scrW width, uploads W x H region at column X0
static void uploadPicture(const u8 *rgb, int scrW, int x0, int w, int h, int eye)
{
    int f = 1;
    while ((w / f) > TEX_W || (h / f) > TEX_H) f++;
    int ow = w / f, oh = h / f;
    u16 *pic = malloc((size_t)ow * oh * 2);
    if (!pic) { snprintf(galErr, sizeof galErr, "Out of memory"); return; }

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
    renderUploadPicture(pic, ow, oh, eye);   // main.c does the GPU part
    free(pic);
    vImgW = ow; 
    vImgH = oh; 
    galShrink = f;
}

void galleryInfoText(char *out, size_t n)
{
    size_t len = 0;
    out[0] = '\0';
    #define ADD(...) do { if (len < n) len += snprintf(out + len, n - len, __VA_ARGS__); } while (0)
    if (galCount == 0) {
        ADD("No photos in %s yet.\n", PHOTO_DIR);
    } else {
        ADD("Photo %d / %d\n", galIdx + 1, galCount);
        if (isRec(galFiles[galIdx]))      ADD("Recorded frame %d / %d  (in RAM)\n", atoi(galFiles[galIdx] + 4) + 1, recCount());
        else if (isRam(galFiles[galIdx])) ADD("%.30s  (in RAM)\n", galFiles[galIdx] + 4);
        else ADD("%.38s\n", galFiles[galIdx]);
        if (galErr[0]) {
            ADD("%s\n", galErr);
        } else {
            if (galStereo) ADD("%d x %d x2 (3D)   %ld KB\n", galOrigW / 2, galOrigH, (galBytes + 1023) / 1024);
            else ADD("%d x %d   %ld KB\n", galOrigW, galOrigH, (galBytes + 1023) / 1024);
            if (galShrink > 1) ADD("Shown at 1/%d size\n", galShrink);
            if (galGif) {
                if (!anim.playing) ADD("GIF (paused while a GIF saves)\n");
                else if (anim.statFps) ADD("GIF %d/%dfps rd %d lzw %d drw %d up %d ms\n", anim.statFps, anim.statTarget,
                                           anim.statRd, anim.statLzw, anim.statDraw, anim.statUp);
                else ADD("GIF\n");
            }
            if (isRec(galFiles[galIdx])) ADD("Y: save all %d frames to SD\nA: save as animated GIF\n", recCount());

        }
    }
    #undef ADD
}


static void galleryLoad(int idx)
{
    animClose();
    galErr[0] = '\0';
    vImgW = vImgH = 0;
    galStereo = false;
    galGif = false;
    if (galCount == 0) return;
    int w, h, comp;
    u8 *rgb;
    if (isRec(galFiles[idx])) {
        // Raw RGB565
        int i = atoi(galFiles[idx] + 4);
        const RecSetup *su = recSetup();
        const u16 *L = recLeft(i), *R = recRight(i);
        if (!L) { snprintf(galErr, sizeof galErr, "No longer in RAM"); return; }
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
    if (isGifName(galFiles[idx])) {
        char path[96];
        snprintf(path, sizeof path, PHOTO_DIR "/%s", galFiles[idx]);
        struct stat st;
        galBytes = (stat(path, &st) == 0) ? (long)st.st_size : 0;
        bool stereo = strstr(galFiles[idx], "_3D") || strstr(galFiles[idx], "_3d");
        // Saving a GIF needs the free RAM, so only show the first frame meanwhile
        if (!animOpen(path, stereo, !gifBusy())) {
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
    if (isRam(galFiles[idx])) {
        // Decode straight from the copy in memory
        const RamPhoto *rp = ramStoreFind(galFiles[idx] + 4);
        if (!rp) { snprintf(galErr, sizeof galErr, "No longer in RAM"); return; }
        galBytes = (long)rp->size;
        rgb = stbi_load_from_memory(rp->data, (int)rp->size, &w, &h, &comp, 3);
    } else {
        char path[96];
        snprintf(path, sizeof path, PHOTO_DIR "/%s", galFiles[idx]);
        struct stat st;
        galBytes = (stat(path, &st) == 0) ? (long)st.st_size : 0;
        rgb = stbi_load(path, &w, &h, &comp, 3);
    }
    if (!rgb) {
        snprintf(galErr, sizeof galErr, "Can't open: %.26s", stbi_failure_reason());
        return;
    }
    galOrigW = w; galOrigH = h;

    // Upload 3D data if the image is actually 3D, insane concept I know
    galStereo = (strstr(galFiles[idx], "_3D") || strstr(galFiles[idx], "_3d")) && w >= 2;
    if (galStereo) {
        uploadPicture(rgb, w, w / 2, w / 2, h, 1);
        uploadPicture(rgb, w, 0, w / 2, h, 0);
    }   else {
        uploadPicture(rgb, w, 0, w, h, 0);
    }
    stbi_image_free(rgb);
}



// List the photos and show the newest one (the cameras must already be off)
void galleryOpen(void)
{
    galleryScan();
    galIdx = galCount > 0 ? galCount - 1 : 0;
    galleryLoad(galIdx);
}

// Step to the next (+1) or previous (-1) photo, wrapping around
void galleryStep(int dir)
{
    if (galCount == 0) return;
    galIdx = wrap(galIdx + dir, galCount);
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