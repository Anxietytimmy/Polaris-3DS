// 565 helpers shared by photo.c and hfralign.c
#ifndef POLARIS_PX565_H
#define POLARIS_PX565_H

#include <3ds.h>
#include "settings.h"

// 565 to 8 bit by repeating the top bits, (v << 3) | (v >> 2) and (v << 2) | (v >> 4)
// Converting Float to int is slower than just keeping a table
static const u8 E5[32] = {
    0, 8, 16, 24, 33, 41, 49, 57, 66, 74, 82, 90, 99, 107, 115, 123,
    132, 140, 148, 156, 165, 173, 181, 189, 198, 206, 214, 222, 231, 239, 247, 255,
};
static const u8 E6[64] = {
    0, 4, 8, 12, 16, 20, 24, 28, 32, 36, 40, 44, 48, 52, 56, 60,
    65, 69, 73, 77, 81, 85, 89, 93, 97, 101, 105, 109, 113, 117, 121, 125,
    130, 134, 138, 142, 146, 150, 154, 158, 162, 166, 170, 174, 178, 182, 186, 190,
    195, 199, 203, 207, 211, 215, 219, 223, 227, 231, 235, 239, 243, 247, 251, 255,
};

// n pixels of 565 into RGB8
static inline void row565(u8 *o, const u16 *s, int n)
{
    for (int x = 0; x < n; x++, o += 3) {
        u32 p = s[x];
        o[0] = E5[p >> 11]; o[1] = E6[(p >> 5) & 63]; o[2] = E5[p & 31];
    }
}

// Resampling into floats required a conversion to int
// Which isn't amazing, so now positions are fixed point
// Steps along rows are done in adds, and blend uses 11 bit weights within 1 level of float
#define FIX_ONE 4294967296.0
static inline s64 toFix(double v) { return (s64)(v * FIX_ONE + (v < 0 ? -0.5 : 0.5)); }
#define ROUND14(v) ((u8)(((v) + 8192) >> 14))

// Inverse of RCAM transform and output pixel step distance
typedef struct {
    double ia, ib, ic, id, tx, ty;
    s64 dU, dV;
} InvXf;

static inline void invXf(const Affine *m, InvXf *x)
{
    double det = (double)m->a * m->d - (double)m->b * m->c;
    x->ia = m->d / det; x->ib = -m->b / det; x->ic = -m->c / det; x->id = m->a / det;
    x->tx = m->tx; x->ty = m->ty;
    x->dU = toFix(x->ia);
    x->dV = toFix(x->ic);
}

// Output to be sampled
static inline void rowStart(const InvXf *x, int sx, int y, s64 *u, s64 *v)
{
    double dx = sx - x->tx, dy = y - x->ty;
    *u = toFix(x->ia * dx + x->ib * dy);
    *v = toFix(x->ic * dx + x->id * dy);
}

// Get samples of the camera
// Bilinear at u, v is 32.32 fixed point
// Samples are then scaled by 2^14 without rounding.
// Lerp across, then go down. halfs MUL
static inline bool sample565(const u16 *img, int w, int h, s64 u, s64 v, u32 out[3])
{
    if (u < 0 || v < 0 || u > ((s64)(w - 1) << 32) || v > ((s64)(h - 1) << 32))
    return false;
    int x0 = (int)(u >> 32), y0 = (int)(v >> 32);
    s32 fx = (s32)((u32)(u >> 21) & 2047), fy = (s32)((u32)(v >> 21) & 2047);
    const u16 *r0 = img + y0 * w + x0;
    int sx = x0 + 1 < w ? 1 : 0;
    const u16 *r1 = y0 + 1 < h ? r0 + w : r0;
    u32 p00 = r0[0], p10 = r0[sx], p01 = r1[0], p11 = r1[sx];
    // Weights add to 2^22, so everything fits fine.
    s32 a, b, t, d;
    a = E5[p00 >> 11]; b = E5[p10 >> 11]; t = (a << 11) + (b - a) * fx;
    a = E5[p01 >> 11]; b = E5[p11 >> 11]; d = (a << 11) + (b - a) * fx;
    out[0] = (u32)((t << 11) + (d - t) * fy) >> 8;
    a = E6[(p00 >> 5) & 63]; b = E6[(p10 >> 5) & 63]; t = (a << 11) + (b - a) * fx;
    a = E6[(p01 >> 5) & 63]; b = E6[(p11 >> 5) & 63]; d = (a << 11) + (b - a) * fx;
    out[1] = (u32)((t << 11) + (d - t) * fy) >> 8;
    a = E5[p00 & 31]; b = E5[p10 & 31]; t = (a << 11) + (b - a) * fx;
    a = E5[p01 & 31]; b = E5[p11 & 31]; d = (a << 11) + (b - a) * fx;
    out[2] = (u32)((t << 11) + (d - t) * fy) >> 8;
    return true;
}

// Sample to 8 bit
static inline bool get565(u8 *o, const u16 *img, int w, int h, s64 u, s64 v)
{
    u32 R[3];
    if (!sample565(img, w, h, u, v, R)) return false;
    o[0] = ROUND14(R[0]); o[1] = ROUND14(R[1]); o[2] = ROUND14(R[2]);
    return true;
}

// Sample or black
static inline void put565(u8 *o, const u16 *img, int w, int h, s64 u, s64 v)
{
    if (!get565(o, img, w, h, u, v)) o[0] = o[1] = o[2] = 0;
}

#endif
