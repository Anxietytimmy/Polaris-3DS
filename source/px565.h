// 565 helpers shared by photo.c and hfralign.c
#ifndef POLARIS_PX565_H
#define POLARIS_PX565_H

#include <3ds.h>
#include "settings.h"
#include "simd.h"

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
// 4 at a time without tables, 2 per word, and 3 word stores instead of 12B ones
static inline void row565(u8 *o, const u16 *s, int n)
{
    u32 k8 = 0x00F800F8u, k4 = 0x00FC00FCu;
    __asm__("" : "+r"(k8), "+r"(k4));   // or GCC loads them again each time
    int x = 0;
    for (; x + 4 <= n; x += 4, s += 4, o += 12) {
        if (!(x & 12)) __builtin_prefetch(s + 48);
        u32 p = load32(s), q = load32(s + 2);
        u32 r0 = p >> 8 & k8, g0 = p >> 3 & k4, b0 = p << 3 & k8;
        u32 r1 = q >> 8 & k8, g1 = q >> 3 & k4, b1 = q << 3 & k8;
        // Top bits repeated, lo16 drops what the shift brings in from the other pixel
        r0 = lo16(r0 | r0 >> 5); g0 = lo16(g0 | g0 >> 6); b0 = lo16(b0 | b0 >> 5);
        r1 = lo16(r1 | r1 >> 5); g1 = lo16(g1 | g1 >> 6); b1 = lo16(b1 | b1 >> 5);
        u32 rg0 = r0 | g0 << 8, rg1 = r1 | g1 << 8;
        u32 w[3] = {
            zipBot16(rg0, b0) | r0 >> 16 << 24,
            rg0 >> 24 | b0 >> 8 | rg1 << 16,
            (b1 & 255) | rg1 >> 16 << 8 | b1 >> 16 << 24,
        };
        __builtin_memcpy(o, &w[0], 4); __builtin_memcpy(o + 4, &w[1], 4); __builtin_memcpy(o + 8, &w[2], 4);
    }
    for (; x < n; x++, o += 3, s++) {
        u32 p = *s;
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

// Bilinear of 2 top/bottom pixels, as fx/y are 11b weights
// pairs stay as one word, takes 3 ops and smuad takes 1 cycle
#define BLEND_K8 0x00F800F8u
#define BLEND_K4 0x00FC00FCu
static inline u32 wide5(u32 v) { return lo16(v | v >> 5); }
static inline u32 wide6(u32 v) { return lo16(v | v >> 6); }
static inline u32 lerpDown(u32 t, u32 d, s32 fy) { return (t << 11) + (u32)((s32)(d - t) * fy); }
static inline __attribute__((always_inline)) void blend565(u32 top, u32 bot, u32 fx, s32 fy, u32 k8, u32 k4, u32 out[3])
{
    u32 wx = (fx << 16) - fx + 2048;   // 2048 - fx | fx << 16
    out[0] = lerpDown(mul16x2(wide5(top >> 8 & k8), wx), mul16x2(wide5(bot >> 8 & k8), wx), fy);
    out[1] = lerpDown(mul16x2(wide6(top >> 3 & k4), wx), mul16x2(wide6(bot >> 3 & k4), wx), fy);
    out[2] = lerpDown(mul16x2(wide5(top << 3 & k8), wx), mul16x2(wide5(bot << 3 & k8), wx), fy);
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
    // Weights add to 2^22, so everything fits fine.
    blend565(r0[0] | (u32)r0[sx] << 16, r1[0] | (u32)r1[sx] << 16, (u32)fx, fy, BLEND_K8, BLEND_K4, out);
    out[0] >>= 8; out[1] >>= 8; out[2] >>= 8;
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

// Steps where 0 <= a + step * d < lim, cut down to what lo and hi already are
static inline void warpSpan(s64 a, s64 d, s64 lim, int *lo, int *hi)
{
    if (d < 0) { a = lim - 1 - a; d = -d; }
    if (a >= lim || (d == 0 && a < 0)) { *hi = *lo; return; }
    if (d == 0) return;
    s64 from = a < 0 ? (-a + d - 1) / d : 0, to = (lim - a + d - 1) / d;
    if (from > *lo) *lo = from < *hi ? (int)from : *hi;
    if (to < *hi) *hi = to > *lo ? (int)to : *lo;
}

// n pixels of put565. Checking the edges once per row leaves enough registers for everything else
static inline void warpRow(u8 *o, const u16 *img, int w, int h, s64 u, s64 v, s64 dU, s64 dV, int n)
{
    int lo = 0, hi = n, x = 0;
    warpSpan(u, dU, (s64)(w - 1) << 32, &lo, &hi);
    warpSpan(v, dV, (s64)(h - 1) << 32, &lo, &hi);
    for (; x < lo; x++, o += 3, u += dU, v += dV) put565(o, img, w, h, u, v);
    u32 k8 = BLEND_K8, k4 = BLEND_K4;
    __asm__("" : "+r"(k8), "+r"(k4));
    for (; x < hi; x++, o += 3, u += dU, v += dV) {
        const u16 *p = img + (int)(v >> 32) * w + (int)(u >> 32);
        u32 top = load32(p), bot = load32(p + w), c[3];
        blend565(top, bot, (u32)u >> 21, (s32)((u32)v >> 21), k8, k4, c);
        // >> 8 and ROUND14 in one
        o[0] = (u8)((c[0] + (1u << 21)) >> 22);
        o[1] = (u8)((c[1] + (1u << 21)) >> 22);
        o[2] = (u8)((c[2] + (1u << 21)) >> 22);
    }
    for (; x < n; x++, o += 3, u += dU, v += dV) put565(o, img, w, h, u, v);
}

#endif
