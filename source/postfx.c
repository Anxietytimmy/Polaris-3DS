// PostFX filters

#include <stdlib.h>
#include <string.h>
#include "postfx.h"
#include "workers.h"

static inline u8 clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : (u8)v; }
static inline int luma(const u8 *p) { return (77 * p[0] + 150 * p[1] + 29 * p[2] + 128) >> 8; }

// Dividing on A11 is pain
static inline int div255(int v) { return (v + 128 + ((v + 128) >> 8)) >> 8; }
static inline int iabs(int v) { return v < 0 ? -v : v; }

bool postActive(const PostOpts *p)
{
    return p->color || p->denoise || p->sharpen || p->contrast || p->sat || p->dither;
}

// Stores progress with fx passes
typedef struct { volatile int *pct; int pass, passes; } Prog;
static void progress(Prog *pr, int y, int h)
{
    if (pr->pct) __atomic_store_n(pr->pct, (pr->pass * 100 + y * 100 / h) / pr->passes, __ATOMIC_RELAXED);
}

// Neighbor filters, move original rows into a small ring while modified ones are above
// ring = rad + 1 rows: y - rad .. y
static void ringRows(u8 *img, u8 *ring, int rad, int y, int h, int stride, const u8 **rows)
{
    memcpy(ring + (size_t)(y % (rad + 1)) * stride, img + (size_t)y * stride, stride);
        for (int k = -rad; k <= rad; k++){
            int yy = y + k;
            if (yy < 0) yy = 0;
            if (yy >= h) yy = h - 1;
            rows[k + rad] = yy > y ? img + (size_t)yy * stride : ring + (size_t)(yy % (rad + 1)) * stride;
        }
}

// Denoising, averages pixels close in color although edges are left alone 
static bool denoiseSerial(u8 *img, int w, int h, int level, Prog *pr)
{
    static const u8 RAD[4] = { 0, 1, 2, 2 };
    static const u8 THR[4] = { 0, 30, 36, 54};
    int rad = RAD[level], thr = THR[level], stride = w * 3;
    u8 *ring = malloc((size_t)(rad + 1) * stride);
    if (!ring) return false;
    u32 rc[26];
    for (int i = 1; i < 26; i++) rc[i] = recip31((u32)i);

    const u8 *rows[5];
    for (int y = 0; y < h; y++) {
        if ((y & 15) == 0) progress(pr, y, h);
        ringRows(img, ring, rad, y, h, stride, rows);
        u8 *o = img + (size_t)y * stride;
        const u8 *mid = rows[rad];
        for (int x = 0; x < w; x++) {
            const u8 *c = mid + x * 3;
            int sr = 0, sg = 0, sb = 0, n = 0;
            for (int j = 0; j <= 2 * rad; j++) {
                const u8 *row = rows[j];
                for (int dx = -rad; dx <= rad; dx++) {
                    int xx = x + dx;
                    if (xx < 0) xx = 0;
                    else if (xx >= w) xx = w - 1;
                    const u8 *q = row + xx * 3;
                    int d = iabs(q[0] - c[0]) + iabs(q[1] - c[1]) + iabs(q[2] - c[2]);
                    if (d <= thr) { sr += q[0]; sg += q[1]; sb += q[2]; n++; }
                }
            }

            u32 m = rc[n];
            o[x * 3 + 0] = (u8)mulDiv((u32)(sr + (n >> 1)), m);
            o[x * 3 + 1] = (u8)mulDiv((u32)(sg + (n >> 1)), m);
            o[x * 3 + 2] = (u8)mulDiv((u32)(sb + (n >> 1)), m);
        }
    }
    free(ring);
    return true;
}

// Sharpening, only on brightness values
static bool sharpenSerial(u8 *img, int w, int h, int level, Prog *pr)
{
    static const u8 AMT[4] = { 0, 2, 4, 7 };   
    int amt = AMT[level], stride = w * 3;
    u8 *ring = malloc((size_t)2 * stride);
    // luma 
    int *ly = malloc((size_t)3 * w * sizeof(int));
    if (!ring || !ly) { free(ring); free(ly); return false; }

    const u8 *rows[3];
    for (int y = 0; y < h; y++) {
        if ((y & 15) == 0) progress(pr, y, h);
        ringRows(img, ring, 1, y, h, stride, rows);
        for (int j = 0; j < 3; j++)
            for (int x = 0; x < w; x++) ly[j * w + x] = luma(rows[j] + x * 3);
        u8 *o = img + (size_t)y * stride;
        for (int x = 0; x < w; x++) {
            int xl = x > 0 ? x - 1 : 0, xr = x < w - 1 ? x + 1 : w - 1;
            const int *a = ly, *b = ly + w, *c = ly + 2 * w;
            int blur = (a[xl] + 2 * a[x] + a[xr] + 2 * (b[xl] + 2 * b[x] + b[xr]) + c[xl] + 2 * c[x] + c[xr] + 8) >> 4;
            int d = b[x] - blur;
            if (iabs(d) < 3) continue;  
            d = (d * amt) >> 2;
            const u8 *s = rows[1] + x * 3;
            o[x * 3 + 0] = clamp8(s[0] + d);
            o[x * 3 + 1] = clamp8(s[1] + d);
            o[x * 3 + 2] = clamp8(s[2] + d);
        }
    }
    free(ring);
    free(ly);
    return true;
}

