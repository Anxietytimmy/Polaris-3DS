// PostFX filters

#include <stdlib.h>
#include <string.h>
#include "postfx.h"
#include "workers.h"
#include "simd.h"

static inline u8 clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : (u8)v; }
static inline u32 lumaW(u32 p) { return mulAdd16(lo16(p), 77 | 29 << 16, 150 * (p >> 8 & 255) + 128) >> 8; }

// Dividing on A11 is pain
static inline int div255(int v) { return (v + 128 + ((v + 128) >> 8)) >> 8; }
static inline int iabs(int v) { return v < 0 ? -v : v; }
// RGB8 rows into one word loads, the last byte reconstructed
static inline u32 loadRgb(const u8 *p) { return p[0] | (u32)p[1] << 8 | (u32)p[2] << 16; }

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
// Keep converted copies of rows y in scratch, prevents unecessary reads
typedef struct Bands Bands;
typedef void (*BandRowFn)(const Bands *b, const u8 *const *rows, int y, u8 *out, bool first, u8 *scratch);
struct Bands {
    u8 *img, *halo, *mem;
    int w, h, stride, rad, bands, thr, amt;
    size_t slotBytes, scratch;
    BandRowFn row;
    u32 rc[26];
    Prog *pr;
    volatile int done;
};

// Original rows y - rad .. y + rad, clamped at the image edges
// above y are already filtered, so just use scratch
static void bandRows(const Bands *b, int band, int s, int e, int y, const u8 **rows)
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
        else r = b->img + (size_t)yy * st;
        rows[k + rad] = r;
    }
}

static void bandWork(int k0, int k1, int slot, void *arg)
{
    Bands *b = (Bands *)arg;
    u8 *scratch = b->mem + (size_t)slot * b->slotBytes;
    const u8 *rows[5];
    for (int band = k0; band < k1; band++) {
        int s = band * b->h / b->bands, e = (band + 1) * b->h / b->bands;
        for (int y = s; y < e; y++) {
            bandRows(b, band, s, e, y, rows);
            b->row(b, rows, y, b->img + (size_t)y * b->stride, y == s, scratch);
        }
        progressRows(b->pr, &b->done, e - s, b->h);
    }
}

