#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "settings.h"
#include "photo.h"
#include "framerec.h"
#include "gifsave.h"
#include "thumbs.h"
#include "postfx.h"
#include "hfralign.h"

// Save frames written into RAM as a GIF

#define GIF_TRANSP 255
#define GIF_KEEP 16
#define GIF_DITHER 24
#define GIF_BUF (64 * 1024)
#define PAL_FRAMES 64
#define PAL_FRAMES_FILTERED 16

enum { GIF_IDLE, GIF_BUSY, GIF_DONE, GIF_FAILED, GIF_STOPPED };
static Thread gifThread = NULL;
static volatile int gifState = GIF_IDLE;
static volatile bool gifStop = false;
static volatile int gifFrame = 0, gifFrames = 0, gifPart = 1, gifParts = 1, gifSeq = 0;
static int gifNum;
static bool gifHalf, gifFbSide;
static PostOpts gifPost;
static u32 gifBytes, gifMs;
static char gifName[24];

// Palette

static u8 pal[256][3];
static int palN;

// Shift to u8, takes less cache
static u8 lut[32768];

typedef struct { int lo, hi; u32 n; int axis, span; } Box;

static inline int ch5(u16 c, int k) { return k == 0 ? c >> 10 : k == 1 ? (c >> 5) & 31 : c & 31; }
static inline int ex5(int v) { return (v << 3) | (v >> 2); }

static void histAdd(u32 *hist, const u16 *img, int w, int h)
{
    for (int y = 1; y < h; y += 4)
        for (int x = 1; x < w; x += 4) {
            u16 p = img[y * w + x];
            hist[((p >> 11) << 10) | (((p >> 6) & 31) << 5) | (p & 31)]++;
        }
}

// From RGB frames
static void histAddRGB(u32 *hist, const u8 *rgb, int w, int h)
{
    for (int y = 1; y < h; y += 4)
        for (int x = 1; x < w; x += 4) {
            const u8 *p = rgb + ((size_t)y * w + x) * 3;
            hist[((p[0] >> 3) << 10) | ((p[1] >> 3) << 5) | (p[2] >> 3)]++;    
        }
}

static void boxStats(Box *b, const u16 *cols, const u32 *hist)
{
    static const int WT[3] = { 3, 4, 2 };
    int mn[3] = { 31, 31, 31 }, mx[3] = { 0, 0, 0 };
    u32 n = 0;
    for (int i = b->lo; i < b->hi; i++) {
        for (int k = 0; k < 3; k++) {
            int v = ch5(cols[i], k);
            if (v < mn[k]) mn[k] = v;
            if (v > mx[k]) mx[k] = v;
        }
        n += hist[cols[i]];
    }
    b->n = n; b->axis = 0; b->span = -1;
    for (int k = 0; k < 3; k++) {
        int s = (mx[k] - mn[k]) * WT[k];
        if (s > b->span) { b->span = s; b->axis = k; }
    }
}

