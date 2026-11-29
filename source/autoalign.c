// Look man i am insane and I love it but 1500 lines that can be split is easier to explain to the psych ward
// Measures the displacement between two areas in the camera, and extends/shrinks fov according to distance

#include <3ds.h>
#include <stdio.h>
#include <string.h>
#include "autoalign.h"
#include "settings.h"

#define AA_MAX_W 256
#define AA_MAX_H 192
static u8 aaL[AA_MAX_W * AA_MAX_H], aaR[AA_MAX_W * AA_MAX_H];

// Wouldn't be me without some A11 bullshit
static inline u32 sadRow(const u8 *a, const u8 *b, int n)
{
    u32 c0 = 0, c1 = 0;
    int x = 0;
#if defined(__arm__) && !defined(__thumb__)
    // Two totals so each usada8 doesn't wait on the one before it
    for (; x + 8 <= n; x += 8) {
        u32 a0, a1, b0, b1;
        memcpy(&a0, a + x, 4); memcpy(&a1, a + x + 4, 4);
        memcpy(&b0, b + x, 4); memcpy(&b1, b + x + 4, 4);
        __asm__("usada8 %0, %1, %2, %0" : "+r"(c0) : "r"(a0), "r"(b0));
        __asm__("usada8 %0, %1, %2, %0" : "+r"(c1) : "r"(a1), "r"(b1));
    }
    if (x + 4 <= n) {
        u32 va, vb;
        memcpy(&va, a + x, 4);
        memcpy(&vb, b + x, 4);
        __asm__("usada8 %0, %1, %2, %0" : "+r"(c0) : "r"(va), "r"(vb));
        x += 4;
    }
#endif
    for (; x < n; x++) {
        int d = (int)a[x] - (int)b[x];
        c0 += (u32)(d < 0 ? -d : d);
    }
    return c0 + c1;
}


// (r*2 + g + b in 565 -> 156)
static void downsampleLuma(const u16 *src, int w, int ds, int sw, int sh, u8 *dst)
{
    if ((ds & 1) == 0 && (w & 1) == 0 && ((uintptr_t)src & 3) == 0) {
        u32 m = recip31((u32)(ds * ds));
        for (int y = 0; y < sh; y++)
            for (int x = 0; x < sw; x++) {
                u32 acc = 0;
                for (int j = 0; j < ds; j++) {
                    const u16 *row = src + (y * ds + j) * w + x * ds;
                    for (int i = 0; i < ds; i += 2) {
                        u32 q;
                        memcpy(&q, row + i, 4);
                        acc += ((q >> 11) & 0x001F001Fu) * 2 + ((q >> 5) & 0x003F003Fu) + (q & 0x001F001Fu);
                    }
                }
                dst[y * sw + x] = (u8)mulDiv((acc & 0xFFFFu) + (acc >> 16), m);
            }
        return;
    }
    u32 m = recip31((u32)(ds * ds));
    for (int y = 0; y < sh; y++)
        for (int x = 0; x < sw; x++) {
            u32 sum = 0;
            for (int j = 0; j < ds; j++) {
                const u16 *row = src + (y * ds + j) * w + x * ds;
                for (int i = 0; i < ds; i++) {
                    u16 p = row[i];
                    sum += ((p >> 11) & 31) * 2 + ((p >> 5) & 63) + (p & 31);
                }
            }
            dst[y * sw + x] = (u8)mulDiv(sum, m);
        }
}

