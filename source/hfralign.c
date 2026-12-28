// Align 60fps in post
// Paralax is an issue and without it saved gifs become painful to look at
// Its not great, but we shrink to 160px, find shift, then match. 
// but its better.


#include <3ds.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#ifdef HA_DEBUG
#include <stdio.h>
#endif
#include "settings.h"
#include "framerec.h"
#include "workers.h"
#include "hfralign.h"
#include "photo.h"
#include "px565.h"
#include "simd.h"

#define HA_LOW_W 160      // measure at about this width
#define HA_STEP 8         // node spacing, low res pixels
#define HA_HALF 6         // block 12 x 12
#define HA_COARSE_RX 24   // search range at +-48 low res pixels, ~+-190 at 640 wide
#define HA_COARSE_RY 6
#define HA_VAR_MIN 2.0f   // blocks flatter than this take their neighbours' shift
#define HA_CONF 0.8f      // best match must be under this 
#define HA_NEAR_MS 45     // Discard threshold 
#define HA_MAX_LOW (256 * 192)
#define HA_MAX_SW (2 * HA_LOW_W)   // ds rounds down, so low res is always 1/2 target size

// Try a small window to align, faster than searching almost everything before
#ifndef HFR_SEEDED
#define HFR_SEEDED 1
#endif
#define HA_SEED_RX 4
#define HA_SEED_RY 2
#define HA_REFRESH 8
#define HA_SEED_NEAR 4    // only seed from a measurement of a cam2 frame at most this many frames away

static bool enabled = true;
static void refInit(void);
void hfrAlignEnable(bool on) { enabled = on; refInit(); }

// Low res geometry
typedef struct {
    int w, h, ds, sw, sh, gw, gh;
} Geo;

static void geoInit(Geo *g, int w, int h)
{
    g->w = w; g->h = h;
    g->ds = w / HA_LOW_W; if (g->ds < 1) g->ds = 1;
    while ((w / g->ds) * (h / g->ds) > HA_MAX_LOW) g->ds++;
    g->sw = w / g->ds; g->sh = h / g->ds;
    g->gw = g->sw >= 2 * HA_HALF ? (g->sw - 2 * HA_HALF) / HA_STEP + 1 : 0;
    g->gh = g->sh >= 2 * HA_HALF ? (g->sh - 2 * HA_HALF) / HA_STEP + 1 : 0;
    while (g->gw * g->gh > HA_MAX_NODES) { g->gw--; g->gh--; }
}

// ds x ds box average of (2R + G + B) / 4, 0..255
typedef struct { const u16 *src; const Geo *g; u8 *dst; } LumaJob;

// 2R + G + B of 565
static u32 LUMA[512];
static void lumaInit(void)
{
    for (int v = 0; v < 256; v++) {
        int gh = v & 7, gl = v >> 5;
        LUMA[v] = 2u * E5[v >> 3] + (u32)((gh << 5) | (gh >> 1));
        LUMA[256 + v] = (u32)(gl << 2) + E5[v & 31];
    }
}

// same avg for ds2/4, used in every size above 320 wide
// 2 pixels per word, at 2R + G + B, top bits repeated, sums are then guaranteed under 16b per half
static inline __attribute__((always_inline)) void lumaEven(const LumaJob *lj, int y0, int y1, const int ds)
{
    const int w = lj->g->w, sw = lj->g->sw, sh = ds == 4 ? 6 : 4;
    for (int y = y0; y < y1; y++) {
        const u16 *row = lj->src + (size_t)(y * ds) * w;
        u8 *o = lj->dst + (size_t)y * sw;
        u32 k5 = 0x001F001Fu, k6 = 0x003F003Fu;
        __asm__("" : "+r"(k5), "+r"(k6));
        for (int x = 0; x < sw; x++, row += ds) {
            const u16 *p = row;
            if (!(x * ds & 15)) for (int j = 0; j < ds; j++) __builtin_prefetch(row + j * w + 32);
            u32 acc = 0;
            for (int j = 0; j < ds; j++, p += w)
                for (int i = 0; i < ds; i += 2) {
                    u32 c = load32(p + i);
                    acc += (c >> 11 & k5) << 4;
                    acc += (c >> 5 & k6) << 2;
                    acc += (c & k5) << 3;
                    acc += c >> 12 & 0x000E000Eu;
                    acc += c >> 9 & 0x00030003u;
                    acc += c >> 2 & 0x00070007u;
                }
            o[x] = (u8)(((acc & 0xFFFF) + (acc >> 16)) >> sh);
        }
    }
}

static void lumaRows(int y0, int y1, int slot, void *arg)
{
    (void)slot;
    const LumaJob *lj = (const LumaJob *)arg;
    if (lj->g->ds == 4) { lumaEven(lj, y0, y1, 4); return; }
    if (lj->g->ds == 2) { lumaEven(lj, y0, y1, 2); return; }
    const u16 *src = lj->src;
    const Geo *g = lj->g;
    u8 *dst = lj->dst;
    int ds = g->ds;
    u32 m = recip31((u32)(ds * ds * 4));
    const u32 *lh = LUMA, *ll = LUMA + 256;
    for (int y = y0; y < y1; y++)
        for (int x = 0; x < g->sw; x++) {
            u32 acc = 0;
            for (int j = 0; j < ds; j++) {
                const u16 *p = src + (size_t)(y * ds + j) * g->w + x * ds;
                for (int i = 0; i < ds; i++) { u32 c = p[i]; acc += lh[c >> 8] + ll[c & 255]; }
            }
            dst[y * g->sw + x] = (u8)mulDiv(acc, m);
        }
}

