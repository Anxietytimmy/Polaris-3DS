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
// Buffered bytes before writes
#define GIF_BUF (256 * 1024)
#define PAL_FRAMES 64
#define PAL_FRAMES_FILTERED 16
// Buffer for color sampling
#define PAL_FRAMES_LIVE 8

enum { GIF_IDLE, GIF_BUSY, GIF_DONE, GIF_FAILED, GIF_STOPPED };
static Thread gifThread = NULL;
static volatile int gifState = GIF_IDLE;
static volatile bool gifStop = false;
static bool gifLiveJob = false;
static volatile int gifFrame = 0, gifFrames = 0, gifPart = 1, gifParts = 1, gifSeq = 0;
static int gifNum;
static bool gifHalf, gifFbSide;
static PostOpts gifPost;
static u32 gifBytes, gifMs;
// Save stats
static u32 gifTOpen, gifTFrames, gifTEncode, gifTWrite, gifTClose;
static inline u32 msSince(u64 t) { return (u32)((svcGetSystemTick() - t) / CPU_TICKS_PER_MSEC); }
static char gifName[24];

// Palette
// P = in use frame
typedef struct {
    u8 pal[256][3];
    int n;
    // Shift to u8, takes less cahce
    u8 lut[32768];
} Pal;
static Pal *P;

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
        for (int k = 0; k < 3; k++) P->pal[i][k] = n ? (u8)((s[k] + n / 2) / n) : 0;
    }
    P->n = nb ? nb : 1;
    if (!nb) P->pal[0][0] = P->pal[0][1] = P->pal[0][2] = 0;
    for (int i = P->n; i < 256; i++) P->pal[i][0] = P->pal[i][1] = P->pal[i][2] = 0;
    memset(P->lut, 0xFF, sizeof P->lut);
}

static inline u8 nearest(int key)
{
    u8 v = P->lut[key];
    if (v != 0xFF) return v;
    int r = ex5(key >> 10), g = ex5((key >> 5) & 31), b = ex5(key & 31);
    int best = 0, bestD = 0x7FFFFFFF;
    for (int i = 0; i < P->n; i++) {
        int dr = r - P->pal[i][0], dg = g - P->pal[i][1], db = b - P->pal[i][2];
        int d = 3 * dr * dr + 4 * dg * dg + 2 * db * db;
        if (d < bestD) { bestD = d; best = i; }
    }
    P->lut[key] = (u8)best;
    return (u8)best;
}

typedef struct {
    FILE *f;
    u8 *buf;          
    size_t len, total;
    u8 blk[256];
    int blkLen;
    u32 bits;
    int nBits;
    bool err;
} Out;