// out[k] += SAD(a, b - k) for k = 0..3
static inline void sadRow4(const u8 *a, const u8 *b, int n, u32 *out)
{
    u32 c0 = 0, c1 = 0, c2 = 0, c3 = 0;
    int x = 0;
#if defined(__arm__) && !defined(__thumb__)
    // 5 loads, then 4 usada8
    const u8 *pa = a, *pb = b, *end = a + (n & ~3);
    while (pa != end) {
        u32 va, v0, v1, v2, v3;
        __asm__("ldr    %[va], [%[pa]], #4\n\t"
                "ldr    %[v0], [%[pb]]\n\t"
                "ldr    %[v1], [%[pb], #-1]\n\t"
                "ldr    %[v2], [%[pb], #-2]\n\t"
                "ldr    %[v3], [%[pb], #-3]\n\t"
                "add    %[pb], %[pb], #4\n\t"
                "usada8 %[c0], %[va], %[v0], %[c0]\n\t"
                "usada8 %[c1], %[va], %[v1], %[c1]\n\t"
                "usada8 %[c2], %[va], %[v2], %[c2]\n\t"
                "usada8 %[c3], %[va], %[v3], %[c3]"
                : [c0] "+r"(c0), [c1] "+r"(c1), [c2] "+r"(c2), [c3] "+r"(c3),
                  [pa] "+r"(pa), [pb] "+r"(pb),
                  [va] "=&r"(va), [v0] "=&r"(v0), [v1] "=&r"(v1), [v2] "=&r"(v2), [v3] "=&r"(v3)
                : : "memory");
    }
    x = n & ~3;
#endif
    for (; x < n; x++) {
        int v = a[x], d;
        d = v - b[x];     c0 += (u32)(d < 0 ? -d : d);
        d = v - b[x - 1]; c1 += (u32)(d < 0 ? -d : d);
        d = v - b[x - 2]; c2 += (u32)(d < 0 ? -d : d);
        d = v - b[x - 3]; c3 += (u32)(d < 0 ? -d : d);
    }
    out[0] += c0; out[1] += c1; out[2] += c2; out[3] += c3;
}


// fit 4 sub pixels into one
static float subPixel(u32 cm, u32 c0, u32 cp)
{
    float denom = (float)cm - 2.0f * (float)c0 + (float)cp;
    return denom > 0.0f ? 0.5f * ((float)cm - (float)cp) / denom : 0.0f;
}

int alignDownsampleFactor(int w, int h)
{
    int ds = w / 160; if (ds < 1) ds = 1;
    while (w / ds > AA_MAX_W || h / ds > AA_MAX_H) ds++;
    return ds;
}

void alignDownsample(const u16 *src, int w, int h, u8 *dst)
{
    int ds = alignDownsampleFactor(w, h);
    downsampleLuma(src, w, ds, w / ds, h / ds, dst);
}



// m8 this is pure dementia
// oi its undemented now
AlignResult runAutoAlign(const u16 *left, const u16 *right, int w, int h, float focalPx, float baselineMm)
{
    u64 t0 = svcGetSystemTick();
    int ds = alignDownsampleFactor(w, h);
    int sw = w / ds, sh = h / ds;

    // Invalidate GPU caches as the CPU cares about them now
    GSPGPU_InvalidateDataCache(left,  (u32)w * h * 2);
    GSPGPU_InvalidateDataCache(right, (u32)w * h * 2);
    downsampleLuma(left,  w, ds, sw, sh, aaL);
    downsampleLuma(right, w, ds, sw, sh, aaR);
    return alignMeasureLuma(aaL, aaR, sw, sh, ds, w, focalPx, baselineMm, t0);
}