static void lumaLow(const u16 *src, const Geo *g, u8 *dst)
{
    // Barriers to handle building frames on 2 threads
    static volatile int ready;
    if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) { lumaInit(); __atomic_store_n(&ready, 1, __ATOMIC_RELEASE); }
    LumaJob j = { src, g, dst };
    parallelFor(g->sh, 4, lumaRows, &j);
}

// Inverse of xf
typedef struct { float ia, ib, ic, id, tx, ty; } Inv;
static void invert(const Affine *m, Inv *v)
{
    float det = m->a * m->d - m->b * m->c;
    if (fabsf(det) < 1e-6f) det = 1e-6f;
    v->ia = m->d / det; v->ib = -m->b / det; v->ic = -m->c / det; v->id = m->a / det;
    v->tx = m->tx; v->ty = m->ty;
}

// Cam 2 low res luma -> cam1
// Split over cores
typedef struct { const u8 *r2; const Geo *g; const Inv *v; u8 *dst; } WarpLowJob;
static inline __attribute__((always_inline)) void warpLowT(const u8 *r2, const Geo *g, const Inv *v, u8 *dst, bool pow2, int b0, int b1)
{
    // use locals so we don't reload per pixel for no reason
    const float ds = (float)g->ds, rds = 1.0f / ds, tx = v->tx, ty = v->ty, ib = v->ib, id = v->id;
    const int sw = g->sw, sh = g->sh;
    const float maxX = sw - 1.001f, maxY = sh - 1.001f;
    // Column transforms are the same per row
    float ca[HA_MAX_SW], cc[HA_MAX_SW];
    for (int a = 0; a < sw; a++) {
        float px = (a + 0.5f) * ds - 0.5f - tx;
        ca[a] = v->ia * px;
        cc[a] = v->ic * px;
    }
    for (int b = b0; b < b1; b++) {
        const float py = (b + 0.5f) * ds - 0.5f - ty, rx = ib * py, ry = id * py;
        u8 *o = dst + b * sw;
        for (int a = 0; a < sw; a++) {
            float qx = pow2 ? (ca[a] + rx + 0.5f) * rds - 0.5f : (ca[a] + rx + 0.5f) / ds - 0.5f;
            float qy = pow2 ? (cc[a] + ry + 0.5f) * rds - 0.5f : (cc[a] + ry + 0.5f) / ds - 0.5f;
            if (qx < 0.0f) qx = 0.0f;
            if (qy < 0.0f) qy = 0.0f;
            if (qx > maxX) qx = maxX;
            if (qy > maxY) qy = maxY;
            int x0 = (int)qx, y0 = (int)qy;
            float fx = qx - x0, fy = qy - y0;
            const u8 *p = r2 + y0 * sw + x0;
            int x1 = x0 + 1 < sw ? 1 : 0, y1 = y0 + 1 < sh ? sw : 0;
            int p00 = p[0], p10 = p[x1], p01 = p[y1], p11 = p[y1 + x1];
            float top = p00 + (p10 - p00) * fx, bot = p01 + (p11 - p01) * fx;
            o[a] = (u8)(top + (bot - top) * fy + 0.5f);
        }
    }
}

static void warpLowRows(int b0, int b1, int slot, void *arg)
{
    (void)slot;
    const WarpLowJob *j = (const WarpLowJob *)arg;
    if (!(j->g->ds & (j->g->ds - 1))) warpLowT(j->r2, j->g, j->v, j->dst, true, b0, b1);
    else warpLowT(j->r2, j->g, j->v, j->dst, false, b0, b1);
}

static void warpLow(const u8 *r2, const Geo *g, const Inv *v, u8 *dst)
{
    WarpLowJob j = { r2, g, v, dst };
    parallelFor(g->sh, 8, warpLowRows, &j);
}

// Keep only detail
// High pass -> 1/2, then split load over cores
enum { HP_R = 4 };
typedef struct { u8 *img; int sw, sh; u16 *tmp; u8 *half; } HighPassJob;

static void highPassCols(int x0, int x1, int slot, void *arg)
{
    (void)slot;
    const HighPassJob *j = (const HighPassJob *)arg;
    const int R = HP_R, sw = j->sw, sh = j->sh;
    const u8 *img = j->img;
    u16 *tmp = j->tmp;
    // Colums of 9 row by row summed
    // Each row is made of the above row, plus inoming rows, minus the outgoing row
    const int n = x1 - x0;
    u16 *t = tmp + x0;
    for (int x = 0; x < n; x++) {
        u32 acc = 0;
        for (int k = -R; k <= R; k++) acc += img[(k < 0 ? 0 : k >= sh ? sh - 1 : k) * sw + x0 + x];
        t[x] = (u16)acc;
    }
    for (int y = 0; y + 1 < sh; y++, t += sw) {
        const u8 *out = img + (y - R < 0 ? 0 : y - R) * sw + x0, *in = img + (y + R + 1 >= sh ? sh - 1 : y + R + 1) * sw + x0;
        int x = 0;
        for (; x + 4 <= n; x += 4) {
            u32 i = load32(in + x), o = load32(out + x);
            u32 d02 = sub16(lo16(i), lo16(o)), d13 = sub16(hi16(i), hi16(o));
            u32 a = add16(load32(t + x), zipBot16(d02, d13)), b = add16(load32(t + x + 2), zipTop16(d02, d13));
            __builtin_memcpy(t + sw + x, &a, 4);
            __builtin_memcpy(t + sw + x + 2, &b, 4);
        }
        for (; x < n; x++) t[sw + x] = (u16)(t[x] + in[x] - out[x]);
    }
}