static void outWrite(Out *o, const void *p, size_t n)
{
    u64 t0 = svcGetSystemTick();
    if (fwrite(p, 1, n, o->f) != n) o->err = true;
    gifTWrite += msSince(t0);
    o->total += n;
}
static void outFlush(Out *o)
{
    if (o->len && !o->err) outWrite(o, o->buf, o->len);
    o->len = 0;
}
static void outBytes(Out *o, const void *p, size_t n)
{
    if (o->err) return;
    if (!o->buf) { outWrite(o, p, n); return; }
    const u8 *s = (const u8 *)p;
    while (n) {
        size_t k = GIF_BUF - o->len;
        if (k > n) k = n;
        memcpy(o->buf + o->len, s, k);
        o->len += k; s += k; n -= k;
        if (o->len == GIF_BUF) outFlush(o);
    }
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
// Changed to one word per entry, 32kb instead of 48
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
// to5 of -16..271 (pixel + dither), one load instead of clamp and multiply per channel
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

// One GIF file being written
typedef struct {
    Out o;
    Pal *pal;
    u8 *shown, *idx;
    int w, h;
    char path[64], tmp[72];
    u32 *dlyAt;         // offset of recorded delay
    bool open;
} GifFile;

// Handle tmp gifs
static bool gifOpen(GifFile *g, int part, Pal *pal, const u8 *rgb0, int w, int h, const char *suffix, bool live)
{
    memset(g, 0, sizeof *g);
    g->pal = pal; g->w = w; g->h = h;
    snprintf(g->path, sizeof g->path, PHOTO_DIR "/POL_%04d%s.gif", gifNum, suffix);
    snprintf(g->tmp, sizeof g->tmp, "%s%s", g->path, live ? ".tmp" : "");
    if (part == 0) snprintf(gifName, sizeof gifName, "POL_%04d%s.gif", gifNum, suffix);
    else snprintf(gifName, sizeof gifName, "POL_%04d_%c/%s.gif", gifNum, gifName[9], suffix + 1);   // POL_0001_B/F.gif
    thumbsAddRGB(g->path + sizeof(PHOTO_DIR "/") - 1, rgb0, w, h);
    g->shown = malloc((size_t)w * h * 3);
    g->idx = malloc((size_t)w * h);
    u8 *obuf = malloc(GIF_BUF);
    u64 t0 = svcGetSystemTick();
    FILE *f = (g->shown && g->idx) ? fopen(g->tmp, "wb") : NULL;
    gifTOpen += msSince(t0);
    if (!f) { free(g->shown); free(g->idx); free(obuf); g->shown = g->idx = NULL; return false; }
    setvbuf(f, NULL, _IONBF, 0);
    g->o.f = f;
    g->o.buf = obuf;
    g->open = true;

    Out *o = &g->o;
    outBytes(o, "GIF89a", 6);
    outU16(o, w); outU16(o, h);
    u8 lsd[3] = { 0xF7, 0, 0 };   // 256 colour global palette
    outBytes(o, lsd, 3);
    outBytes(o, pal->pal, sizeof pal->pal);
    static const u8 loop[19] = { 0x21, 0xFF, 11, 'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0', 3, 1, 0, 0, 0 };
    outBytes(o, loop, sizeof loop);
    return true;
}

static void gifPut(GifFile *g, int i, const u8 *rgb, int delay)
{
    // Delay at 4B in CTRL block
    if (g->dlyAt) g->dlyAt[i] = (u32)(g->o.total + g->o.len + 4);
    P = g->pal;
    u32 wr = gifTWrite;
    u64 t0 = svcGetSystemTick();
    writeFrame(&g->o, rgb, g->shown, g->idx, g->w, g->h, i == 0, delay);
    gifTEncode += msSince(t0) - (gifTWrite - wr);
}

// Change delays even if they're already written
static void gifPatchDelay(GifFile *g, int i, u16 d)
{
    u32 at = g->dlyAt[i];
    u8 b[2] = { (u8)d, (u8)(d >> 8) };
    if (g->o.buf && at >= g->o.total) { memcpy(g->o.buf + (at - g->o.total), b, 2); return; }
    u64 t0 = svcGetSystemTick();
    if (fseek(g->o.f, (long)at, SEEK_SET) != 0 || fwrite(b, 1, 2, g->o.f) != 2) g->o.err = true;
    gifTWrite += msSince(t0);
}

static bool gifClose(GifFile *g, bool good)
{
    if (!g->open) { free(g->dlyAt); return false; }
    Out *o = &g->o;
    if (fseek(o->f, 0, SEEK_END) != 0) o->err = true;
    u8 trailer = 0x3B;
    outBytes(o, &trailer, 1);
    outFlush(o);
    good = good && !o->err;
    u64 t0 = svcGetSystemTick();
    if (fclose(o->f) != 0) good = false;
    if (good && strcmp(g->tmp, g->path) && rename(g->tmp, g->path) != 0) good = false;
    gifTClose += msSince(t0);
    free(o->buf); free(g->shown); free(g->idx); free(g->dlyAt);
    if (!good) remove(g->tmp);
    else gifBytes += (u32)o->total;
    g->open = false;
    return good;
}

static bool writeGif(int part, Pal *pal, const u16 *delays, int n)
{
    int w, h;
    const char *suffix;
    u64 t0 = svcGetSystemTick();
    u8 *rgb = buildFrame(part, 0, &w, &h, &suffix);
    gifTFrames += msSince(t0);
    if (!rgb) return false;

    GifFile g;
    if (!gifOpen(&g, part, pal, rgb, w, h, suffix, false)) { free(rgb); return false; }
    bool good = true;
    for (int i = 0; i < n && good && !g.o.err; i++) {
        if (gifStop) { good = false; break; }
        gifFrame = i + 1;
        if (i > 0) {
            int fw, fh;
            t0 = svcGetSystemTick();
            rgb = buildFrame(part, i, &fw, &fh, &suffix);
            gifTFrames += msSince(t0);
            if (!rgb) { good = false; break; }
        }
        gifPut(&g, i, rgb, delays[i]);
        free(rgb);
        rgb = NULL;
    }
    free(rgb);
    return gifClose(&g, good);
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
    Pal *pal = malloc(sizeof *pal);
    bool ok = n > 0 && delays && hist && cols && pal;
    if (ok) makeDelays(delays, n);
    P = pal;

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

        P = pal;
        buildPalette(hist, cols);
        ok = writeGif(part, pal, delays, n);
    }
    free(delays); free(hist); free(cols); free(pal);
    gifMs = (u32)((svcGetSystemTick() - t0) / CPU_TICKS_PER_MSEC);
    gifState = ok ? GIF_DONE : gifStop ? GIF_STOPPED : GIF_FAILED;
}