// Searches on shrunk image
AlignResult alignMeasureLuma(const u8 *L, const u8 *R, int sw, int sh, int ds, int w, float focalPx, float baselineMm, u64 t0)
{
    AlignResult res = { false, 0.0f, 0.0f, "" };
    // Search in a 130 pixel range.
    enum { MAX_NDX = 64, MAX_NDY = 17 };
    int minDx = -4;
    int maxDx = (130 * w / 640) / ds + 2;
    if (maxDx - minDx + 1 > MAX_NDX) maxDx = minDx + MAX_NDX - 1;
    int dyR = 8 / ds; if (dyR < 2) dyR = 2;
    if (2 * dyR + 1 > MAX_NDY) dyR = (MAX_NDY - 1) / 2;

    // Boundaries at right half of left image
    int x0 = sw / 2;  if (x0 < maxDx) x0 = maxDx;
    int x1 = sw + minDx;
    int y0 = dyR, y1 = sh - dyR;
    int npix = (x1 - x0) * (y1 - y0);
    if (npix <= 0) { snprintf(res.msg, sizeof res.msg, " Auto align: image too small"); return res; }

    // If there isn't enough detail, fockin say so
    u32 sum = 0; u64 sum2 = 0;
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) { u32 v = L[y * sw + x]; sum += v; sum2 += v * v; }
    float mean = (float)sum / npix;
    float var  = (float)sum2 / npix - mean * mean;
    if (var < 16.0f) { snprintf(res.msg, sizeof res.msg, " Auto align: not enough detail"); return res; }

    // Sum of differences for given values
    // Live align runs on a different core
    u32 cost[MAX_NDY][MAX_NDX];  
    memset(cost, 0, sizeof cost);
    int nx = x1 - x0;
    for (int y = y0; y < y1; y++) {
        const u8 *lr = L + y * sw + x0;
        for (int dy = -dyR; dy <= dyR; dy++) {
            const u8 *rr = R + (y - dy) * sw + x0;    // right pixel that lands on (x, y) is rr[-dx]
            u32 *c = cost[dy + dyR] - minDx;
            int dx = minDx;
            for (; dx + 3 <= maxDx; dx += 4)
                sadRow4(lr, rr - dx, nx, &c[dx]);
            for (; dx <= maxDx; dx++)
                c[dx] += sadRow(lr, rr - dx, nx);

        }
    }
    u32 best = 0xFFFFFFFFu; int bdx = 0, bdy = 0;
    u64 total = 0; int count = 0;
    for (int dy = -dyR; dy <= dyR; dy++)
        for (int dx = minDx; dx <= maxDx; dx++) {
            u32 c = cost[dy + dyR][dx - minDx];
            total += c; count++;
            if (c < best) { best = c; bdx = dx; bdy = dy; }
        }

    u32 ms = (u32)((svcGetSystemTick() - t0) / CPU_TICKS_PER_MSEC);


    // Given the average shift, find the best match
    if ((float)best > 0.85f * (float)total / count) {
        snprintf(res.msg, sizeof res.msg, " Auto align: no clear match");
        return res;
    }
    if (bdx == minDx) {
        snprintf(res.msg, sizeof res.msg, " Auto: no match (swap Left camera?)");
        return res;
    }
    if (bdx == maxDx) {
        snprintf(res.msg, sizeof res.msg, " Auto align: subject too close");
        return res;
    }

    float fx = (float)bdx, fy = (float)bdy;
    u32 *row = cost[bdy + dyR];
    fx += subPixel(row[bdx - minDx - 1], row[bdx - minDx], row[bdx - minDx + 1]);
    if (bdy > -dyR && bdy < dyR)
        fy += subPixel(cost[bdy + dyR - 1][bdx - minDx], row[bdx - minDx], cost[bdy + dyR + 1][bdx - minDx]);

    float dxFull = fx * ds, dyFull = fy * ds;
    res.ok = true;
    res.dx = dxFull;
    res.dy = dyFull;

    
    if (dxFull > 0.5f)
        snprintf(res.msg, sizeof res.msg, " Auto: %.1fpx dy%+.1f ~%.2fm (%lums)",
                 dxFull, dyFull, focalPx * baselineMm / dxFull / 1000.0f, (unsigned long)ms);
    else
        snprintf(res.msg, sizeof res.msg, " Auto: %.1fpx dy%+.1f far (%lums)",
                 dxFull, dyFull, (unsigned long)ms);
    return res;
}


// Align frame to frame for stacking in low light
static int refW, refH, refDs, refSw, refSh;

// Seperate autoalign and live align
static u8 stL[AA_MAX_W * AA_MAX_H], stR[AA_MAX_W * AA_MAX_H];
static u8 stL2[(AA_MAX_W / 2) * (AA_MAX_H / 2)], stR2[(AA_MAX_W / 2) * (AA_MAX_H / 2)];


// halve for coarse searching
static void halve(const u8 *src, int sw, int sh, u8 *dst)
{
    int hw = sw / 2, hh = sh / 2;
    for (int y = 0; y < hh; y++) {
        const u8 *r0 = src + 2 * y * sw, *r1 = r0 + sw;
        for (int x = 0; x < hw; x++)
            dst[y * hw + x] = (u8)((r0[2 * x] + r0[2 * x + 1] + r1[2 * x] + r1[2 * x + 1] + 2) >> 2);
    }
}