// 4x4 dithering
static const u8 BAYER[4][4] = { { 0, 8, 2, 10 }, { 12, 4, 14, 6 }, { 3, 11, 1, 9 }, { 15, 7, 13, 5 } };

// Contrast, saturation, color mode and dithering 
// mono brightness = brightness -> dither -> tint
// color tint -> dither per channel
static bool toneSerial(u8 *img, int w, int h, const PostOpts *p, Prog *pr)
{
    const ColorOpt *col = &COLORS[p->color];
    int ch = col->mono ? 1 : 3;
    int levels = (p->dither == DITHER_FS1 || p->dither == DITHER_BAYER1) ? 2 :
                 (p->dither == DITHER_FS2 || p->dither == DITHER_BAYER2) ? 4 : 0;
    bool fs = p->dither == DITHER_FS1 || p->dither == DITHER_FS2;
    int step = levels ? 255 / (levels - 1) : 0;

    int *errA = NULL, *errB = NULL;
    if (fs) {
        errA = calloc((size_t)(w + 2) * ch, sizeof(int));
        errB = calloc((size_t)(w + 2) * ch, sizeof(int));
        if (!errA || !errB) { free(errA); free(errB); return false; }
    }

    u8 lut[256];
    int k = 256 + p->contrast * 40;
    for (int v = 0; v < 256; v++) lut[v] = clamp8(128 + (((v - 128) * k + 128) >> 8));
    int ks = 256 + p->sat * 72;

    for (int y = 0; y < h; y++) {
        if ((y & 15) == 0) progress(pr, y, h);
        u8 *row = img + (size_t)y * w * 3;
        for (int x = 0; x < w; x++) {
            u8 *px = row + x * 3;
            int v[3] = { lut[px[0]], lut[px[1]], lut[px[2]] };
            if (col->mono) {
                v[0] = (77 * v[0] + 150 * v[1] + 29 * v[2] + 128) >> 8;
            } else {
                if (p->sat) {
                    int Y = (77 * v[0] + 150 * v[1] + 29 * v[2] + 128) >> 8;
                    for (int c = 0; c < 3; c++) v[c] = clamp8(Y + (((v[c] - Y) * ks) >> 8));
                }
                if (p->color)
                    for (int c = 0; c < 3; c++) v[c] = clamp8(div255(v[c] * col->mul[c]) + col->add[c]);
            }

            if (levels) {
                for (int c = 0; c < ch; c++) {
                    int val = v[c];
                    if (fs) val += (errA[(x + 1) * ch + c] + 8) >> 4;
                    else val += ((BAYER[y & 3][x & 3] * 2 + 1) * step >> 5) - step / 2;
                    int q = val <= 0 ? 0 : val >= 255 ? levels - 1 : div255(val * (levels - 1));
                    int out = q * step;
                    if (fs) {
                        int e = val - out;
                        errA[(x + 2) * ch + c] += e * 7;
                        errB[(x + 0) * ch + c] += e * 3;
                        errB[(x + 1) * ch + c] += e * 5;
                        errB[(x + 2) * ch + c] += e;
                    }
                    v[c] = out;
                }
            }

            if (col->mono) {
                int Y = v[0];
                for (int c = 0; c < 3; c++) px[c] = clamp8(div255(Y * col->mul[c]) + col->add[c]);
            } else {
                px[0] = (u8)v[0]; px[1] = (u8)v[1]; px[2] = (u8)v[2];
            }
        }
        if (fs) {
            int *t = errA; errA = errB; errB = t;
            memset(errB, 0, (size_t)(w + 2) * ch * sizeof(int));
        }
    }
    free(errA);
    free(errB);
    return true;
}


// Multicore versions of the upper functions
// The older versions are here mainly as a fallback in case we run out of memory
// Rows get split over workers instead of over a single core

// Row counter to keep track of progress
static void progressRows(Prog *pr, volatile int *done, int n, int h)
{
    int d = __atomic_add_fetch(done, n, __ATOMIC_RELAXED);
    progress(pr, d, h);
}

typedef struct {
    const u8 *src;
    u8 *dst;
    int w, h, rad, thr;
    u32 rc[26];
    Prog *pr;
    volatile int done;
} DenoiseJob;