// Encode GIFs as they're recorded. 
static bool liveReady(int i, int look, bool *done)
{
    for (;;) {
        if (gifStop) return false;
        int n = recCount(), sc = recSafeCount();
        bool fin = recFinal();
        gifFrames = n;
        if (fin && sc >= n) { *done = i >= n; return !*done; }
        if (sc > i + look) return true;
        svcSleepThread(2 * 1000000LL);
    }
}

static void liveWorker(void *arg)
{
    (void)arg;
    u64 t0 = svcGetSystemTick();
    const RecSetup *su = recSetup();
    bool hfr = su->mode == MODE_HFR, done = false;
    int look = hfr ? 4 : 1, minCs = hfr ? 1 : 2, parts = gifParts;
    Pal *pals = malloc(sizeof(Pal) * (size_t)parts);
    GifFile *gf = calloc((size_t)parts, sizeof *gf);
    u32 *hist = malloc(32768 * sizeof(u32));
    u16 *cols = malloc(32768 * sizeof(u16));
    u16 *dly = malloc(REC_MAX_FRAMES * sizeof(u16));
    u8 *rgb0[2] = { NULL, NULL };
    bool ok = pals && gf && hist && cols && dly;

    // Palette from the first frames
    int n0 = 0;
    if (ok && liveReady(PAL_FRAMES_LIVE - 1, 0, &done)) n0 = PAL_FRAMES_LIVE;
    else if (ok && !gifStop) n0 = recCount();
    if (n0 > PAL_FRAMES_LIVE) n0 = PAL_FRAMES_LIVE;
    ok = ok && n0 > 0;
    done = false;
    for (int part = 0; ok && part < parts; part++) {
        P = &pals[part];
        memset(hist, 0, 32768 * sizeof(u32));
        if (postActive(&gifPost)) {
            // Make sure to get colors from a filtered frame
            for (int i = 0; ok && i < n0; i += 2) {
                int w, h;
                const char *suffix;
                u8 *rgb = buildFrame(part, i, &w, &h, &suffix);
                if (!rgb) { ok = false; break; }
                histAddRGB(hist, rgb, w, h);
                free(rgb);
            }
        } else {
            for (int i = 0; i < n0; i++) {
                if (parts == 1 || part == 0) histAdd(hist, recLeft(i), su->w, su->h);
                if (recRight(i) && (parts == 1 || part == 1)) histAdd(hist, recRight(i), su->w, su->h);
            }
        }
        if (ok) buildPalette(hist, cols);
    }
    free(hist); free(cols);
    hist = NULL; cols = NULL;

    // Open every part with frame 0
    for (int part = 0; ok && part < parts; part++) {
        int w, h;
        const char *suffix;
        u64 tf = svcGetSystemTick();
        rgb0[part] = buildFrame(part, 0, &w, &h, &suffix);
        gifTFrames += msSince(tf);
        ok = rgb0[part] && gifOpen(&gf[part], part, &pals[part], rgb0[part], w, h, suffix, true);
        if (ok && hfr) ok = (gf[part].dlyAt = malloc(REC_MAX_FRAMES * sizeof(u32))) != NULL;
    }

    // Frame delay data
    u32 shownCs = 0;
    int i = 0;
    while (ok && liveReady(i, look, &done)) {
        int n = recCount();
        u32 avg = n > 1 ? recTimeUs(n - 1) / (u32)(n - 1) : 100000;
        u32 endUs = i + 1 < n ? recTimeUs(i + 1) : recTimeUs(n - 1) + avg;
        int dl = (int)((endUs + 5000) / 10000) - (int)shownCs;
        if (dl < minCs) dl = minCs;
        if (dl > 65535) dl = 65535;
        shownCs += (u32)dl;
        dly[i] = (u16)dl;
        for (int part = 0; ok && part < parts; part++) {
            u8 *rgb = rgb0[part];
            rgb0[part] = NULL;
            if (!rgb) {
                int fw, fh;
                const char *suffix;
                u64 tf = svcGetSystemTick();
                rgb = buildFrame(part, i, &fw, &fh, &suffix);
                gifTFrames += msSince(tf);
            }
            if (!rgb) { ok = false; break; }
            gifPut(&gf[part], i, rgb, dl);
            free(rgb);
            if (gf[part].o.err) ok = false;
        }
        i++;
        gifFrame = i;
        recConsume(hfr ? (i > 3 ? i - 3 : 0) : i);
    }
    ok = ok && done;

    // HFR handles these differently, delays are based off CLK. 
    // Patch delays already written
    if (ok && hfr && i > 0) {
        u16 *fd = malloc((size_t)i * sizeof(u16));
        if (fd) {
            makeDelays(fd, i);
            for (int k = 0; k < i; k++)
                if (fd[k] != dly[k]) for (int part = 0; part < parts; part++) gifPatchDelay(&gf[part], k, fd[k]);
            free(fd);
        }
    }
    for (int part = 0; gf && part < parts; part++) {
        free(rgb0[part]);
        if (!gifClose(&gf[part], ok)) ok = false;
    }
    // clear
    recConsume(recCount());
    free(pals); free(gf); free(hist); free(cols); free(dly);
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

static bool startJob(const Settings *s, ThreadFunc fn)
{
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
    gifTOpen = gifTFrames = gifTEncode = gifTWrite = gifTClose = 0;
    gifName[0] = '\0';
    gifSeq++;
    gifState = GIF_BUSY;

    // Handles about the same as the photo worker
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (prio < 0x3F) prio++;
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    if (n3ds) gifThread = threadCreate(fn, NULL, 32 * 1024, prio, 2, false);
    if (!gifThread) gifThread = threadCreate(fn, NULL, 32 * 1024, prio, -2, false);
    return gifThread != NULL;
}

bool gifStart(const Settings *s)
{
    if (gifState == GIF_BUSY || recActive() || recCount() == 0) return false;
    gifLiveJob = false;
    if (!startJob(s, gifWorker)) gifWorker(NULL);
    return true;
}

// Gee, I wonder
bool gifLiveStart(const Settings *s)
{
    if (gifState == GIF_BUSY || !recActive() || !recLive()) return false;
    gifLiveJob = true;
    if (startJob(s, liveWorker)) return true;
    gifLiveJob = false;
    gifState = GIF_IDLE;
    return false;
}

// Report status, big if true
bool gifLiveFinished(void)
{
    if (!gifLiveJob || gifState == GIF_BUSY) return false;
    gifWait();
    gifLiveJob = false;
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

// Timings of last GIF
void gifTimingText(char *out, size_t n)
{
    if (!n) return;
    out[0] = '\0';
    if (gifState != GIF_DONE && gifState != GIF_FAILED && gifState != GIF_STOPPED) return;
    snprintf(out, n, "GIF ms: frames %lu encode %lu\nGIF ms: open %lu wr %lu close %lu\n",
             (unsigned long)gifTFrames, (unsigned long)gifTEncode,
             (unsigned long)gifTOpen, (unsigned long)gifTWrite, (unsigned long)gifTClose);
}

void gifStatusText(char *out, size_t n)
{
    char part[8] = "";
    if (gifParts > 1) snprintf(part, sizeof part, " %d/%d", gifPart, gifParts);
    switch (gifState) {
    case GIF_BUSY:
        if (gifFrame == 0) snprintf(out, n, "GIF%s: picking colours...", part);
        else if (gifLiveJob) snprintf(out, n, "Live GIF: frame %d / %d%s", gifFrame, gifFrames, recActive() ? "" : " (finishing)");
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