static u32 shiftCost(const u8 *ref, const u8 *img, int sw, int x0, int x1, int y0, int y1, int sx, int sy)
{
    u32 c = 0;
    for (int y = y0; y < y1; y += 2)
        c += sadRow(ref + y * sw + x0, img + (y - sy) * sw - sx + x0, x1 - x0);
    return c;
}




void alignSetReference(const u16 *ref, int w, int h)
{
    int ds = w / 160; if (ds < 1) ds = 1;
    while (w / ds > AA_MAX_W || h / ds > AA_MAX_H) ds++;
    refW = w; refH = h; refDs = ds;
    refSw = w / ds; refSh = h / ds;
    GSPGPU_InvalidateDataCache(ref, (u32)w * h * 2);   
    downsampleLuma(ref, w, ds, refSw, refSh, stL);
    halve(stL, refSw, refSh, stL2);
}

bool alignToReference(const u16 *img, int maxShiftPx, float *dx, float *dy)
{
    enum { MAX_R = 12 };   
    int ds = refDs, sw = refSw, sh = refSh;
    GSPGPU_InvalidateDataCache(img, (u32)refW * refH * 2);
    downsampleLuma(img, refW, ds, sw, sh, stR);

    int r = maxShiftPx / ds;
    if (r < 2) r = 2;
    if (r > MAX_R) r = MAX_R;

    int x0 = r, x1 = sw - r, y0 = r, y1 = sh - r;
    if (x1 <= x0 || y1 <= y0) return false;

    // Coarse: search the whole range on the half size image, every row
    int hw = sw / 2, hh = sh / 2, hr = (r + 1) / 2;
    halve(stR, sw, sh, stR2);
    int hx0 = hr, hx1 = hw - hr, hy0 = hr, hy1 = hh - hr;
    if (hx1 <= hx0 || hy1 <= hy0) return false;
    u32 best = 0xFFFFFFFFu; int cbx = 0, cby = 0;
    u64 total = 0; int count = 0;
    for (int sy = -hr; sy <= hr; sy++)
        for (int sx = -hr; sx <= hr; sx++) {
            u32 c = 0;
            for (int y = hy0; y < hy1; y++)
                c += sadRow(stL2 + y * hw + hx0, stR2 + (y - sy) * hw - sx + hx0, hx1 - hx0);
            total += c; count++;
            if (c < best) { best = c; cbx = sx; cby = sy; }
        }
    // No clear best shift (flat or dark scene): keep it unshifted, like before
    if ((float)best > 0.92f * (float)total / count) { *dx = 0.0f; *dy = 0.0f; return true; }

    // Fine: +-2 px around the coarse result at full size
    static u32 cost[2 * MAX_R + 1][2 * MAX_R + 1];
    best = 0xFFFFFFFFu;
    int bdx = 0, bdy = 0;
    for (int sy = 2 * cby - 2; sy <= 2 * cby + 2; sy++)
        for (int sx = 2 * cbx - 2; sx <= 2 * cbx + 2; sx++) {
            if (sx < -r || sx > r || sy < -r || sy > r) continue;
            u32 c = shiftCost(stL, stR, sw, x0, x1, y0, y1, sx, sy);
            cost[sy + r][sx + r] = c;
            if (c < best) { best = c; bdx = sx; bdy = sy; }
        }

    if (bdx == -r || bdx == r || bdy == -r || bdy == r) return false;

    // Neighbours for the sub pixel fit (one of them may be outside the +-2 window)
    #define COST_AT(X, Y) (((X) < 2 * cbx - 2 || (X) > 2 * cbx + 2 || (Y) < 2 * cby - 2 || (Y) > 2 * cby + 2) \
        ? shiftCost(stL, stR, sw, x0, x1, y0, y1, (X), (Y)) : cost[(Y) + r][(X) + r])
    u32 cL = COST_AT(bdx - 1, bdy), cR = COST_AT(bdx + 1, bdy);
    u32 cU = COST_AT(bdx, bdy - 1), cD = COST_AT(bdx, bdy + 1);
    #undef COST_AT

    float fx = (float)bdx, fy = (float)bdy;
    fx += subPixel(cL, best, cR);
    fy += subPixel(cU, best, cD);
    *dx = fx * ds;
    *dy = fy * ds;
    return true;
}
