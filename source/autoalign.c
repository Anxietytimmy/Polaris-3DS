// Look man i am insane and I love it but 1500 lines that can be split is easier to explain to the psych ward
// Measures the displacement between two areas in the camera, and extends/shrinks fov according to distance

#include <3ds.h>
#include <stdio.h>
#include "autoalign.h"

#define AA_MAX_W 256
#define AA_MAX_H 192
static u8 aaL[AA_MAX_W * AA_MAX_H], aaR[AA_MAX_W * AA_MAX_H];


// (r*2 + g + b in 565 -> 156)
static void downsampleLuma(const u16 *src, int w, int ds, int sw, int sh, u8 *dst)
{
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
            dst[y * sw + x] = (u8)(sum / (u32)(ds * ds));
        }
}

// fit 4 sub pixels into one
static float subPixel(u32 cm, u32 c0, u32 cp)
{
    float denom = (float)cm - 2.0f * (float)c0 + (float)cp;
    return denom > 0.0f ? 0.5f * ((float)cm - (float)cp) / denom : 0.0f;
}

// m8 this is pure dementia
AlignResult runAutoAlign(const u16 *left, const u16 *right, int w, int h, float focalPx, float baselineMm)
{
    AlignResult res = { false, 0.0f, 0.0f, "" };
    u64 t0 = svcGetSystemTick();
    int ds = w / 160; if (ds < 1) ds = 1;
    while (w / ds > AA_MAX_W || h / ds > AA_MAX_H) ds++;
    int sw = w / ds, sh = h / ds;

    // Invalidate GPU caches as the CPU cares about them now
    GSPGPU_InvalidateDataCache(left,  (u32)w * h * 2);
    GSPGPU_InvalidateDataCache(right, (u32)w * h * 2);
    downsampleLuma(left,  w, ds, sw, sh, aaL);
    downsampleLuma(right, w, ds, sw, sh, aaR);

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
        for (int x = x0; x < x1; x++) { u32 v = aaL[y * sw + x]; sum += v; sum2 += v * v; }
    float mean = (float)sum / npix;
    float var  = (float)sum2 / npix - mean * mean;
    if (var < 16.0f) { snprintf(res.msg, sizeof res.msg, " Auto align: not enough detail"); return res; }

    // Sum of differences for given values
    static u32 cost[MAX_NDY][MAX_NDX];
    u32 best = 0xFFFFFFFFu; int bdx = 0, bdy = 0;
    u64 total = 0; int count = 0;
    for (int dy = -dyR; dy <= dyR; dy++)
        for (int dx = minDx; dx <= maxDx; dx++) {
            u32 c = 0;
            for (int y = y0; y < y1; y++) {
                const u8 *lr = aaL + y * sw;
                const u8 *rr = aaR + (y - dy) * sw - dx;   // right pixel that lands on (x, y)
                for (int x = x0; x < x1; x++) {
                    int d = (int)lr[x] - (int)rr[x];
                    c += (u32)(d < 0 ? -d : d);
                }
            }
            cost[dy + dyR][dx - minDx] = c;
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

void alignSetReference(const u16 *ref, int w, int h)
{
    int ds = w / 160; if (ds < 1) ds = 1;
    while (w / ds > AA_MAX_W || h / ds > AA_MAX_H) ds++;
    refW = w; refH = h; refDs = ds;
    refSw = w / ds; refSh = h / ds;
    GSPGPU_InvalidateDataCache(ref, (u32)w * h * 2);   
    downsampleLuma(ref, w, ds, refSw, refSh, aaL);
}

bool alignToReference(const u16 *img, int maxShiftPx, float *dx, float *dy)
{
    enum { MAX_R = 12 };   
    int ds = refDs, sw = refSw, sh = refSh;
    GSPGPU_InvalidateDataCache(img, (u32)refW * refH * 2);
    downsampleLuma(img, refW, ds, sw, sh, aaR);

    int r = maxShiftPx / ds;
    if (r < 2) r = 2;
    if (r > MAX_R) r = MAX_R;

    int x0 = r, x1 = sw - r, y0 = r, y1 = sh - r;
    if (x1 <= x0 || y1 <= y0) return false;

    static u32 cost[2 * MAX_R + 1][2 * MAX_R + 1];
    u32 best = 0xFFFFFFFFu; int bdx = 0, bdy = 0;
    u64 total = 0; int count = 0;
    for (int sy = -r; sy <= r; sy++)
        for (int sx = -r; sx <= r; sx++) {
            u32 c = 0;
            for (int y = y0; y < y1; y += 2) {
                const u8 *lr = aaL + y * sw;
                const u8 *ir = aaR + (y - sy) * sw - sx;   
                for (int x = x0; x < x1; x++) {
                    int d = (int)lr[x] - (int)ir[x];
                    c += (u32)(d < 0 ? -d : d);
                }
            }
            cost[sy + r][sx + r] = c;
            total += c; count++;
            if (c < best) { best = c; bdx = sx; bdy = sy; }
        }

    if (bdx == -r || bdx == r || bdy == -r || bdy == r) return false;
    if ((float)best > 0.92f * (float)total / count) { *dx = 0.0f; *dy = 0.0f; return true; }

    float fx = (float)bdx, fy = (float)bdy;
    fx += subPixel(cost[bdy + r][bdx + r - 1], cost[bdy + r][bdx + r], cost[bdy + r][bdx + r + 1]);
    fy += subPixel(cost[bdy + r - 1][bdx + r], cost[bdy + r][bdx + r], cost[bdy + r + 1][bdx + r]);
    *dx = fx * ds;
    *dy = fy * ds;
    return true;
}
