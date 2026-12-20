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

#define HA_LOW_W 160      // measure at about this width
#define HA_STEP 8         // node spacing, low res pixels
#define HA_HALF 6         // block 12 x 12
#define HA_COARSE_RX 24   // search range at +-48 low res pixels, ~+-190 at 640 wide
#define HA_COARSE_RY 6
#define HA_VAR_MIN 2.0f   // blocks flatter than this take their neighbours' shift
#define HA_CONF 0.8f      // best match must be under this 
#define HA_NEAR_MS 45     // Discard threshold 
#define HA_MAX_LOW (256 * 192)

static bool enabled = true;
void hfrAlignEnable(bool on) { enabled = on; }
bool hfrAlignEnabled(void) { return enabled; }

static u8 E5[32], E6[64];
static void initTables(void)
{
    if (E5[31]) return;
    for (int i = 0; i < 64; i++) E6[i] = (u8)(i * 255 / 63);
    for (int i = 0; i < 32; i++) E5[i] = (u8)(i * 255 / 31);
}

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
static void lumaLow(const u16 *src, const Geo *g, u8 *dst)
{
    int ds = g->ds;
    u32 m = recip31((u32)(ds * ds * 4));
    for (int y = 0; y < g->sh; y++)
        for (int x = 0; x < g->sw; x++) {
            u32 acc = 0;
            for (int j = 0; j < ds; j++) {
                const u16 *p = src + (size_t)(y * ds + j) * g->w + x * ds;
                for (int i = 0; i < ds; i++) { u16 c = p[i]; acc += 2u * E5[c >> 11] + E6[(c >> 5) & 63] + E5[c & 31]; }
            }
            dst[y * g->sw + x] = (u8)mulDiv(acc, m);
        }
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

// Camera 2 low res luma, resampled into cam1
static void warpLow(const u8 *r2, const Geo *g, const Inv *v, u8 *dst)
{
    float ds = (float)g->ds;
    for (int b = 0; b < g->sh; b++)
        for (int a = 0; a < g->sw; a++) {
            float px = (a + 0.5f) * ds - 0.5f - v->tx, py = (b + 0.5f) * ds - 0.5f - v->ty;
            float qx = (v->ia * px + v->ib * py + 0.5f) / ds - 0.5f;
            float qy = (v->ic * px + v->id * py + 0.5f) / ds - 0.5f;
            if (qx < 0.0f) qx = 0.0f;
            if (qy < 0.0f) qy = 0.0f;
            if (qx > g->sw - 1.001f) qx = g->sw - 1.001f;
            if (qy > g->sh - 1.001f) qy = g->sh - 1.001f;
            int x0 = (int)qx, y0 = (int)qy;
            float fx = qx - x0, fy = qy - y0;
            const u8 *p = r2 + y0 * g->sw + x0;
            int x1 = x0 + 1 < g->sw ? 1 : 0, y1 = y0 + 1 < g->sh ? g->sw : 0;
            float top = p[0] + (p[x1] - p[0]) * fx, bot = p[y1] + (p[y1 + x1] - p[y1]) * fx;
            dst[b * g->sw + a] = (u8)(top + (bot - top) * fy + 0.5f);
        }
}

// Keep only detail
static void highPass(u8 *img, int sw, int sh, u16 *tmp)
{
    enum { R = 4 };
    u32 m = recip31((2 * R + 1) * (2 * R + 1));
    // Columns of 9 summed
    for (int x = 0; x < sw; x++) {
        u32 acc = 0;
        for (int k = -R; k <= R; k++) acc += img[(k < 0 ? 0 : k >= sh ? sh - 1 : k) * sw + x];
        for (int y = 0; y < sh; y++) {
            tmp[y * sw + x] = (u16)acc;
            int out = y - R < 0 ? 0 : y - R, in = y + R + 1 >= sh ? sh - 1 : y + R + 1;
            acc += img[in * sw + x];
            acc -= img[out * sw + x];
        }
    }
    // Then rows of those, take average
    for (int y = 0; y < sh; y++) {
        const u16 *t = tmp + y * sw;
        u8 *row = img + y * sw;
        u32 acc = 0;
        for (int k = -R; k <= R; k++) acc += t[k < 0 ? 0 : k >= sw ? sw - 1 : k];
        for (int x = 0; x < sw; x++) {
            int v = (int)row[x] - (int)mulDiv(acc, m);
            int out = x - R < 0 ? 0 : x - R, in = x + R + 1 >= sw ? sw - 1 : x + R + 1;
            acc += t[in];
            acc -= t[out];
            row[x] = (u8)(v < -64 ? 64 : v > 63 ? 191 : v + 128);
        }
    }
}

static inline u32 sadRow(const u8 *a, const u8 *b, int n)
{
    u32 c0 = 0, c1 = 0;
    int x = 0;
#if defined(__arm__) && !defined(__thumb__)
    for (; x + 8 <= n; x += 8) {
        u32 a0, a1, b0, b1;
        memcpy(&a0, a + x, 4); memcpy(&a1, a + x + 4, 4);
        memcpy(&b0, b + x, 4); memcpy(&b1, b + x + 4, 4);
        __asm__("usada8 %0, %1, %2, %0" : "+r"(c0) : "r"(a0), "r"(b0));
        __asm__("usada8 %0, %1, %2, %0" : "+r"(c1) : "r"(a1), "r"(b1));
    }
    if (x + 4 <= n) {
        u32 va, vb;
        memcpy(&va, a + x, 4); memcpy(&vb, b + x, 4);
        __asm__("usada8 %0, %1, %2, %0" : "+r"(c0) : "r"(va), "r"(vb));
        x += 4;
    }
#endif
    for (; x < n; x++) { int d = (int)a[x] - (int)b[x]; c0 += (u32)(d < 0 ? -d : d); }
    return c0 + c1;
}

static float parabola(u32 cm, u32 c0, u32 cp)
{
    float den = (float)cm - 2.0f * (float)c0 + (float)cp;
    if (den <= 0.0f) return 0.0f;
    float o = 0.5f * ((float)cm - (float)cp) / den;
    return o < -0.5f ? -0.5f : o > 0.5f ? 0.5f : o;
}

static void halve(const u8 *src, int sw, int sh, u8 *dst)
{
    int hw = sw / 2, hh = sh / 2;
    for (int y = 0; y < hh; y++) {
        const u8 *r0 = src + 2 * y * sw, *r1 = r0 + sw;
        for (int x = 0; x < hw; x++)
            dst[y * hw + x] = (u8)((r0[2 * x] + r0[2 * x + 1] + r1[2 * x] + r1[2 * x + 1] + 2) >> 2);
    }
}

// Low res per block shifts, as A(x) ~ B(x + s)
typedef struct {
    const u8 *A, *B, *Ah, *Bh;
    const Geo *g;
    float *dx, *dy;
    bool *ok;
} BlockJob;

#define NO_COST 0xFFFFFFFFu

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
            int cx = HA_HALF + i * HA_STEP, cy = HA_HALF + j * HA_STEP;   // node, low res
            int bx0 = cx - HA_HALF, by0 = cy - HA_HALF;

            // Enough detail?
            u32 s = 0, s2 = 0;
            for (int y = 0; y < side; y++) {
                const u8 *r = bj->A + (by0 + y) * sw + bx0;
                for (int x = 0; x < side; x++) { s += r[x]; s2 += (u32)r[x] * r[x]; }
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
            for (int yy = 0; yy < NY; yy++) {
                int sy = yy - HA_COARSE_RY;
                for (int xx = 0; xx < NX; xx++) {
                    int sx = xx - HA_COARSE_RX;
                    int wx = hx0 + sx, wy = hy0 + sy;
                    if (wx < 0 || wy < 0 || wx + CB > hw || wy + CB > hh) continue;
                    u32 c = 0;
                    for (int y = 0; y < CB; y++)
                        c += sadRow(bj->Ah + (hy0 + y) * hw + hx0, bj->Bh + (wy + y) * hw + wx, CB);
                    total += c; count++;
                    if (c < best) { best = c; bx = sx; by = sy; }
                }
            }
            if (count < NX * NY / 3 || (float)best > HA_CONF * (float)total / count) continue;
            if (bx == -HA_COARSE_RX || bx == HA_COARSE_RX) continue;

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
} Work;

// Shift field of Cam2 (B, Bh) against reference from Cam1
static void measure(Work *w, const Geo *g, const u16 *ref, float *dx, float *dy)
{
    int n = g->gw * g->gh;
    lumaLow(ref, g, w->A);
    highPass(w->A, g->sw, g->sh, w->sums);
    halve(w->A, g->sw, g->sh, w->Ah);
    BlockJob bj = { w->A, w->B, w->Ah, w->Bh, g, w->dx, w->dy, w->ok };
    parallelFor(g->gh, 2, blockRows, &bj);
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
static bool hfrMeasure(const u16 *cam2, const u16 *prev, const u16 *next, float f, int w, int h, const Affine *xf, HfrField *out)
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

    initTables();
    Inv v;
    invert(xf, &v);
    // Cam2, shrunk then warped
    lumaLow(cam2, &g, r2);
    warpLow(r2, &g, &v, wk->B);
    highPass(wk->B, g.sw, g.sh, sums);
    halve(wk->B, g.sw, g.sh, wk->Bh);

    if (prev) measure(wk, &g, prev, px, py);
    if (next) measure(wk, &g, next, nx, ny);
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

#define FIX_ONE 4294967296.0
static inline s64 toFix(double v) { return (s64)(v * FIX_ONE + (v < 0 ? -0.5 : 0.5)); }
#define ROUND14(v) ((u8)(((v) + 8192) >> 14))

// Bilinear at 32.32 u, v, results scaled by 2^14
static inline bool sample565(const u16 *img, int w, int h, s64 u, s64 v, u32 out[3])
{
    if (u < 0 || v < 0 || u > ((s64)(w - 1) << 32) || v > ((s64)(h - 1) << 32)) return false;
    int x0 = (int)(u >> 32), y0 = (int)(v >> 32);
    u32 fx = (u32)(u >> 21) & 2047, fy = (u32)(v >> 21) & 2047;
    const u16 *r0 = img + y0 * w + x0;
    int sx = x0 + 1 < w ? 1 : 0;
    const u16 *r1 = y0 + 1 < h ? r0 + w : r0;
    u32 p00 = r0[0], p10 = r0[sx], p01 = r1[0], p11 = r1[sx];
    u32 w00 = (2048 - fx) * (2048 - fy), w10 = fx * (2048 - fy), w01 = (2048 - fx) * fy, w11 = fx * fy;
    out[0] = (E5[p00 >> 11] * w00 + E5[p10 >> 11] * w10 + E5[p01 >> 11] * w01 + E5[p11 >> 11] * w11) >> 8;
    out[1] = (E6[(p00 >> 5) & 63] * w00 + E6[(p10 >> 5) & 63] * w10 + E6[(p01 >> 5) & 63] * w01 + E6[(p11 >> 5) & 63] * w11) >> 8;
    out[2] = (E5[p00 & 31] * w00 + E5[p10 & 31] * w10 + E5[p01 & 31] * w01 + E5[p11 & 31] * w11) >> 8;
    return true;
}

typedef struct {
    const u16 *cam1, *cam2, *fill;
    const HfrField *f;
    int w, h, x0, ew;
    u8 *rgb;
    double ia, ib, ic, id, tx, ty;
    s64 dU, dV;
    const int *colI, *colW;
} DrawJob;

static void drawRows(int y0, int y1, int slot, void *arg)
{
    (void)slot;
    const DrawJob *d = (const DrawJob *)arg;
    const HfrField *f = d->f;
    s32 rowU[64], rowV[64];
    for (int y = y0; y < y1; y++) {
        u8 *o = d->rgb + (size_t)y * d->ew * 3;
        if (d->cam1) {
            const u16 *l = d->cam1 + (size_t)y * d->w + d->x0;
            for (int x = 0; x < d->ew; x++, o += 3) { u16 p = l[x]; o[0] = E5[p >> 11]; o[1] = E6[(p >> 5) & 63]; o[2] = E5[p & 31]; }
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
        double px = d->x0 - d->tx, py = y - d->ty;
        s64 u = toFix(d->ia * px + d->ib * py), v = toFix(d->ic * px + d->id * py);
        const u16 *fl = d->fill ? d->fill + (size_t)y * d->w + d->x0 : NULL;
        for (int x = 0; x < d->ew; x++, o += 3, u += d->dU, v += d->dV) {
            s64 su = u, sv = v;
            if (f) {
                int i = d->colI[x], i1 = i + 1 < f->gw ? i + 1 : i;
                s32 t = d->colW[x];
                s32 du = rowU[i] + (s32)(((s64)(rowU[i1] - rowU[i]) * t) >> 8);
                s32 dv = rowV[i] + (s32)(((s64)(rowV[i1] - rowV[i]) * t) >> 8);
                su += (s64)du * 65536;
                sv += (s64)dv * 65536;
            }
            u32 R[3];
            if (sample565(d->cam2, d->w, d->h, su, sv, R)) { o[0] = ROUND14(R[0]); o[1] = ROUND14(R[1]); o[2] = ROUND14(R[2]); }
            else if (fl) { u16 p = fl[x]; o[0] = E5[p >> 11]; o[1] = E6[(p >> 5) & 63]; o[2] = E5[p & 31]; }   // past camera 2's edge
            else o[0] = o[1] = o[2] = 0;
        }
    }
}

// Crop Cam1, warp Cam2
static u8 *compose(const u16 *cam1, const u16 *cam2, const u16 *fill, const HfrField *f, int w, int h, const Affine *xf, int outX0, int outW, int *picW)
{
    int ew = outW - outX0;
    if (ew <= 0 || outX0 < 0 || outW > w || (!cam1 && !cam2)) return NULL;
    if (f && f->gw > 64) f = NULL;
    u8 *rgb = malloc((size_t)ew * h * 3);
    int *cols = f ? malloc(sizeof(int) * (size_t)ew * 2) : NULL;
    if (!rgb || (f && !cols)) { free(rgb); free(cols); return NULL; }
    initTables();
    DrawJob d = { cam1, cam2, fill, f, w, h, outX0, ew, rgb, 0, 0, 0, 0, 0, 0, 0, 0, cols, cols ? cols + ew : NULL };
    Inv v;
    invert(xf, &v);
    d.ia = v.ia; d.ib = v.ib; d.ic = v.ic; d.id = v.id; d.tx = v.tx; d.ty = v.ty;
    d.dU = toFix(v.ia); d.dV = toFix(v.ic);
    if (f) {
        int *ci = cols, *cw = cols + ew;
        for (int x = 0; x < ew; x++) {
            float fx = (outX0 + x - f->x0) / f->step;
            if (fx < 0.0f) fx = 0.0f;
            if (fx > f->gw - 1) fx = (float)(f->gw - 1);
            ci[x] = (int)fx;
            cw[x] = (int)((fx - ci[x]) * 256.0f);
        }
    }
    parallelFor(h, 8, drawRows, &d);
    free(cols);
    *picW = ew;
    return rgb;
}

// Nearest cam1 frame on one side of i, within threshold
static int neighbour(int i, int dir)
{
    for (int k = i + dir, steps = 0; k >= 0 && k < recCount() && steps < 3; k += dir, steps++) {
        u32 a = recTimeMs(i), b = recTimeMs(k);
        if ((a > b ? a - b : b - a) > HA_NEAR_MS) return -1;
        if (!recCam(k)) return k;
    }
    return -1;
}

u8 *hfrComposeRec(int i, int *picW, int *picH)
{
    const RecSetup *su = recSetup();
    const u16 *F = recLeft(i);
    if (!F) return NULL;
    *picH = su->h;
    if (!recCam(i)) return compose(F, NULL, NULL, NULL, su->w, su->h, &su->xf, su->outX0, su->outW, picW);

    int p = neighbour(i, -1), n = neighbour(i, +1);
    const u16 *fill = p >= 0 ? recLeft(p) : n >= 0 ? recLeft(n) : NULL;
    if (!enabled || (p < 0 && n < 0)) return compose(NULL, F, fill, NULL, su->w, su->h, &su->xf, su->outX0, su->outW, picW);

    float f = 0.5f;
    if (p >= 0 && n >= 0) {
        u32 tp = recTimeMs(p), tn = recTimeMs(n), t = recTimeMs(i);
        if (tn > tp) f = (float)(t - tp) / (float)(tn - tp);
        if (f < 0.1f) f = 0.1f;
        if (f > 0.9f) f = 0.9f;
    }
    HfrField *fld = malloc(sizeof *fld);
    bool ok = fld && hfrMeasure(F, p >= 0 ? recLeft(p) : NULL, n >= 0 ? recLeft(n) : NULL, f, su->w, su->h, &su->xf, fld);
    u8 *rgb = compose(NULL, F, fill, ok ? fld : NULL, su->w, su->h, &su->xf, su->outX0, su->outW, picW);
    free(fld);
    return rgb;
}