static void highPassRows(int p0, int p1, int slot, void *arg)
{
    (void)slot;
    const HighPassJob *j = (const HighPassJob *)arg;
    const int R = HP_R, sw = j->sw, sh = j->sh, hw = sw / 2, hh = sh / 2;
    // x / 81 up to 81 * 255 fits in 22b, saves us long mul
    const u32 m = (1u << 22) / ((2 * R + 1) * (2 * R + 1)) + 1u;
    #define HP_PUT(x) do { int v_ = (int)row[x] - (int)(acc * m >> 22); row[x] = (u8)(v_ < -64 ? 64 : v_ > 63 ? 191 : v_ + 128); } while (0)
    // Then rows of those, take average
    for (int y = 2 * p0; y < 2 * p1 && y < sh; y++) {
        const u16 *t = j->tmp + y * sw;
        u8 *row = j->img + y * sw;
        u32 acc = 0;
        for (int k = -R; k <= R; k++) acc += t[k < 0 ? 0 : k >= sw ? sw - 1 : k];
        // Only the ends need their columns clamped
        int x = 0;
        const int left = R < sw ? R : sw, right = sw - R - 1;
        #define HP_EDGE(end) for (; x < (end); x++) { \
            HP_PUT(x); \
            acc += t[x + R + 1 >= sw ? sw - 1 : x + R + 1]; \
            acc -= t[x - R < 0 ? 0 : x - R]; }
        HP_EDGE(left)
        for (; x < right; x++) { HP_PUT(x); acc += t[x + R + 1]; acc -= t[x - R]; }
        HP_EDGE(sw)
        #undef HP_EDGE
        // Halve res
        if ((y & 1) && (y >> 1) < hh) halveRow(row - sw, row, hw, j->half + (y >> 1) * hw);
    }
    #undef HP_PUT
}

static void highPass(u8 *img, int sw, int sh, u16 *tmp, u8 *half)
{
    HighPassJob j = { img, sw, sh, tmp, half };
    parallelFor(sw, 16, highPassCols, &j);
    parallelFor((sh + 1) / 2, 4, highPassRows, &j);
}

static float parabola(u32 cm, u32 c0, u32 cp)
{
    float den = (float)cm - 2.0f * (float)c0 + (float)cp;
    if (den <= 0.0f) return 0.0f;
    float o = 0.5f * ((float)cm - (float)cp) / den;
    return o < -0.5f ? -0.5f : o > 0.5f ? 0.5f : o;
}

// Coarse result per node,
typedef struct {
    s8 bx[HA_MAX_NODES], by[HA_MAX_NODES];
    u32 mean[HA_MAX_NODES];   
    bool ok[HA_MAX_NODES];
} Seed;

// Low res per block shifts, as A(x) ~ B(x + s)
typedef struct {
    const u8 *A, *B, *Ah, *Bh;
    const Geo *g;
    float *dx, *dy;
    bool *ok;
    const Seed *seedIn;   // NULL =  full search everywhere
    Seed *seedOut;
    u32 phase;            // nodes which search the entire thing
} BlockJob;

#define NO_COST 0xFFFFFFFFu

// 8x8 SAD at 1/2 res
static inline u32 coarseCost(const u32 *ref, const u8 *b, int hw)
{
    u32 c0 = 0, c1 = 0;
    for (int y = 0; y < 8; y++, b += hw) {
        c0 = usad8(ref[2 * y], load32(b), c0);
        c1 = usad8(ref[2 * y + 1], load32(b + 4), c1);
    }
    return c0 + c1;
}