static bool runBands(Bands *b)
{
    int rad = b->rad;
    b->stride = b->w * 3;
    // Whole cache lines, so cores don't fight over one
    b->slotBytes = (b->scratch + 31) & ~(size_t)31;
    // 1 band/scratch when low mem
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
// 2*rad+1row aroudn y as 1 word per pixel. R | G << 8 | B << 16 | 1 << 24
// usada8 used for color distance
static void denoiseLoad(u32 *d, const u8 *p, int w, int rad)
{
    const u32 one = 1u << 24;
    u32 *o = d + rad;
    u32 l = loadRgb(p + (w - 1) * 3) | one;
    for (int x = 0; x < w - 1; x++, p += 3) o[x] = (load32(p) & 0xFFFFFFu) | one;
    o[w - 1] = l;
    for (int k = 0; k < rad; k++) { d[k] = o[0]; o[w + k] = l; }
}

// Add q if it's within thr of c
static inline void denoiseAdd(u32 q, u32 c, u32 thr, u32 *rb, u32 *gn)
{
#if defined(__arm__) && !defined(__thumb__)
    u32 d;
    __asm__("usad8 %2, %3, %4\n\tcmp %2, %5\n\tuxtab16ls %0, %0, %3\n\tuxtab16ls %1, %1, %3, ror #8"
            : "+r"(*rb), "+r"(*gn), "=&r"(d) : "r"(q), "r"(c), "r"(thr) : "cc");
#else
    if (usad8(q, c, 0) <= thr) { *rb = addLo16(*rb, q); *gn = addHi16(*gn, q); }
#endif
}

static void denoiseRow(const Bands *b, const u8 *const *rows, int y, u8 *o, bool first, u8 *scratch)
{
    const int w = b->w, rad = b->rad, n = 2 * rad + 1;
    const size_t st = (size_t)(w + 2 * rad);
    const u32 thr = (u32)b->thr;
    const u32 *rc = b->rc;
    u32 *ring = (u32 *)scratch;
    for (int k = first ? 0 : n - 1; k < n; k++) denoiseLoad(ring + (size_t)((y + k) % n) * st, rows[k], w, rad);
    const u32 *mid = ring + (size_t)((y + rad) % n) * st + rad;
    for (int x = 0; x < w; x++, o += 3) {
        const u32 c = mid[x];
        const u32 *q = ring + x;
        u32 rb = 0, gn = 0;
        if (rad == 1) {
            for (int j = 0; j < 3; j++, q += st) {
                u32 a0 = q[0], a1 = q[1], a2 = q[2];
                denoiseAdd(a0, c, thr, &rb, &gn); denoiseAdd(a1, c, thr, &rb, &gn); denoiseAdd(a2, c, thr, &rb, &gn);
            }
        } else {
            for (int j = 0; j < 5; j++, q += st) {
                u32 a0 = q[0], a1 = q[1], a2 = q[2];
                denoiseAdd(a0, c, thr, &rb, &gn); denoiseAdd(a1, c, thr, &rb, &gn); denoiseAdd(a2, c, thr, &rb, &gn);
                a0 = q[3]; a1 = q[4];
                denoiseAdd(a0, c, thr, &rb, &gn); denoiseAdd(a1, c, thr, &rb, &gn);
            }
        }
        u32 m = rc[gn >> 16], half = gn >> 17;
        o[0] = (u8)(((rb & 0xFFFF) + half) * m >> 18);
        o[1] = (u8)(((gn & 0xFFFF) + half) * m >> 18);
        o[2] = (u8)(((rb >> 16) + half) * m >> 18);
    }
}

static bool denoise(u8 *img, int w, int h, int level, Prog *pr)
{
    static const u8 RAD[4] = { 0, 1, 2, 2 };
    static const u8 THR[4] = { 0, 30, 36, 54};
    Bands b = { .img = img, .w = w, .h = h, .rad = RAD[level], .thr = THR[level], .row = denoiseRow, .pr = pr };
    b.scratch = (size_t)(2 * b.rad + 1) * (size_t)(w + 2 * b.rad) * 4;
    // at most 25 * 255 + 12. Divided, fits exact into 18b and 32b MUL
    for (int i = 1; i < 26; i++) b.rc[i] = (1u << 18) / (u32)i + 1u;
    return runBands(&b);
}

// Sharpening, only on brightness values
// luma of 3 rows is kept per core, worked out only once
static void lumaRow(u8 *d, const u8 *p, int w)
{
    for (int x = 0; x < w - 1; x++, p += 3) d[x] = (u8)lumaW(load32(p));
    d[w - 1] = (u8)lumaW(loadRgb(p));
}

static void sharpenRow(const Bands *b, const u8 *const *rows, int y, u8 *o, bool first, u8 *scratch)
{
    const int w = b->w, amt = b->amt;
    for (int k = first ? 0 : 2; k < 3; k++) lumaRow(scratch + (size_t)((y + k) % 3) * w, rows[k], w);
    const u8 *a = scratch + (size_t)(y % 3) * w, *bb = scratch + (size_t)((y + 1) % 3) * w, *c = scratch + (size_t)((y + 2) % 3) * w;
    // Sum colums once and slide, saves 6 loads per pixel
    int mid = bb[0], cur = a[0] + 2 * mid + c[0], prev = cur;
    for (int x = 0; x < w; x++, o += 3) {
        int nextMid = mid, next = cur;
        if (x < w - 1) { nextMid = bb[x + 1]; next = a[x + 1] + 2 * nextMid + c[x + 1]; }
        int d = mid - ((prev + 2 * cur + next + 8) >> 4);
        prev = cur; cur = next; mid = nextMid;
        if ((u32)(d + 2) < 5) continue;
        d = (d * amt) >> 2;
        if (x < w - 1) {
            // All 3CH at once, clamed to 0/255, 4th byte = + 0
            u32 v = load32(o), k = sat8(d < 0 ? -d : d) * 0x010101u;
            v = d < 0 ? uqsub8(v, k) : uqadd8(v, k);
            __builtin_memcpy(o, &v, 4);
        } else {
            o[0] = clamp8(o[0] + d);
            o[1] = clamp8(o[1] + d);
            o[2] = clamp8(o[2] + d);
        }
    }
}

static bool sharpen(u8 *img, int w, int h, int level, Prog *pr)
{
    static const u8 AMT[4] = { 0, 2, 4, 7 };
    Bands b = { .img = img, .w = w, .h = h, .rad = 1, .amt = AMT[level], .row = sharpenRow, .pr = pr,
                .scratch = (size_t)3 * w };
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
    s16 *err;
    u8 pre[3][256], post[3][256], tint[3][256];
    u8 quant[256];
    Prog *pr;
    volatile int done;
} ToneJob;

typedef struct { int e1, e2; } FsCh;   // error of x - 1 and x - 2
static inline int fsPixel(FsCh *f, s16 *err, int ch, int v, const u8 *quant)
{
    int val = v + ((err[0] + 7 * f->e1 + 8) >> 4);
    int out = quant[sat8(val)], e = val - out;
    err[-ch] = (s16)(3 * e + 5 * f->e1 + f->e2);
    f->e2 = f->e1; f->e1 = e;
    return out;
}

// One copy per kind, flags are constants so nothing gets checked per pixel
enum { D_NONE, D_BAYER, D_FS };
static inline __attribute__((always_inline)) void toneSpan(const ToneJob *j, int y0, int y1, bool mono, bool sat, int dither)
{
    const int w = j->w, h = j->h, ks = j->ks, step = j->step;
    const u8 *p0 = j->pre[0], *p1 = j->pre[1], *p2 = j->pre[2];
    const u8 *t0 = mono ? j->tint[0] : j->post[0], *t1 = mono ? j->tint[1] : j->post[1], *t2 = mono ? j->tint[2] : j->post[2];
    const u8 *quant = j->quant;
    u8 *px = j->img + (size_t)y0 * w * 3;
    for (int y = y0; y < y1; y++) {
        if (dither == D_FS && (y & 15) == 0) progress(j->pr, y, h);
        int off[4];
        for (int k = 0; k < 4; k++) off[k] = ((BAYER[y & 3][k] * 2 + 1) * step >> 5) - step / 2;
        FsCh f0 = { 0, 0 }, f1 = { 0, 0 }, f2 = { 0, 0 };
        const int ch = mono ? 1 : 3;
        s16 *err = j->err + ch;
        for (int x = 0; x < w; x++, px += 3) {
            int a = px[0], b = px[1], c = px[2];
            a = p0[a]; b = p1[b]; c = p2[c];
            if (mono) a = (77 * a + 150 * b + 29 * c + 128) >> 8;
            else if (sat) {
                int Y = (77 * a + 150 * b + 29 * c + 128) >> 8;
                a = t0[sat8(Y + (((a - Y) * ks) >> 8))];
                b = t1[sat8(Y + (((b - Y) * ks) >> 8))];
                c = t2[sat8(Y + (((c - Y) * ks) >> 8))];
            }
            if (dither == D_BAYER) {
                int d = off[x & 3];
                a = quant[sat8(a + d)];
                if (!mono) { b = quant[sat8(b + d)]; c = quant[sat8(c + d)]; }
            } else if (dither == D_FS) {
                a = fsPixel(&f0, err, ch, a, quant);
                if (!mono) { b = fsPixel(&f1, err + 1, ch, b, quant); c = fsPixel(&f2, err + 2, ch, c, quant); }
                err += ch;
            }
            if (mono) { b = t1[a]; c = t2[a]; a = t0[a]; }
            px[0] = (u8)a; px[1] = (u8)b; px[2] = (u8)c;
        }
        if (dither == D_FS) {
            err[-ch] = (s16)(5 * f0.e1 + f0.e2);
            if (!mono) { err[1 - ch] = (s16)(5 * f1.e1 + f1.e2); err[2 - ch] = (s16)(5 * f2.e1 + f2.e2); }
        }
    }
}

static void toneRows(int y0, int y1, int slot, void *arg)
{
    (void)slot;
    ToneJob *j = (ToneJob *)arg;
    const int d = !j->levels ? D_NONE : j->fs ? D_FS : D_BAYER;
#define KIND(m, s) (d == D_NONE ? toneSpan(j, y0, y1, m, s, D_NONE) : d == D_FS ? toneSpan(j, y0, y1, m, s, D_FS) : toneSpan(j, y0, y1, m, s, D_BAYER))
    if (j->mono) KIND(true, false);
    else if (j->sat) KIND(false, true);
    else KIND(false, false);
#undef KIND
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
    for (int v = 0; v < 256 && j->levels; v++) j->quant[v] = (u8)(div255(v * (j->levels - 1)) * j->step);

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
        j->err = calloc((size_t)(w + 1) * j->ch, sizeof(s16));
        if (j->err) toneRows(0, h, 0, j);
        else ok = false;
        free(j->err);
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