// Split until 255 colors
static void buildPalette(const u32 *hist, u16 *cols)
{
    static Box box[255];
    int nc = 0;
    for (int c = 0; c < 32768; c++) if (hist[c]) cols[nc++] = (u16)c;
    int nb = 0;
    if (nc) { box[0].lo = 0; box[0].hi = nc; boxStats(&box[0], cols, hist); nb = 1; }
    while (nb < 255) {
        int best = -1;
        u64 bestScore = 0;
        for (int i = 0; i < nb; i++) {
            if (box[i].hi - box[i].lo < 2 || box[i].span <= 0) continue;
            u64 sc = (u64)box[i].n * (u32)box[i].span;
            if (best < 0 || sc > bestScore) { best = i; bestScore = sc; }
        }
        if (best < 0) break;
        Box *b = &box[best];
        int k = b->axis;
        u32 lvl[32] = { 0 };
        int lo = 31, hi = 0;
        for (int i = b->lo; i < b->hi; i++) {
            int v = ch5(cols[i], k);
            lvl[v] += hist[cols[i]];
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
        u32 acc = 0;
        int m = lo;
        for (; m < hi; m++) { acc += lvl[m]; if (acc * 2 >= b->n) break; }
        if (m >= hi) m = hi - 1;
        int i = b->lo, j = b->hi - 1;
        while (i <= j) {
            if (ch5(cols[i], k) <= m) i++;
            else { u16 t = cols[i]; cols[i] = cols[j]; cols[j] = t; j--; }
        }
        Box *nbx = &box[nb++];
        nbx->lo = i; nbx->hi = b->hi;
        b->hi = i;
        boxStats(b, cols, hist);
        boxStats(nbx, cols, hist);
    }
    for (int i = 0; i < nb; i++) {
        u64 s[3] = { 0, 0, 0 }, n = 0;
        for (int c = box[i].lo; c < box[i].hi; c++) {
            u32 h = hist[cols[c]];
            for (int k = 0; k < 3; k++) s[k] += (u64)ex5(ch5(cols[c], k)) * h;
            n += h;
        }
        for (int k = 0; k < 3; k++) pal[i][k] = n ? (u8)((s[k] + n / 2) / n) : 0;
    }
    palN = nb ? nb : 1;
    if (!nb) pal[0][0] = pal[0][1] = pal[0][2] = 0;
    for (int i = palN; i < 256; i++) pal[i][0] = pal[i][1] = pal[i][2] = 0;
    memset(lut, 0xFF, sizeof lut);
}

static inline u8 nearest(int key)
{
    u8 v = lut[key];
    if (v != 0xFF) return v;
    int r = ex5(key >> 10), g = ex5((key >> 5) & 31), b = ex5(key & 31);
    int best = 0, bestD = 0x7FFFFFFF;
    for (int i = 0; i < palN; i++) {
        int dr = r - pal[i][0], dg = g - pal[i][1], db = b - pal[i][2];
        int d = 3 * dr * dr + 4 * dg * dg + 2 * db * db;
        if (d < bestD) { bestD = d; best = i; }
    }
    lut[key] = (u8)best;
    return (u8)best;
}

typedef struct {
    FILE *f;
    u8 blk[256];
    int blkLen;
    u32 bits;
    int nBits;
    bool err;
} Out;

static void outBytes(Out *o, const void *p, size_t n)
{
    if (!o->err && fwrite(p, 1, n, o->f) != n) o->err = true;
}
static void outU16(Out *o, int v) { u8 b[2] = { (u8)v, (u8)(v >> 8) }; outBytes(o, b, 2); }

static void flushBlk(Out *o)
{
    if (!o->blkLen) return;
    u8 n = (u8)o->blkLen;
    outBytes(o, &n, 1);
    outBytes(o, o->blk, o->blkLen);
    o->blkLen = 0;
}

static inline void putCode(Out *o, u32 code, int len)
{
    o->bits |= code << o->nBits;
    o->nBits += len;
    while (o->nBits >= 8) {
        o->blk[o->blkLen++] = (u8)o->bits;
        o->bits >>= 8;
        o->nBits -= 8;
        if (o->blkLen == 255) flushBlk(o);
    }
}

#define HSIZE 8192
// Changed to one word per entry, 32KB instead of 48
static u32 hTab[HSIZE];

static void lzw(Out *o, const u8 *idx, int stride, int x0, int y0, int w, int h)
{
    const int CLEAR = 256, EOI = 257;
    int len = 9, top = EOI;
    memset(hTab, 0, sizeof hTab);
    o->bits = 0; o->nBits = 0; o->blkLen = 0;
    u8 minSize = 8;
    outBytes(o, &minSize, 1);
    putCode(o, CLEAR, len);
    int prefix = -1;
    for (int y = 0; y < h; y++) {
        const u8 *row = idx + (size_t)(y0 + y) * stride + x0;
        for (int x = 0; x < w; x++) {
            int c = row[x];
            if (prefix < 0) { prefix = c; continue; }
            u32 key = ((u32)prefix << 8) | (u32)c, e;
            u32 hp = ((key + 1) * 2654435761u) >> 19;
            while ((e = hTab[hp]) && (e >> 12) != key) hp = (hp + 1) & (HSIZE - 1);
            if (e) { prefix = (int)(e & 0xFFF); continue; }
            putCode(o, (u32)prefix, len);
            hTab[hp] = (key << 12) | (u32)++top;
            if (top >= (1 << len)) len++;
            if (top == 4095) {
                putCode(o, CLEAR, len);
                memset(hTab, 0, sizeof hTab);
                len = 9; top = EOI;
            }
            prefix = c;
        }
    }
    if (prefix >= 0) putCode(o, (u32)prefix, len);
    putCode(o, EOI, len);
    if (o->nBits) { o->blk[o->blkLen++] = (u8)o->bits; o->bits = 0; o->nBits = 0; }
    flushBlk(o);
    u8 end = 0;
    outBytes(o, &end, 1);
}

static const u8 BAYER[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };

static inline int to5(int v) { v = v < 0 ? 0 : v > 255 ? 255 : v; return (v * 31 + 128) >> 8; }
// To5 of -16..271 (pixel + dithering), saves us clamp + mul per channel
static u8 T5[288];

// Average 2x2
static void halve(u8 *rgb, int w, int h)
{
    int hw = w / 2, hh = h / 2;
    for (int y = 0; y < hh; y++) {
        const u8 *a = rgb + (size_t)(2 * y) * w * 3, *b = a + (size_t)w * 3;
        u8 *o = rgb + (size_t)y * hw * 3;
        for (int x = 0; x < hw; x++, a += 6, b += 6, o += 3)
            for (int c = 0; c < 3; c++) o[c] = (u8)((a[c] + a[c + 3] + b[c] + b[c + 3] + 2) >> 2);
    }
}

// Pick one frame, then write in textured rectangle
static void writeFrame(Out *o, const u8 *rgb, u8 *shown, u8 *idx, int w, int h, bool first, int delay)
{
    int dith[16];
    for (int i = 0; i < 16; i++) dith[i] = (BAYER[i] * 2 + 1) * GIF_DITHER / 32 - GIF_DITHER / 2;
    if (!T5[287]) for (int v = 0; v < 288; v++) T5[v] = (u8)to5(v - 16);
    int x0 = w, y0 = h, x1 = -1, y1 = -1;
    for (int y = 0; y < h; y++) {
        const int *dr = dith + (y & 3) * 4;
        const u8 *p = rgb + (size_t)y * w * 3;
        u8 *s = shown + (size_t)y * w * 3;
        u8 *q = idx + (size_t)y * w;
        int rx0 = w, rx1 = -1;
        for (int x = 0; x < w; x++, p += 3, s += 3) {
            if (!first) {
                int d0 = p[0] - s[0], d1 = p[1] - s[1], d2 = p[2] - s[2];
                if (d0 < 0) d0 = -d0;
                if (d1 < 0) d1 = -d1;
                if (d2 < 0) d2 = -d2;
                if (d0 <= GIF_KEEP && d1 <= GIF_KEEP && d2 <= GIF_KEEP) { q[x] = GIF_TRANSP; continue; }
            }
            s[0] = p[0]; s[1] = p[1]; s[2] = p[2];
            const u8 *t5 = T5 + 16 + dr[x & 3];
            int key = (t5[p[0]] << 10) | (t5[p[1]] << 5) | t5[p[2]];
            q[x] = nearest(key);
            if (rx0 > x) rx0 = x;
            rx1 = x;
        }
        if (rx1 >= 0) {
            if (rx0 < x0) x0 = rx0;
            if (rx1 > x1) x1 = rx1;
            if (y0 > y) y0 = y;
            y1 = y;
        }
    }
    if (x1 < 0) { x0 = y0 = x1 = y1 = 0; idx[0] = GIF_TRANSP; }   

    u8 gce[8] = { 0x21, 0xF9, 4, (1 << 2) | 1, (u8)delay, (u8)(delay >> 8), GIF_TRANSP, 0 };
    outBytes(o, gce, sizeof gce);
    u8 sep = 0x2C;
    outBytes(o, &sep, 1);
    outU16(o, x0); outU16(o, y0); outU16(o, x1 - x0 + 1); outU16(o, y1 - y0 + 1);
    u8 flags = 0;
    outBytes(o, &flags, 1);
    lzw(o, idx, w, x0, y0, x1 - x0 + 1, y1 - y0 + 1);
}

// Finished frame for GIF
static u8 *buildFrame(int part, int i, int *w, int *h, const char **suffix)
{
    const RecSetup *su = recSetup();
    u8 *rgb;
    if (su->mode == MODE_HFR) {
        // Align cam2 frames with cam1 when HFR is enabled
        rgb = hfrComposeRec(i, w, h);
        *suffix = "_HFR";
    } else {
        rgb = photoCompose(part, su->mode, gifFbSide, recLeft(i), recRight(i), su->w, su->h, &su->xf, su->outX0, su->outW, w, h, suffix);
    }
    if (!rgb) return NULL;
    if (gifHalf) { 
        halve(rgb, *w, *h);
        *w /= 2;
        *h /= 2;
    }
    if (postActive(&gifPost) && !postProcess(rgb, *w, *h, &gifPost, NULL)) {
        free(rgb);
        return NULL;
    }
    return rgb;
}

// Frame delays
static void makeDelays(u16 *d, int n)
{
    // correect for real time 60, any dropped frames are just held
    bool hfr = recSetup()->mode == MODE_HFR;
    int minCs = hfr ? 1 : 2;
    u32 avg = n > 1 ? recTimeUs(n - 1) / (u32)(n - 1) : 100000;
    if (avg < (u32)minCs * 10000) avg = (u32)minCs * 10000;
    u32 shownCs = 0;
    for (int i = 0; i < n; i++) {
        u32 endUs = i + 1 < n ? recTimeUs(i + 1) : recTimeUs(n - 1) + avg;
        // Round initially
        int dl = (int)((endUs + 5000) / 10000) - (int)shownCs;
        if (dl < minCs) dl = minCs;
        if (dl > 65535) dl = 65535;
        d[i] = (u16)dl;
        shownCs += (u32)dl;
    }

}

static bool writeGif(int part, const u16 *delays, int n)
{
    int w, h;
    const char *suffix;
    u8 *rgb = buildFrame(part, 0, &w, &h, &suffix);
    if (!rgb) return false;


    char path[64];
    snprintf(path, sizeof path, PHOTO_DIR "/POL_%04d%s.gif", gifNum, suffix);
    if (part == 0) snprintf(gifName, sizeof gifName, "POL_%04d%s.gif", gifNum, suffix);
    else snprintf(gifName, sizeof gifName, "POL_%04d_%c/%s.gif", gifNum, gifName[9], suffix + 1);   // POL_0001_B/F.gif
    thumbsAddRGB(path + sizeof(PHOTO_DIR "/") - 1, rgb, w, h);
    u8 *shown = malloc((size_t)w * h * 3), *idx = malloc((size_t)w * h);
    char *vbuf = malloc(GIF_BUF);
    FILE *f = (shown && idx) ? fopen(path, "wb") : NULL;
    if (!f) { free(rgb); free(shown); free(idx); free(vbuf); return false; }
    if (vbuf) setvbuf(f, vbuf, _IOFBF, GIF_BUF);

    Out o = { .f = f };
    outBytes(&o, "GIF89a", 6);
    outU16(&o, w); outU16(&o, h);
    u8 lsd[3] = { 0xF7, 0, 0 };   // 256 colour global palette
    outBytes(&o, lsd, 3);
    outBytes(&o, pal, sizeof pal);
    static const u8 loop[19] = { 0x21, 0xFF, 11, 'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0', 3, 1, 0, 0, 0 };
    outBytes(&o, loop, sizeof loop);

    for (int i = 0; i < n && !o.err; i++) {
        if (gifStop) { o.err = true; break; }
        gifFrame = i + 1;
        if (i > 0) {
            int fw, fh;
            rgb = buildFrame(part, i, &fw, &fh, &suffix);
            if (!rgb) { o.err = true; break; }
        }
        writeFrame(&o, rgb, shown, idx, w, h, i == 0, delays[i]);
        free(rgb);
        rgb = NULL;
    }
    free(rgb);
    u8 trailer = 0x3B;
    outBytes(&o, &trailer, 1);
    bool good = !o.err;
    long size = ftell(f);
    if (fclose(f) != 0) good = false;
    free(vbuf); free(shown); free(idx);
    if (!good) remove(path);
    else if (size > 0) gifBytes += (u32)size;
    return good;
}

static void gifWorker(void *arg)
{
    (void)arg;
    u64 t0 = svcGetSystemTick();
    const RecSetup *su = recSetup();
    int n = recCount();
    gifFrames = n;
    u16 *delays = malloc((size_t)n * sizeof(u16));
    u32 *hist = malloc(32768 * sizeof(u32));
    u16 *cols = malloc(32768 * sizeof(u16));
    bool ok = n > 0 && delays && hist && cols;
    if (ok) makeDelays(delays, n);

    for (int part = 0; ok && part < gifParts; part++) {
        gifPart = part + 1;
        gifFrame = 0;
        // only use one palette for GIF
        memset(hist, 0, 32768 * sizeof(u32));
        if (postActive(&gifPost)) {
            // Make sure to get colors from a filtered frame
            int step = n > PAL_FRAMES_FILTERED ? n / PAL_FRAMES_FILTERED : 1;
            for (int i = 0; ok && i < n && !gifStop; i += step) {
                int w, h;
                const char *suffix;
                u8 *rgb = buildFrame(part, i, &w, &h, &suffix);
                if (!rgb) { ok = false; break; }
                histAddRGB(hist, rgb, w, h);
                free(rgb);
            }
            if (!ok || gifStop) { ok = false; break; }
        } else {
            int step = n > PAL_FRAMES ? n / PAL_FRAMES : 1;
            for (int i = 0; i < n; i += step) {
                if (gifParts == 1 || part == 0) histAdd(hist, recLeft(i), su->w, su->h);
                if (recRight(i) && (gifParts == 1 || part == 1)) histAdd(hist, recRight(i), su->w, su->h);
            }
        }

        buildPalette(hist, cols);
        ok = writeGif(part, delays, n);
    }
    free(delays); free(hist); free(cols);
    gifMs = (u32)((svcGetSystemTick() - t0) / CPU_TICKS_PER_MSEC);
    gifState = ok ? GIF_DONE : gifStop ? GIF_STOPPED : GIF_FAILED;
}

static void gifWait(void)
{
    if (gifThread) {
        threadJoin(gifThread, U64_MAX);
        threadFree(gifThread);
        gifThread = NULL;
    }
}

bool gifStart(const Settings *s)
{
    if (gifState == GIF_BUSY || recActive() || recCount() == 0) return false;
    gifWait();
    const RecSetup *su = recSetup();
    gifHalf = s->gifHalf;
    gifFbSide = s->fbSide;
    gifPost = s->post;
    gifParts = photoComposeParts(su->mode, s->fbSide, su->both);
    gifNum = photoTakeNumber();
    gifStop = false;
    gifPart = 1; gifFrame = 0; gifFrames = recCount();
    gifBytes = 0; gifMs = 0;
    gifName[0] = '\0';
    gifSeq++;
    gifState = GIF_BUSY;

    // Handles about the same as the photo worker
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (prio < 0x3F) prio++;
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    if (n3ds) gifThread = threadCreate(gifWorker, NULL, 32 * 1024, prio, 2, false);
    if (!gifThread) gifThread = threadCreate(gifWorker, NULL, 32 * 1024, prio, -2, false);
    if (!gifThread) gifWorker(NULL);
    return true;
}

bool gifBusy(void) { return gifState == GIF_BUSY; }
int gifLastNumber(void) { return gifNum; }
bool gifLastFailed(void) { return gifState == GIF_FAILED || gifState == GIF_STOPPED; }

void gifCancel(void)
{
    if (gifState == GIF_BUSY) gifStop = true;
    gifWait();
}

void gifStatusText(char *out, size_t n)
{
    char part[8] = "";
    if (gifParts > 1) snprintf(part, sizeof part, " %d/%d", gifPart, gifParts);
    switch (gifState) {
    case GIF_BUSY:
        if (gifFrame == 0) snprintf(out, n, "GIF%s: picking colours...", part);
        else snprintf(out, n, "GIF%s: frame %d / %d", part, gifFrame, gifFrames);
        break;
    case GIF_DONE: {
        u32 kb = (gifBytes + 1023) / 1024;
        snprintf(out, n, "Saved %s  %lu.%lu MB  %lu.%lu s", gifName,
                 (unsigned long)(kb / 1024), (unsigned long)(kb % 1024 * 10 / 1024),
                 (unsigned long)(gifMs / 1000), (unsigned long)(gifMs % 1000 / 100));
        break;
    }
    case GIF_FAILED:  snprintf(out, n, "GIF save failed"); break;
    case GIF_STOPPED: snprintf(out, n, "GIF stopped at frame %d / %d", gifFrame, gifFrames); break;
    default: if (n) out[0] = '\0'; break;
    }
}

// Steps of 4 frames
int gifProgressKey(void) { return (int)((((u32)gifSeq * 8 + (u32)gifState) * 4 + (u32)gifPart) * 2048 + (((u32)gifFrame + 3) >> 2)); }