static void blockRows(int j0, int j1, int slot, void *arg)
{
    (void)slot;
    const BlockJob *bj = (const BlockJob *)arg;
    const Geo *g = bj->g;
    int sw = g->sw, sh = g->sh, hw = sw / 2, hh = sh / 2, side = 2 * HA_HALF;
    enum { NX = 2 * HA_COARSE_RX + 1, NY = 2 * HA_COARSE_RY + 1, CB = 8 };
    for (int j = j0; j < j1; j++)
        for (int i = 0; i < g->gw; i++) {
            int k = j * g->gw + i;
            bj->ok[k] = false;
            bj->seedOut->ok[k] = false;
            int cx = HA_HALF + i * HA_STEP, cy = HA_HALF + j * HA_STEP;   // node, low res
            int bx0 = cx - HA_HALF, by0 = cy - HA_HALF;

            // Enough detail?
            u32 s = 0, s2 = 0;
            for (int y = 0; y < side; y++) {
                const u8 *r = bj->A + (by0 + y) * sw + bx0;
                for (int x = 0; x < side; x += 4) {
                    u32 q = load32(r + x), l = lo16(q), h = hi16(q);
                    s = usad8(q, 0, s);
                    s2 = mulAdd16(h, h, mulAdd16(l, l, s2));
                }
            }
            float n = (float)(side * side), mean = s / n;
            if (s2 / n - mean * mean < HA_VAR_MIN) continue;

            // Coarse ie 8x8 @ 1/2
            int hx0 = cx / 2 - CB / 2, hy0 = cy / 2 - CB / 2;
            if (hx0 < 0) hx0 = 0;
            if (hy0 < 0) hy0 = 0;
            if (hx0 + CB > hw) hx0 = hw - CB;
            if (hy0 + CB > hh) hy0 = hh - CB;
            u32 best = NO_COST; u64 total = 0; int count = 0, bx = 0, by = 0;
            // 8x8 reference.
            u32 ref[2 * CB];
            for (int y = 0; y < CB; y++) {
                const u8 *a = bj->Ah + (hy0 + y) * hw + hx0;
                ref[2 * y] = load32(a);
                ref[2 * y + 1] = load32(a + 4);
            }
            // shift within ranges, fastest one used
            int sxLo = -HA_COARSE_RX, sxHi = HA_COARSE_RX, syLo = -HA_COARSE_RY, syHi = HA_COARSE_RY;
            if (hx0 + sxLo < 0) sxLo = -hx0;
            if (hx0 + sxHi + CB > hw) sxHi = hw - CB - hx0;
            if (hy0 + syLo < 0) syLo = -hy0;
            if (hy0 + syHi + CB > hh) syHi = hh - CB - hy0;
            int fullCount = (sxHi - sxLo + 1) * (syHi - syLo + 1);
            if (fullCount < NX * NY / 3) continue;

            // Seeded first
            const Seed *sd = bj->seedIn;
            bool seeded = false;
            u32 meanCost = 0;
            if (sd && sd->ok[k] && ((u32)k + bj->phase) % HA_REFRESH != 0) {
                int cand[2][2], nc = 0;
                cand[nc][0] = sd->bx[k]; cand[nc][1] = sd->by[k]; nc++;
                const Seed *so = bj->seedOut;
                if (i > 0 && so->ok[k - 1] && (so->bx[k - 1] != sd->bx[k] || so->by[k - 1] != sd->by[k])) {
                    cand[nc][0] = so->bx[k - 1]; cand[nc][1] = so->by[k - 1]; nc++;
                }
                u32 sb = NO_COST; int sbx = 0, sby = 0; bool inside = false;
                for (int c = 0; c < nc; c++) {
                    int xa = cand[c][0] - HA_SEED_RX, xb = cand[c][0] + HA_SEED_RX;
                    int ya = cand[c][1] - HA_SEED_RY, yb = cand[c][1] + HA_SEED_RY;
                    if (xa < sxLo) xa = sxLo;
                    if (xb > sxHi) xb = sxHi;
                    if (ya < syLo) ya = syLo;
                    if (yb > syHi) yb = syHi;
                    for (int sy = ya; sy <= yb; sy++) {
                        const u8 *brow = bj->Bh + (hy0 + sy) * hw + hx0;
                        for (int sx = xa; sx <= xb; sx++) {
                            u32 cc = coarseCost(ref, brow + sx, hw);
                            if (cc < sb) { sb = cc; sbx = sx; sby = sy; inside = sx > xa && sx < xb && sy > ya && sy < yb; }
                        }
                    }
                }
                if (inside && (float)sb <= HA_CONF * (float)sd->mean[k]) {
                    best = sb; bx = sbx; by = sby;
                    meanCost = sd->mean[k];
                    seeded = true;
                }
            }

            if (!seeded) {
            for (int sy = syLo; sy <= syHi; sy++) {
                const u8 *brow = bj->Bh + (hy0 + sy) * hw + hx0;
                int sx = sxLo;
                for (; sx < sxHi; sx += 2) {
                    const u8 *b = brow + sx;
                    u32 a0 = 0, a1 = 0, b0 = 0, b1 = 0;
                    for (int y = 0; y < CB; y++, b += hw) {
                        u32 r0 = ref[2 * y], r1 = ref[2 * y + 1];
                        a0 = usad8(r0, load32(b), a0);
                        a1 = usad8(r1, load32(b + 4), a1);
                        b0 = usad8(r0, load32(b + 1), b0);
                        b1 = usad8(r1, load32(b + 5), b1);
                    }
                    u32 ca = a0 + a1, cb = b0 + b1;
                    total += ca + cb; count += 2;
                    if (ca < best) { best = ca; bx = sx; by = sy; }
                    if (cb < best) { best = cb; bx = sx + 1; by = sy; }
                }
                if (sx == sxHi) {
                    u32 c = coarseCost(ref, brow + sx, hw);
                    total += c; count++;
                    if (c < best) { best = c; bx = sx; by = sy; }
                }
            }
            if (count < NX * NY / 3 || (float)best > HA_CONF * (float)total / count) continue;
            meanCost = (u32)(total / (u64)count);
            }
            if (bx == -HA_COARSE_RX || bx == HA_COARSE_RX) continue;
            bj->seedOut->bx[k] = (s8)bx;
            bj->seedOut->by[k] = (s8)by;
            bj->seedOut->mean[k] = meanCost;
            bj->seedOut->ok[k] = true;

            // Fine ie 12x12, low res +/-2, 2x coarse shift
            u32 cost[5][5];
            u32 fb = NO_COST; int fx = 2 * bx, fy = 2 * by;
            for (int dy = -2; dy <= 2; dy++)
                for (int dx = -2; dx <= 2; dx++) {
                    int sx = 2 * bx + dx, sy = 2 * by + dy;
                    int wx = bx0 + sx, wy = by0 + sy;
                    u32 c = NO_COST;
                    if (wx >= 0 && wy >= 0 && wx + side <= sw && wy + side <= sh) {
                        c = 0;
                        for (int y = 0; y < side; y++)
                            c += sadRow(bj->A + (by0 + y) * sw + bx0, bj->B + (wy + y) * sw + wx, side);
                    }
                    cost[dy + 2][dx + 2] = c;
                    if (c < fb) { fb = c; fx = sx; fy = sy; }
                }
            // Where'd all the time go
            if (fb == NO_COST) continue;
            int ix = fx - 2 * bx + 2, iy = fy - 2 * by + 2;
            float ox = 0.0f, oy = 0.0f;
            if (ix > 0 && ix < 4 && cost[iy][ix - 1] != NO_COST && cost[iy][ix + 1] != NO_COST) ox = parabola(cost[iy][ix - 1], fb, cost[iy][ix + 1]);
            if (iy > 0 && iy < 4 && cost[iy - 1][ix] != NO_COST && cost[iy + 1][ix] != NO_COST) oy = parabola(cost[iy - 1][ix], fb, cost[iy + 1][ix]);
            bj->dx[k] = fx + ox;
            bj->dy[k] = fy + oy;
            bj->ok[k] = true;
        }
}

static float median(float *v, int n)
{
    for (int i = 1; i < n; i++) { float t = v[i]; int j = i - 1; while (j >= 0 && v[j] > t) { v[j + 1] = v[j]; j--; } v[j + 1] = t; }
    return v[n / 2];
}

