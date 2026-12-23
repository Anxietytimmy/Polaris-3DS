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

// Row counter to keep track of progress
static void progressRows(Prog *pr, volatile int *done, int n, int h)
{
    int d = __atomic_add_fetch(done, n, __ATOMIC_RELAXED);
    progress(pr, d, h);
}

// Multicore versions of the upper functions
// Rows get split over workers instead of over a single core

// For neighbor filters, we cut image into bands which saves us a copy of the image
typedef struct Bands Bands;
typedef void (*BandRowFn)(const Bands *b, const u8 *const *rows, const int *ys, u8 *out, bool first, u8 *scratch);
struct Bands {
    u8 *img, *halo, *mem;
    int w, h, stride, rad, bands, thr, amt;
    size_t ringBytes, slotBytes, scratch;
    BandRowFn row;
    u32 rc[26];
    Prog *pr;
    volatile int done;
};

// Original rows y - rad .. y + rad, clamped at the image edges
static void bandRows(const Bands *b, const u8 *ring, int band, int s, int e, int y, const u8 **rows, int *ys)
{
    int rad = b->rad;
    size_t st = (size_t)b->stride;
    for (int k = -rad; k <= rad; k++) {
        int yy = y + k;
        if (yy < 0) yy = 0;
        if (yy >= b->h) yy = b->h - 1;
        const u8 *r;
        if (yy < s) r = b->halo + ((size_t)(band - 1) * 2 * rad + yy - (s - rad)) * st;
        else if (yy >= e) r = b->halo + ((size_t)band * 2 * rad + yy - (e - rad)) * st;
        else if (yy > y) r = b->img + (size_t)yy * st;
        else r = ring + (size_t)(yy % (rad + 1)) * st;
        rows[k + rad] = r;
        ys[k + rad] = yy;
    }
}

static void bandWork(int k0, int k1, int slot, void *arg)
{
    Bands *b = (Bands *)arg;
    u8 *ring = b->mem + (size_t)slot * b->slotBytes;
    u8 *scratch = ring + b->ringBytes;
    const u8 *rows[5];
    int ys[5];
    for (int band = k0; band < k1; band++) {
        int s = band * b->h / b->bands, e = (band + 1) * b->h / b->bands;
        for (int y = s; y < e; y++) {
            u8 *o = b->img + (size_t)y * b->stride;
            memcpy(ring + (size_t)(y % (b->rad + 1)) * b->stride, o, (size_t)b->stride);
            bandRows(b, ring, band, s, e, y, rows, ys);
            b->row(b, rows, ys, o, y == s, scratch);
        }
        progressRows(b->pr, &b->done, e - s, b->h);
    }
}

static bool runBands(Bands *b)
{
    int rad = b->rad;
    b->stride = b->w * 3;
    // + 4: 4 byte loads may read 1 past a row
    b->ringBytes = ((size_t)(rad + 1) * b->stride + 4 + 7) & ~(size_t)7;
    b->slotBytes = (b->ringBytes + b->scratch + 7) & ~(size_t)7;
    // One band and one ring when memory is short, same as one core
    for (int tries = 0; tries < 2; tries++) {
        int bands = tries ? 1 : b->h / 32;
        if (bands > 16) bands = 16;
        if (bands < 1) bands = 1;
        size_t halo = (size_t)(bands - 1) * 2 * rad * b->stride;
        u8 *mem = malloc(halo + (size_t)(bands > 1 ? WORKERS_SLOTS : 1) * b->slotBytes);
        if (!mem) continue;
        b->bands = bands;
        b->mem = mem;
        b->halo = mem + (size_t)(bands > 1 ? WORKERS_SLOTS : 1) * b->slotBytes;
        for (int k = 1; k < bands; k++)
            memcpy(b->halo + (size_t)(k - 1) * 2 * rad * b->stride, b->img + (size_t)(k * b->h / bands - rad) * b->stride, (size_t)2 * rad * b->stride);
        b->done = 0;
        if (bands > 1) parallelFor(bands, 1, bandWork, b);
        else bandWork(0, 1, 0, b);
        free(mem);
        return true;
    }
    return false;
}