static void denoiseRows(int y0, int y1, int slot, void *arg)
{
    (void)slot;
    DenoiseJob *j = (DenoiseJob *)arg;
    int w = j->w, h = j->h, rad = j->rad, thr = j->thr, stride = w * 3;
    const u8 *rows[5];
    for (int y = y0; y < y1; y++) {
        for (int k = -rad; k <= rad; k++) {
            int yy = y + k;
            if (yy < 0) yy = 0;
            if (yy >= h) yy = h - 1;
            rows[k + rad] = j->src + (size_t)yy * stride;
        }
        u8 *o = j->dst + (size_t)y * stride;
        const u8 *mid = rows[rad];
        // L/R edges repeat their columns, rest skip checks for it
        int xa = rad < w ? rad : w, xb = w - rad > xa ? w - rad : xa;
        for (int x = 0; x < w; x++) {
            const u8 *c = mid + x * 3;
            int c0 = c[0], c1 = c[1], c2 = c[2];
            int sr = 0, sg = 0, sb = 0, n = 0;
            if (x >= xa && x < xb) {
                for (int jj = 0; jj <= 2 * rad; jj++) {
                    const u8 *q = rows[jj] + (x - rad) * 3;
                    for (int dx = -rad; dx <= rad; dx++, q += 3) {
                        int d = iabs(q[0] - c0) + iabs(q[1] - c1) + iabs(q[2] - c2);
                        if (d <= thr) {
                            sr += q[0];
                            sg += q[1];
                            sb += q[2];
                            n++;
                        }
                    }
                }
            } else {
                for (int jj = 0; jj <= 2 * rad; jj++) {
                    const u8 *row = rows[jj];
                    for (int dx = -rad; dx <= rad; dx++) {
                        int xx = x + dx;
                        if (xx < 0) xx = 0;
                        else if (xx >= w) xx = w - 1;
                        const u8 *q = row + xx * 3;
                        int d = iabs(q[0] - c0) + iabs(q[1] - c1) + iabs(q[2] - c2);
                        if (d <= thr) {
                            sr += q[0];
                            sg += q[1];
                            sb += q[2];
                            n++;
                        }
                    }
                }
            }
            u32 m = j->rc[n];
            o[x * 3 + 0] = (u8)mulDiv((u32)(sr + (n >> 1)), m);
            o[x * 3 + 1] = (u8)mulDiv((u32)(sg + (n >> 1)), m);
            o[x * 3 + 2] = (u8)mulDiv((u32)(sb + (n >> 1)), m);
        }
    }
    progressRows(j->pr, &j->done, y1 - y0, h);
}

static bool denoise(u8 *img, int w, int h, int level, Prog *pr)
{
    static const u8 RAD[4] = { 0, 1, 2, 2 };
    static const u8 THR[4] = { 0, 30, 36, 54};
    size_t bytes = (size_t)w * h * 3;
    u8 *copy = malloc(bytes);
    if (!copy) return denoiseSerial(img, w, h, level, pr);
    memcpy(copy, img, bytes);
    DenoiseJob j = { .src = copy, .dst = img, .w = w, .h = h, .rad = RAD[level], .thr = THR[level], .pr = pr, .done = 0 };
    for (int i = 1; i < 26; i++) j.rc[i] = recip31((u32)i);
    parallelFor(h, 8, denoiseRows, &j);
    free(copy);
    return true;

}

typedef struct {
    u8 *img;
    u8 *ly;
    int w, h, amt;
    Prog *pr;
    volatile int done;
} SharpenJob;

static void lumaRows(int y0, int y1, int slot, void *arg)
{
    (void)slot;
    SharpenJob *j = (SharpenJob *)arg;
    for (int y = y0; y < y1; y++) {
        const u8 *s = j->img + (size_t)y * j->w * 3;
        u8 *l = j->ly + (size_t)y * j->w;
        for (int x = 0; x < j->w; x++) l[x] = (u8)luma(s + x * 3);
    }
}

static void sharpenRows(int y0, int y1, int slot, void *arg)
{
    (void)slot;
    SharpenJob *j = (SharpenJob *)arg;
    int w = j->w, h = j->h, amt = j->amt;
    for (int y = y0; y < y1; y++) {
        const u8 *a = j->ly + (size_t)(y > 0 ? y - 1 : 0) * w;
        const u8 *b = j->ly + (size_t)y * w;
        const u8 *c = j->ly + (size_t)(y < h - 1 ? y + 1 : h - 1) * w;
        u8 *o = j->img + (size_t)y * w * 3;
        for (int x = 0; x < w; x++) {
            int xl = x > 0 ? x - 1 : 0, xr = x < w - 1 ? x + 1 : w - 1;
            int blur = (a[xl] + 2 * a[x] + a[xr] + 2 * (b[xl] + 2 * b[x] + b[xr]) + c[xl] + 2 * c[x] + c[xr] + 8) >> 4;
            int d = b[x] - blur;
            if (iabs(d) < 3) continue;
            d = (d * amt) >> 2;
            o[x * 3 + 0] = clamp8(o[x * 3 + 0] + d);
            o[x * 3 + 1] = clamp8(o[x * 3 + 1] + d);
            o[x * 3 + 2] = clamp8(o[x * 3 + 2] + d);
        }
    }
    progressRows(j->pr, &j->done, y1 - y0, h);
}