// Fill blocks, no data from others
static void fillField(float *dx, float *dy, bool *ok, int gw, int gh, float *tmp)
{
    int n = gw * gh, valid = 0;
    for (int k = 0; k < n; k++) valid += ok[k];
    // Unless theres enough data, shift once or not at all
    if (valid * 6 < n) {
        float mx = 0.0f, my = 0.0f;
        if (valid >= 3) {
            int c = 0;
            for (int k = 0; k < n; k++) if (ok[k]) tmp[c++] = dx[k];
            mx = median(tmp, c);
            c = 0;
            for (int k = 0; k < n; k++) if (ok[k]) tmp[c++] = dy[k];
            my = median(tmp, c);
        }
        for (int k = 0; k < n; k++) { dx[k] = mx; dy[k] = my; ok[k] = true; }
        return;
    }
    bool nok[HA_MAX_NODES];
    for (int pass = 0; pass < gw + gh && valid < n; pass++) {
        memcpy(nok, ok, (size_t)n);
        for (int j = 0; j < gh; j++)
            for (int i = 0; i < gw; i++) {
                int k = j * gw + i;
                if (ok[k]) continue;
                float sx = 0, sy = 0; int c = 0;
                for (int b = j - 1; b <= j + 1; b++)
                    for (int a = i - 1; a <= i + 1; a++) {
                        if (a < 0 || b < 0 || a >= gw || b >= gh || !ok[b * gw + a]) continue;
                        sx += dx[b * gw + a]; sy += dy[b * gw + a]; c++;
                    }
                if (c) { dx[k] = sx / c; dy[k] = sy / c; nok[k] = true; valid++; }
            }
        memcpy(ok, nok, (size_t)n);
    }
}

// 3x3 median
static void medianField(float *f, int gw, int gh, float *tmp)
{
    for (int j = 0; j < gh; j++)
        for (int i = 0; i < gw; i++) {
            float v[9]; int c = 0;
            for (int b = j - 1; b <= j + 1; b++)
                for (int a = i - 1; a <= i + 1; a++)
                    if (a >= 0 && b >= 0 && a < gw && b < gh) v[c++] = f[b * gw + a];
            tmp[j * gw + i] = median(v, c);
        }
    memcpy(f, tmp, sizeof(float) * (size_t)(gw * gh));
}

typedef struct {
    u8 *A, *B, *Ah, *Bh;
    u16 *sums;
    float dx[HA_MAX_NODES], dy[HA_MAX_NODES], tmp[HA_MAX_NODES];
    bool ok[HA_MAX_NODES];
    Seed seedIn, seedOut;
} Work;

// Cam 1 reference, between 2 cam2 frames
#define REF_CACHE 2
typedef struct { u32 serial, t; int idx, sw, sh; const u16 *ptr; u8 *A; u64 used; } RefEntry;
static RefEntry refCache[REF_CACHE];
static LightLock refLock;
static bool refLockInit;
static u64 refUse;
static void refInit(void) { if (!refLockInit) { LightLock_Init(&refLock); refLockInit = true; } }

// Same index throughout recording
static bool refGet(int idx, const u16 *ptr, const Geo *g, u8 *A, u8 *Ah)
{
    (void)ptr;
    size_t lo = (size_t)g->sw * g->sh, half = (size_t)(g->sw / 2) * (g->sh / 2);
    bool hit = false;
    LightLock_Lock(&refLock);
    for (int k = 0; k < REF_CACHE && !hit; k++) {
        RefEntry *e = &refCache[k];
        if (e->A && e->idx == idx && e->serial == recSerial() && e->t == recArrivalUs(idx) && e->sw == g->sw && e->sh == g->sh) {
            memcpy(A, e->A, lo);
            memcpy(Ah, e->A + lo, half);
            e->used = ++refUse;
            hit = true;
        }
    }
    LightLock_Unlock(&refLock);
    return hit;
}

static void refPut(int idx, const u16 *ptr, const Geo *g, const u8 *A, const u8 *Ah)
{
    size_t lo = (size_t)g->sw * g->sh, half = (size_t)(g->sw / 2) * (g->sh / 2);
    LightLock_Lock(&refLock);
    RefEntry *e = &refCache[0];
    for (int k = 1; k < REF_CACHE; k++) if (refCache[k].used < e->used) e = &refCache[k];
    if (e->A && (e->sw != g->sw || e->sh != g->sh)) { free(e->A); e->A = NULL; }
    if (!e->A) e->A = malloc((size_t)HA_MAX_LOW + (size_t)HA_MAX_LOW / 4);
    if (e->A) {
        memcpy(e->A, A, lo);
        memcpy(e->A + lo, Ah, half);
        e->idx = idx; e->ptr = ptr; e->serial = recSerial(); e->t = recArrivalUs(idx);
        e->sw = g->sw; e->sh = g->sh;
        e->used = ++refUse;
    }
    LightLock_Unlock(&refLock);
}

// Last measurement's coarse results.
static Seed seedStore;
static struct { bool valid; u32 serial; int cam2, gw, gh; } seedKey;
static u32 seedPhase;

static bool seedTake(int cam2, const Geo *g, Seed *out)
{
    bool ok = false;
    LightLock_Lock(&refLock);
    if (seedKey.valid && seedKey.serial == recSerial() && seedKey.gw == g->gw && seedKey.gh == g->gh &&
        abs(cam2 - seedKey.cam2) <= HA_SEED_NEAR) {
        memcpy(out, &seedStore, sizeof *out);
        ok = true;
    }
    LightLock_Unlock(&refLock);
    return ok;
}