// Denoising, averages pixels close in color although edges are left alone
static void denoiseRow(const Bands *b, const u8 *const *rows, const int *ys, u8 *o, bool first, u8 *scratch)
{
    (void)ys; (void)first; (void)scratch;
    int w = b->w, rad = b->rad, thr = b->thr;
    const u8 *mid = rows[rad];
    // L/R edges repeat, the rest skips checking, extra colum keeps 4 byte loads
    int xa = rad < w ? rad : w, xb = w - rad - 1 > xa ? w - rad - 1 : xa;
    for (int x = 0; x < w; x++) {
        const u8 *c = mid + x * 3;
        int sr, sg, sb, n = 0;
        if (x >= xa && x < xb) {
            // Use Usada8 to get color distance + R + B in one go
            u32 cw = load32(c) & 0xFFFFFFu, rb = 0, g = 0;
            for (int jj = 0; jj <= 2 * rad; jj++) {
                const u8 *q = rows[jj] + (x - rad) * 3;
                for (int dx = -rad; dx <= rad; dx++, q += 3) {
                    u32 qw = load32(q) & 0xFFFFFFu;
                    if (usad8(qw, cw, 0) <= (u32)thr) {
                        rb += qw & 0xFF00FFu;
                        g += (qw >> 8) & 0xFFu;
                        n++;
                    }
                }
            }
            sr = (int)(rb & 0xFFFFu); sg = (int)g; sb = (int)(rb >> 16);
        } else {
            int c0 = c[0], c1 = c[1], c2 = c[2];
            sr = sg = sb = 0;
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
        u32 m = b->rc[n];
        o[x * 3 + 0] = (u8)mulDiv((u32)(sr + (n >> 1)), m);
        o[x * 3 + 1] = (u8)mulDiv((u32)(sg + (n >> 1)), m);
        o[x * 3 + 2] = (u8)mulDiv((u32)(sb + (n >> 1)), m);
    }
}

static bool denoise(u8 *img, int w, int h, int level, Prog *pr)
{
    static const u8 RAD[4] = { 0, 1, 2, 2 };
    static const u8 THR[4] = { 0, 30, 36, 54};
    Bands b = { .img = img, .w = w, .h = h, .rad = RAD[level], .thr = THR[level], .row = denoiseRow, .pr = pr };
    for (int i = 1; i < 26; i++) b.rc[i] = recip31((u32)i);
    return runBands(&b);
}

// Sharpening, only on brightness values
// luma of 3 rows is kept per core, worked out only once
static void sharpenRow(const Bands *b, const u8 *const *rows, const int *ys, u8 *o, bool first, u8 *scratch)
{
    int w = b->w, amt = b->amt;
    int *tag = (int *)scratch;
    u8 *lbuf = scratch + 4 * sizeof(int);
    if (first) tag[0] = tag[1] = tag[2] = -1;
    const u8 *l[3];
    for (int k = 0; k < 3; k++) {
        int t = ys[k] % 3;
        u8 *d = lbuf + (size_t)t * w;
        if (tag[t] != ys[k]) {
            for (int x = 0; x < w; x++) d[x] = (u8)luma(rows[k] + x * 3);
            tag[t] = ys[k];
        }
        l[k] = d;
    }
    const u8 *a = l[0], *bb = l[1], *c = l[2];
    for (int x = 0; x < w; x++) {
        int xl = x > 0 ? x - 1 : 0, xr = x < w - 1 ? x + 1 : w - 1;
        int blur = (a[xl] + 2 * a[x] + a[xr] + 2 * (bb[xl] + 2 * bb[x] + bb[xr]) + c[xl] + 2 * c[x] + c[xr] + 8) >> 4;
        int d = bb[x] - blur;
        if (iabs(d) < 3) continue;
        d = (d * amt) >> 2;
        o[x * 3 + 0] = clamp8(o[x * 3 + 0] + d);
        o[x * 3 + 1] = clamp8(o[x * 3 + 1] + d);
        o[x * 3 + 2] = clamp8(o[x * 3 + 2] + d);
    }
}

static bool sharpen(u8 *img, int w, int h, int level, Prog *pr)
{
    static const u8 AMT[4] = { 0, 2, 4, 7 };
    Bands b = { .img = img, .w = w, .h = h, .rad = 1, .amt = AMT[level], .row = sharpenRow, .pr = pr,
                .scratch = 4 * sizeof(int) + (size_t)3 * w };
    return runBands(&b);
}

// 4x4 dithering
static const u8 BAYER[4][4] = { { 0, 8, 2, 10 }, { 12, 4, 14, 6 }, { 3, 11, 1, 9 }, { 15, 7, 13, 5 } };

// Contrast, saturation, color mode and dithering
// mono brightness = brightness -> dither -> tint
// color tint -> dither per channel
// Floyd-Steinberg carries error along the rows, Bayer splits over all of them
// Per channel tables: pre = contrast, and color when there isn't a saturation step,
// post = color mode after saturation, tint = mono brightness to color
typedef struct {
    u8 *img;
    int w, h, ch, levels, step, ks;
    bool fs, mono, sat;
    int *errA, *errB;
    u8 pre[3][256], post[3][256], tint[3][256];
    Prog *pr;
    volatile int done;
} ToneJob;

static void toneRows(int y0, int y1, int slot, void *arg)
{
    (void)slot;
    ToneJob *j = (ToneJob *)arg;
    int ch = j->ch, levels = j->levels, step = j->step, ks = j->ks;
    for (int y = y0; y < y1; y++) {
        if (j->fs && (y & 15) == 0) progress(j->pr, y, j->h);
        u8 *row = j->img + (size_t)y * j->w * 3;
        int *errA = j->errA, *errB = j->errB;
        for (int x = 0; x < j->w; x++) {
            u8 *px = row + x * 3;
            int v[3] = { j->pre[0][px[0]], j->pre[1][px[1]], j->pre[2][px[2]] };
            if (j->mono) {
                v[0] = (77 * v[0] + 150 * v[1] + 29 * v[2] + 128) >> 8;
            } else if (j->sat) {
                int Y = (77 * v[0] + 150 * v[1] + 29 * v[2] + 128) >> 8;
                for (int c = 0; c < 3; c++) v[c] = j->post[c][clamp8(Y + (((v[c] - Y) * ks) >> 8))];
            }

            if (levels) {
                int off = ((BAYER[y & 3][x & 3] * 2 + 1) * step >> 5) - step / 2;
                for (int c = 0; c < ch; c++) {
                    int val = v[c];
                    if (j->fs) val += (errA[(x + 1) * ch + c] + 8) >> 4;
                    else val += off;
                    int q = val <= 0 ? 0 : val >= 255 ? levels - 1 : div255(val * (levels - 1));
                    int out = q * step;
                    if (j->fs) {
                        int e = val - out;
                        errA[(x + 2) * ch + c] += e * 7;
                        errB[(x + 0) * ch + c] += e * 3;
                        errB[(x + 1) * ch + c] += e * 5;
                        errB[(x + 2) * ch + c] += e;
                    }
                    v[c] = out;
                }
            }

            if (j->mono) {
                int Y = v[0];
                px[0] = j->tint[0][Y]; px[1] = j->tint[1][Y]; px[2] = j->tint[2][Y];
            } else {
                px[0] = (u8)v[0]; px[1] = (u8)v[1]; px[2] = (u8)v[2];
            }
        }
        if (j->fs) {
            j->errA = errB; j->errB = errA;
            memset(errA, 0, (size_t)(j->w + 2) * ch * sizeof(int));
        }
    }
    if (!j->fs) progressRows(j->pr, &j->done, y1 - y0, j->h);
}

static bool tone(u8 *img, int w, int h, const PostOpts *p, Prog *pr)
{
    const ColorOpt *col = &COLORS[p->color];
    ToneJob *j = malloc(sizeof *j);
    if (!j) return false;
    memset(j, 0, sizeof *j);
    j->img = img; j->w = w; j->h = h; j->pr = pr;
    j->mono = col->mono; j->sat = !col->mono && p->sat;
    j->ch = col->mono ? 1 : 3;
    j->levels = (p->dither == DITHER_FS1 || p->dither == DITHER_BAYER1) ? 2 :
                (p->dither == DITHER_FS2 || p->dither == DITHER_BAYER2) ? 4 : 0;
    j->fs = p->dither == DITHER_FS1 || p->dither == DITHER_FS2;
    j->step = j->levels ? 255 / (j->levels - 1) : 0;
    j->ks = 256 + p->sat * 72;

    int k = 256 + p->contrast * 40;
    for (int v = 0; v < 256; v++) {
        u8 l = clamp8(128 + (((v - 128) * k + 128) >> 8));
        for (int c = 0; c < 3; c++) {
            u8 cv = p->color ? clamp8(div255(v * col->mul[c]) + col->add[c]) : (u8)v;
            j->tint[c][v] = clamp8(div255(v * col->mul[c]) + col->add[c]);
            j->post[c][v] = cv;
            j->pre[c][v] = l;
        }
    }
    // Contrast and color in one lookup if saturation isn't used
    if (!j->mono && !j->sat)
        for (int c = 0; c < 3; c++)
            for (int v = 0; v < 256; v++) j->pre[c][v] = j->post[c][j->pre[c][v]];

    bool ok = true;
    if (j->fs) {
        j->errA = calloc((size_t)(w + 2) * j->ch, sizeof(int));
        j->errB = calloc((size_t)(w + 2) * j->ch, sizeof(int));
        if (j->errA && j->errB) toneRows(0, h, 0, j);
        else ok = false;
        free(j->errA);
        free(j->errB);
    } else {
        parallelFor(h, 16, toneRows, j);
    }
    free(j);
    return ok;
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