static bool sharpen(u8 *img, int w, int h, int level, Prog *pr)
{
    static const u8 AMT[4] = { 0, 2, 4, 7 };
    u8 *ly = malloc((size_t)w * h);
    if (!ly) return sharpenSerial(img, w, h, level, pr);
    SharpenJob j = { .img = img, .ly = ly, .w = w, .h = h, .amt = AMT[level], .pr = pr, .done = 0 };
    parallelFor(h, 16, lumaRows, &j);
    parallelFor(h, 8, sharpenRows, &j);
    free(ly);
    return true;
}

typedef struct {
    u8 *img;
    int w, h;
    const PostOpts *p;
    u8 lut[256];
    Prog *pr;
    volatile int done;
} ToneJob;

static void toneRows(int y0, int y1, int slot, void *arg)
{
    (void)slot;
    ToneJob *j = (ToneJob *)arg;
    const PostOpts *p = j->p;
    const ColorOpt *col = &COLORS[p->color];
    int ch = col->mono ? 1 : 3;
    int levels = p->dither == DITHER_BAYER1 ? 2 : p->dither == DITHER_BAYER2 ? 4 : 0;
    int step = levels ? 255 / (levels - 1) : 0;
    int ks = 256 + p->sat * 72;
    for (int y = y0; y < y1; y++) {
        u8 *row = j->img + (size_t)y * j->w * 3;
        for (int x = 0; x < j->w; x++) {
            u8 *px = row + x * 3;
            int v[3] = { j->lut[px[0]], j->lut[px[1]], j->lut[px[2]] };
            if (col->mono) {
                v[0] = (77 * v[0] + 150 * v[1] + 29 * v[2] + 128) >> 8;
            } else {
                if (p->sat) {
                    int Y = (77 * v[0] + 150 * v[1] + 29 * v[2] + 128) >> 8;
                    for (int c = 0; c < 3; c++) v[c] = clamp8(Y + (((v[c] - Y) * ks) >> 8));
                }
                if (p->color)
                    for (int c = 0; c < 3; c++) v[c] = clamp8(div255(v[c] * col->mul[c]) + col->add[c]);
            }
            if (levels) {
                int off = ((BAYER[y & 3][x & 3] * 2 + 1) * step >> 5) - step / 2;
                for (int c = 0; c < ch; c++) {
                    int val = v[c] + off;
                    int q = val <= 0 ? 0 : val >= 255 ? levels - 1 : div255(val * (levels - 1));
                    v[c] = q * step;
                }
            }
            if (col->mono) {
                int Y = v[0];
                for (int c = 0; c < 3; c++) px[c] = clamp8(div255(Y * col->mul[c]) + col->add[c]);
            } else {
                px[0] = (u8)v[0]; px[1] = (u8)v[1]; px[2] = (u8)v[2];
            }
        }
    }
    progressRows(j->pr, &j->done, y1 - y0, j->h);
}

static bool tone(u8 *img, int w, int h, const PostOpts *p, Prog *pr)
{
    if (p->dither == DITHER_FS1 || p->dither == DITHER_FS2) return toneSerial(img, w, h, p, pr);
    ToneJob j = { .img = img, .w = w, .h = h, .p = p, .pr = pr, .done = 0 };
    int k = 256 + p->contrast * 40;
    for (int v = 0; v < 256; v++) j.lut[v] = clamp8(128 + (((v - 128) * k + 128) >> 8));
    parallelFor(h, 16, toneRows, &j);
    return true;
}


bool postProcess(u8 *rgb, int w, int h, const PostOpts *p, volatile int *pct)
{
    if (!rgb || w <= 0 || h <= 0 || !postActive(p)) return true;
    bool toneOn = p->color || p->contrast || p->sat || p->dither;
    Prog pr = { pct, 0, (p->denoise ? 1 : 0) + (p->sharpen ? 1 : 0) + (toneOn ? 1 : 0) };
    bool ok = true;
    if (p->denoise) { ok = denoise(rgb, w, h, p->denoise, &pr) && ok; pr.pass++; }
    if (p->sharpen) { ok = sharpen(rgb, w, h, p->sharpen, &pr) && ok; pr.pass++; }
    if (toneOn)     { ok = tone(rgb, w, h, p, &pr) && ok; pr.pass++; }
    if (pct) *pct = 100;
    return ok;
}