static void seedKeep(int cam2, const Geo *g, const Seed *in)
{
    LightLock_Lock(&refLock);
    memcpy(&seedStore, in, sizeof seedStore);
    seedKey.valid = true; seedKey.serial = recSerial(); seedKey.cam2 = cam2; seedKey.gw = g->gw; seedKey.gh = g->gh;
    LightLock_Unlock(&refLock);
}

// Shift field of cam2 against cam1 reference
static void measure(Work *w, const Geo *g, const u16 *ref, int idx, int cam2, float *dx, float *dy)
{
    int n = g->gw * g->gh;
    if (!refGet(idx, ref, g, w->A, w->Ah)) {
        lumaLow(ref, g, w->A);
        highPass(w->A, g->sw, g->sh, w->sums, w->Ah);
        refPut(idx, ref, g, w->A, w->Ah);
    }
    bool haveSeed = HFR_SEEDED && seedTake(cam2, g, &w->seedIn);
    BlockJob bj = { w->A, w->B, w->Ah, w->Bh, g, w->dx, w->dy, w->ok, haveSeed ? &w->seedIn : NULL, &w->seedOut,
                    __atomic_fetch_add(&seedPhase, 1, __ATOMIC_RELAXED) };
    parallelFor(g->gh, 2, blockRows, &bj);
    seedKeep(cam2, g, &w->seedOut);
#ifdef HA_DEBUG
    { int v = 0; for (int k = 0; k < n; k++) v += w->ok[k]; fprintf(stderr, "valid %d/%d\n", v, n); }
#endif
    fillField(w->dx, w->dy, w->ok, g->gw, g->gh, w->tmp);
    medianField(w->dx, g->gw, g->gh, w->tmp);
    medianField(w->dy, g->gw, g->gh, w->tmp);
    memcpy(dx, w->dx, sizeof(float) * (size_t)n);
    memcpy(dy, w->dy, sizeof(float) * (size_t)n);
}

// Grid for Cam2 frame, from cam1 frames
static bool hfrMeasure(const u16 *cam2, int ci, const u16 *prev, int pi, const u16 *next, int ni, float f, int w, int h, const Affine *xf, HfrField *out)
{
    Geo g;
    geoInit(&g, w, h);
    if (g.gw < 2 || g.gh < 2) return false;
    int n = g.gw * g.gh;
    size_t lo = (size_t)g.sw * g.sh, half = (size_t)(g.sw / 2) * (g.sh / 2);
    Work *wk = malloc(sizeof *wk);
    u8 *buf = malloc(lo * 3 + half * 2);
    u16 *sums = malloc(lo * sizeof(u16));
    float *ax = malloc(sizeof(float) * HA_MAX_NODES * 4);
    if (!wk || !buf || !sums || !ax) { free(wk); free(buf); free(sums); free(ax); return false; }
    u8 *r2 = buf + 2 * lo;
    wk->A = buf; wk->B = buf + lo; wk->Ah = buf + 3 * lo; wk->Bh = wk->Ah + half; wk->sums = sums;
    float *px = ax, *py = ax + HA_MAX_NODES, *nx = ax + 2 * HA_MAX_NODES, *ny = ax + 3 * HA_MAX_NODES;

    Inv v;
    invert(xf, &v);
    // Cam2, shrunk then warped
    lumaLow(cam2, &g, r2);
    warpLow(r2, &g, &v, wk->B);
    highPass(wk->B, g.sw, g.sh, sums, wk->Bh);

    if (prev) measure(wk, &g, prev, pi, ci, px, py);
    if (next) measure(wk, &g, next, ni, ci, nx, ny);
    if (!prev) { f = 1.0f; px = nx; py = ny; }
    if (!next) { f = 0.0f; nx = px; ny = py; }

    // Blend by time, then turn into cam2 offsets
    float ds = (float)g.ds;
    out->gw = g.gw; out->gh = g.gh;
    out->step = HA_STEP * ds;
    out->x0 = HA_HALF * ds - 0.5f;
    out->y0 = HA_HALF * ds - 0.5f;
    for (int k = 0; k < n; k++) {
        float Dx = ((1.0f - f) * px[k] + f * nx[k]) * ds;
        float Dy = ((1.0f - f) * py[k] + f * ny[k]) * ds;
        out->du[k] = (s32)lroundf((v.ia * Dx + v.ib * Dy) * 65536.0f);
        out->dv[k] = (s32)lroundf((v.ic * Dx + v.id * Dy) * 65536.0f);
    }
    free(wk); free(buf); free(sums); free(ax);
    return true;
}

// Drawing

typedef struct {
    const u16 *cam1, *cam2, *fill;
    const HfrField *f;
    int w, h, x0, ew;
    u8 *rgb;
    InvXf xf;
    const int *colI, *colW, *segEnd;
    volatile int *done, *pct;
} DrawJob;

// Motion offset span pixel cap
#define SPAN 8

// 65536 / k scan steps
static const s32 RECIP16[SPAN] = { 0, 65536, 32768, 21845, 16384, 13107, 10923, 9362 };

// In order god nintendo WHY
// only use get565 on edges, and if pixels are within cam2 then don't
#ifndef HFR_PLD
#define HFR_PLD 1
#endif
static inline __attribute__((always_inline)) void warpSpanFast(const u16 *cam2, int w, s64 u, s64 v, s64 stepU, s64 stepV, int n, u8 *o)
{
    // 2x2 pixels
    u32 q[SPAN][3];
    if (HFR_PLD) {
        const u16 *r0 = cam2 + (s32)(v >> 32) * w + (s32)(u >> 32);
        __builtin_prefetch(r0 + 64);
        __builtin_prefetch(r0 + w + 64);
    }
    for (int k = 0; k < n; k++, u += stepU, v += stepV) {
        const u16 *r0 = cam2 + (s32)(v >> 32) * w + (s32)(u >> 32);
        q[k][0] = load32(r0);
        q[k][1] = load32(r0 + w);
        q[k][2] = ((u32)u >> 21) | ((u32)v >> 21) << 16;
    }
    u32 k8 = BLEND_K8, k4 = BLEND_K4;
    __asm__("" : "+r"(k8), "+r"(k4));   // stay in registers
    for (int k = 0; k < n; k++, o += 3) {
        u32 fr = q[k][2], c[3];
        blend565(q[k][0], q[k][1], fr & 0xFFFF, (s32)(fr >> 16), k8, k4, c);
        o[0] = (u8)((c[0] + (1u << 21)) >> 22);
        o[1] = (u8)((c[1] + (1u << 21)) >> 22);
        o[2] = (u8)((c[2] + (1u << 21)) >> 22);
    }
}

// Rows y0..y1-1 into out
static void drawBand(const DrawJob *d, int y0, int y1, u8 *out)
{
    const HfrField *f = d->f;
    const int ew = d->ew;
    s32 rowU[64], rowV[64];
    for (int y = y0; y < y1; y++) {
        u8 *o = out + (size_t)(y - y0) * ew * 3;
        if (d->cam1) {
            const u16 *l = d->cam1 + (size_t)y * d->w + d->x0;
            row565(o, l, ew);
            continue;
        }
        // Grid row for this line
        if (f) {
            float fy = (y - f->y0) / f->step;
            if (fy < 0.0f) fy = 0.0f;
            if (fy > f->gh - 1) fy = (float)(f->gh - 1);
            int j = (int)fy;
            s32 t = (s32)((fy - j) * 256.0f);
            int j1 = j + 1 < f->gh ? j + 1 : j;
            for (int i = 0; i < f->gw; i++) {
                s32 a = f->du[j * f->gw + i], b = f->du[j1 * f->gw + i];
                rowU[i] = a + (s32)(((s64)(b - a) * t) >> 8);
                a = f->dv[j * f->gw + i]; b = f->dv[j1 * f->gw + i];
                rowV[i] = a + (s32)(((s64)(b - a) * t) >> 8);
            }
        }
        s64 u, v;
        rowStart(&d->xf, d->x0, y, &u, &v);
        const s64 dU = d->xf.dU, dV = d->xf.dV;
        const u16 *fl = d->fill ? d->fill + (size_t)y * d->w + d->x0 : NULL;
        const u16 *cam2 = d->cam2;
        const int w = d->w, h = d->h;
        // Field offset at column x, 32.32
        #define FIELD_AT(x, ou, ov) do { \
            int i_ = d->colI[x], i1_ = i_ + 1 < f->gw ? i_ + 1 : i_; s32 t_ = d->colW[x]; \
            ou = (s64)(rowU[i_] + (s32)(((s64)(rowU[i1_] - rowU[i_]) * t_) >> 8)) * 65536; \
            ov = (s64)(rowV[i_] + (s32)(((s64)(rowV[i1_] - rowV[i_]) * t_) >> 8)) * 65536; } while (0)
        for (int x = 0; x < ew; ) {
            int n = ew - x < SPAN ? ew - x : SPAN;
            s64 su = u, sv = v, stepU = dU, stepV = dV;
            if (f) {
                if (n > d->segEnd[x] - x) n = d->segEnd[x] - x;
                // Span 1st and last pixel offset
                s64 au, av, bu, bv;
                FIELD_AT(x, au, av);
                su += au; sv += av;
                if (n > 1) {
                    FIELD_AT(x + n - 1, bu, bv);
                    stepU += ((bu - au) * RECIP16[n - 1]) >> 16;
                    stepV += ((bv - av) * RECIP16[n - 1]) >> 16;
                }
            }
            // Whole span, 1st and last pixel
            s64 lu = su + stepU * (n - 1), lv = sv + stepV * (n - 1);
            const s64 maxU = (s64)(w - 1) << 32, maxV = (s64)(h - 1) << 32;
            if (su >= 0 && lu >= 0 && sv >= 0 && lv >= 0 && su < maxU && lu < maxU && sv < maxV && lv < maxV) {
                warpSpanFast(cam2, w, su, sv, stepU, stepV, n, o);
                o += 3 * n;
                x += n;
                u += dU * n;
                v += dV * n;
                continue;
            }
            for (int k = 0; k < n; k++, o += 3, su += stepU, sv += stepV) {
                // Bilinear cam2 as 8bit RGB
                if (get565(o, cam2, w, h, su, sv)) continue;
                if (fl) row565(o, fl + x + k, 1);   // past camera 2's edge
                else o[0] = o[1] = o[2] = 0;
            }
            x += n;
            u += dU * n;
            v += dV * n;
        }
        #undef FIELD_AT
    }
}

static void drawRows(int y0, int y1, int slot, void *arg)
{
    (void)slot;
    const DrawJob *d = (const DrawJob *)arg;
    drawBand(d, y0, y1, d->rgb + (size_t)y0 * d->ew * 3);
    if (d->pct) __atomic_store_n(d->pct, __atomic_add_fetch(d->done, y1 - y0, __ATOMIC_RELAXED) * 100 / d->h, __ATOMIC_RELAXED);
}

static bool drawSetup(DrawJob *d, const u16 *cam1, const u16 *cam2, const u16 *fill, const HfrField *f, int w, int h, const Affine *xf,
                      int outX0, int outW, int **cols)
{
    int ew = outW - outX0;
    *cols = NULL;
    if (ew <= 0 || outX0 < 0 || outW > w || (!cam1 && !cam2)) return false;
    if (f && f->gw > 64) f = NULL;
    if (f) {
        *cols = malloc(sizeof(int) * (size_t)(ew + 1) * 3);
        if (!*cols) return false;
    }
    memset(d, 0, sizeof *d);
    d->cam1 = cam1; d->cam2 = cam2; d->fill = fill; d->f = f; d->w = w; d->h = h; d->x0 = outX0; d->ew = ew;
    d->colI = *cols; d->colW = *cols ? *cols + ew + 1 : NULL; d->segEnd = *cols ? *cols + 2 * (ew + 1) : NULL;
    invXf(xf, &d->xf);
    if (f) {
        int *ci = *cols, *cw = *cols + ew + 1, *se = *cols + 2 * (ew + 1);
        for (int x = 0; x <= ew; x++) {
            float fx = (outX0 + x - f->x0) / f->step;
            // Before 1st node and past final field
            int cell = fx < 0.0f ? -1 : (int)fx;
            if (fx < 0.0f) fx = 0.0f;
            if (fx > f->gw - 1) { fx = (float)(f->gw - 1); cell = f->gw - 1; }
            ci[x] = (int)fx;
            cw[x] = (int)((fx - ci[x]) * 256.0f);
            se[x] = cell;  
        }
        // segEnd[x]: first column in a different cell
        int end = ew + 1, cell = se[ew];
        for (int x = ew; x >= 0; x--) {
            if (se[x] != cell) { end = x + 1; cell = se[x]; }
            se[x] = end;
        }
    }
    return true;
}

// Crop Cam1, warp Cam2
u8 *hfrCompose(const u16 *cam1, const u16 *cam2, const u16 *fill, const HfrField *f, int w, int h, const Affine *xf, int outX0, int outW, int *picW,
               volatile int *done, volatile int *pct)
{
    DrawJob d;
    int *cols;
    if (!drawSetup(&d, cam1, cam2, fill, f, w, h, xf, outX0, outW, &cols)) return NULL;
    u8 *rgb = malloc((size_t)d.ew * h * 3);
    if (!rgb) { free(cols); return NULL; }
    d.rgb = rgb; d.done = done; d.pct = pct;
    parallelFor(h, 8, drawRows, &d);
    free(cols);
    *picW = d.ew;
    return rgb;
}

// Nearest cam1 frame on one side of i, within threshold
static int neighbour(int i, int dir)
{
    for (int k = i + dir, steps = 0; k >= 0 && k < recCount() && steps < 3; k += dir, steps++) {
        u32 a = recArrivalUs(i) / 1000, b = recArrivalUs(k) / 1000;
        if ((a > b ? a - b : b - a) > HA_NEAR_MS) return -1;
        if (!recCam(k)) return k;
    }
    return -1;
}

// Frame ready to be drawn + frames held while drawing + cam2 edge
struct HfrRows {
    DrawJob d;
    HfrField *fld;
    int *cols;
    RecView vf, vfill;
};

// Recorded frame px, NULL if gone
static const u16 *viewOf(int i, RecView *v)
{
    if (i < 0 || !recView(i, v)) { memset(v, 0, sizeof *v); v->pin = v->slot = -1; return NULL; }
    return v->px;
}

HfrRows *hfrRowsBegin(int i, int *picW, int *picH)
{
    const RecSetup *su = recSetup();
    HfrRows *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    const u16 *F = viewOf(i, &r->vf);
    r->vfill.pin = r->vfill.slot = -1;
    if (!F) { hfrRowsEnd(r); return NULL; }
    *picH = su->h;
    bool ok;
    if (!recCam(i)) ok = drawSetup(&r->d, F, NULL, NULL, NULL, su->w, su->h, &su->xf, su->outX0, su->outW, &r->cols);
    else {
        int p = neighbour(i, -1), n = neighbour(i, +1);
        const u16 *fill = viewOf(p >= 0 ? p : n, &r->vfill);
        bool measured = false;
        if (enabled && (p >= 0 || n >= 0)) {
            float f = 0.5f;
            if (p >= 0 && n >= 0) {
                u32 tp = recArrivalUs(p), tn = recArrivalUs(n), t = recArrivalUs(i);
                if (tn > tp) f = (float)(t - tp) / (float)(tn - tp);
                if (f < 0.1f) f = 0.1f;
                if (f > 0.9f) f = 0.9f;
            }
            r->fld = malloc(sizeof *r->fld);
            refInit();
            // Neighbour for measuring
            RecView vo;
            const u16 *P = p >= 0 ? fill : NULL, *N = n < 0 ? NULL : p >= 0 ? viewOf(n, &vo) : fill;
            measured = r->fld && hfrMeasure(F, i, P, p, N, n, f, su->w, su->h, &su->xf, r->fld);
            if (p >= 0 && n >= 0) recViewEnd(&vo);
        }
        ok = drawSetup(&r->d, NULL, F, fill, measured ? r->fld : NULL, su->w, su->h, &su->xf, su->outX0, su->outW, &r->cols);
    }
    if (!ok) { hfrRowsEnd(r); return NULL; }
    *picW = r->d.ew;
    return r;
}

void hfrRowsDraw(const HfrRows *r, int y0, int y1, u8 *out) { drawBand(&r->d, y0, y1, out); }

void hfrRowsEnd(HfrRows *r)
{
    if (!r) return;
    if (r->vf.px) recViewEnd(&r->vf);
    if (r->vfill.px) recViewEnd(&r->vfill);
    free(r->cols);
    free(r->fld);
    free(r);
}

u8 *hfrComposeRec(int i, int *picW, int *picH)
{
    HfrRows *r = hfrRowsBegin(i, picW, picH);
    if (!r) return NULL;
    u8 *rgb = picAlloc((size_t)r->d.ew * r->d.h * 3);
    if (rgb) {
        r->d.rgb = rgb;
        parallelFor(r->d.h, 8, drawRows, &r->d);
    }
    hfrRowsEnd(r);
    return rgb;
}
