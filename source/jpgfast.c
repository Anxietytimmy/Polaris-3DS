#include <3ds.h>
#include <string.h>
#include <math.h>
#include "jpgfast.h"
#include "jpgtab.h"
#include "simd.h"
#include "camgate.h"

// ---- Bits, the first ones on top. Bytes of FF need a 0 behind them

typedef struct { u8 *o; u32 acc; int left; } Bits;

static __attribute__((noinline)) u8 *stuffed(u8 *o, u32 w)
{
    for (int s = 24; s >= 0; s -= 8) {
        u8 c = (u8)(w >> s);
        *o++ = c;
        if (c == 255) *o++ = 0;
    }
    return o;
}
static inline __attribute__((always_inline)) void put(Bits *b, u32 v, int n)
{
    int left = b->left - n;
    if (left >= 0) b->acc |= v << left;
    else {
        u32 w = b->acc | v >> -left, t = ~w;
        if ((t - 0x01010101u) & w & 0x80808080u) b->o = stuffed(b->o, w);
        else { w = __builtin_bswap32(w); __builtin_memcpy(b->o, &w, 4); b->o += 4; }
        left += 32;
        b->acc = left < 32 ? v << left : 0;
    }
    b->left = left;
}

// ---- DCT on two columns at a time, 16 bits each

#if defined(__arm__) && !defined(__thumb__)
SIMD_OP2(mulLo, "smulwb %0, %1, %2")
SIMD_OP2(mulHi, "smulwt %0, %1, %2")
SIMD_OP2(uqsub16, "uqsub16 %0, %1, %2")
SIMD_OP2(addTop, "uxtah %0, %1, %2, ror #16")
SIMD_OP2(mulBot, "smulbb %0, %1, %2")
SIMD_OP2(mulBotTop, "smulbt %0, %1, %2")
static inline __attribute__((always_inline)) int coef(u32 r, int c, u32 half) { int t; __asm__("smlawb %0, %1, %2, %3" : "=r"(t) : "r"(r), "r"(c), "r"(half)); return t; }
#else
static inline u32 mulLo(u32 k, u32 x) { return (u32)(((s64)(s32)k * (s16)x) >> 16); }
static inline u32 mulHi(u32 k, u32 x) { return (u32)(((s64)(s32)k * (s16)(x >> 16)) >> 16); }
static inline u32 uqsub16(u32 a, u32 b)
{
    u32 l = (a & 0xFFFF) > (b & 0xFFFF) ? (a & 0xFFFF) - (b & 0xFFFF) : 0, h = a >> 16 > b >> 16 ? (a >> 16) - (b >> 16) : 0;
    return l | h << 16;
}
static inline u32 addTop(u32 a, u32 b) { return a + (b >> 16); }
static inline u32 mulBot(u32 a, u32 b) { return (u32)((s16)a * (s16)b); }
static inline u32 mulBotTop(u32 a, u32 b) { return (u32)((s16)a * (s16)(b >> 16)); }
static inline int coef(u32 r, int c, u32 half) { return (int)(((s64)(s32)r * (s16)c) >> 16) + (int)half; }
#endif
static inline __attribute__((always_inline)) u32 scale(u32 x, u32 k) { return zipBot16(mulLo(k, x), mulHi(k, x)); }
#define FIX(f) ((u32)((f) * 65536.0f + 0.5f))

// The same AAN steps as the photo encoder. Comes out transposed, so twice is a whole block
static void dctPass(const u32 *in, u32 *out)
{
    const u32 k7 = FIX(0.707106781f), k3 = FIX(0.382683433f), k5 = FIX(0.541196100f), k13 = FIX(1.306562965f);
    for (int c = 0; c < 4; c++, in++, out += 8) {
        u32 d0 = in[0], d7 = in[28], d1 = in[4], d6 = in[24];
        u32 t0 = add16(d0, d7), t7 = sub16(d0, d7), t1 = add16(d1, d6), t6 = sub16(d1, d6);
        u32 d2 = in[8], d5 = in[20], d3 = in[12], d4 = in[16];
        u32 t2 = add16(d2, d5), t5 = sub16(d2, d5), t3 = add16(d3, d4), t4 = sub16(d3, d4);
        u32 a = add16(t0, t3), b = sub16(t0, t3), e = add16(t1, t2), f = sub16(t1, t2);
        u32 o0 = add16(a, e), o4 = sub16(a, e), z1 = scale(add16(f, b), k7), o2 = add16(b, z1), o6 = sub16(b, z1);
        a = add16(t4, t5); e = add16(t5, t6); f = add16(t6, t7);
        u32 z5 = scale(sub16(a, f), k3), z2 = add16(scale(a, k5), z5), z4 = add16(scale(f, k13), z5), z3 = scale(e, k7);
        u32 z11 = add16(t7, z3), z13 = sub16(t7, z3);
        u32 o5 = add16(z13, z2), o3 = sub16(z13, z2), o1 = add16(z11, z4), o7 = sub16(z11, z4);
        out[0] = zipBot16(o0, o1); out[4] = zipTop16(o0, o1);
        out[1] = zipBot16(o2, o3); out[5] = zipTop16(o2, o3);
        out[2] = zipBot16(o4, o5); out[6] = zipTop16(o4, o5);
        out[3] = zipBot16(o6, o7); out[7] = zipTop16(o6, o7);
    }
}

static inline int sizeOf(int v, u32 *bits)
{
    int s = v >> 31, n = 32 - __builtin_clz((u32)((v ^ s) - s));
    *bits = (u32)(v + s) & ((1u << n) - 1);
    return n;
}

// Quantize and write in one go, returns the new DC
// Most of a block rounds to 0. Find the rest first, four at a time, and only look at those
static int putBlock(Bits *out, const u32 *blk, const JpgFast *j, int set, int prev, int level)
{
    const JpgCoef *q = j->q[set];
    const u32 *dc = j->dc[set], *ac = j->ac[set], *t = j->zero[set];
    const u8 *d = (const u8 *)blk;
    u32 m[2] = { 0, 0 };
    for (int i = 0; i < 64; i += 4, t += 2, blk += 2) {
        const u32 x = uqsub16(add16(blk[0], t[0]), add16(t[0], t[0])), y = uqsub16(add16(blk[1], t[1]), add16(t[1], t[1]));
        if (!(x | y)) continue;
        const u8 *z = j->zig + i;
        if (x << 16) m[z[0] >> 5] |= 0x80000000u >> (z[0] & 31);
        if (x >> 16) m[z[1] >> 5] |= 0x80000000u >> (z[1] & 31);
        if (y << 16) m[z[2] >> 5] |= 0x80000000u >> (z[2] & 31);
        if (y >> 16) m[z[3] >> 5] |= 0x80000000u >> (z[3] & 31);
    }
    Bits b = *out;
    u32 half = 0x8000, v;
    __asm__("" : "+r"(half));
    const int now = coef(q->r, *(const s16 *)d - level, half) >> 16, diff = now - prev;
    if (!diff) put(&b, dc[0] >> 8, (int)(dc[0] & 255));
    else { int n = sizeOf(diff, &v); put(&b, dc[n] >> 8 << n | v, (int)(dc[n] & 255) + n); }
    int last = 0;
    u32 left = m[0] & 0x7FFFFFFFu;
    for (int base = 0; ; base = 32, left = m[1]) {
        while (left) {
            const int k = __builtin_clz(left), at = base + k;
            left ^= 0x80000000u >> k;
            const int c = coef(q[at].r, *(const s16 *)(d + q[at].at), half) >> 16;
            if (!c) continue;
            int run = (at - last - 1) * 16;
            last = at;
            while (run >= 256) { put(&b, ac[0xF0] >> 8, (int)(ac[0xF0] & 255)); run -= 256; }
            const int n = sizeOf(c, &v);
            const u32 x = ac[run + n];
            put(&b, x >> 8 << n | v, (int)(x & 255) + n);
        }
        if (base) break;
    }
    if (last < 63) put(&b, ac[0] >> 8, (int)(ac[0] & 255));
    *out = b;
    return now;
}

// Words may start at an odd pixel, this keeps the compiler away from ldm
typedef u32 __attribute__((aligned(2), may_alias)) Px2;

// Averages pixels 0+1 and 2+3, or two rows. One rounds down and the other up, both together come out even
#define HALF_BITS 0xF7DEF7DEu
static inline __attribute__((always_inline)) u32 halve(u32 u, u32 v)
{
    u32 l = zipBot16(u, v), h = zipTop16(u, v);
    return (l & h) + (((l ^ h) & HALF_BITS) >> 1);
}
#define PAIR(a, b) ((u32)(u16)(a) | (u32)(u16)(b) << 16)
static inline __attribute__((always_inline)) u32 mixRows(u32 a, u32 b) { return (a | b) - (((a ^ b) & HALF_BITS) >> 1); }

// 16x16 pixels of 565 -> 4 blocks of Y, one each of U and V
static inline __attribute__((always_inline)) void loadMcu(const u16 *src, const int stepX, const int stepY, int stride, u32 Y[4][32], u32 *U, u32 *V)
{
    const u32 m5 = 0x001F001F, m6 = 0x003F003F;
    u32 mY = 0x00FF00FF;
    u32 kU = PAIR(-5686, -5493), kV = PAIR(16847, -6942), kB = PAIR(16847, -2740);
    __asm__("" : "+r"(mY), "+r"(kU), "+r"(kV), "+r"(kB));
    for (int r = 0; r < 16; r += 2, src += 2 * stepY * stride) {
        const Px2 *a = (const Px2 *)src, *b = (const Px2 *)(src + stepY * stride);
        const int dn = stride / 2;   // words to the next row, strides are even
        __builtin_prefetch(a + 8);
        __builtin_prefetch(b + 8);
        if (stepX > 1) { __builtin_prefetch(a + 16); __builtin_prefetch(b + 16); }
        if (stepY > 1) {
            __builtin_prefetch(a + dn + 8); __builtin_prefetch(b + dn + 8);
            __builtin_prefetch(a + dn + 16); __builtin_prefetch(b + dn + 16);
        }
        for (int s = 0; s < 2; s++, U += 2, V += 2) {
            u32 *o = Y[(r >> 3) * 2 + s] + (r & 7) * 4;
            for (int x = 0; x < 4; x++) {
                u32 p, q;
                if (stepY > 1) {
                    p = halve(mixRows(a[0], a[dn]), mixRows(a[1], a[dn + 1])); a += 2;
                    q = halve(mixRows(b[0], b[dn]), mixRows(b[1], b[dn + 1])); b += 2;
                }
                else if (stepX > 1) { p = halve(a[0], a[1]); a += 2; q = halve(b[0], b[1]); b += 2; }
                else { p = *a++; q = *b++; }
                u32 r0 = p >> 11 & m5, g0 = p >> 5 & m6, b0 = p & m5;
                u32 r1 = q >> 11 & m5, g1 = q >> 5 & m6, b1 = q & m5;
                o[x] = (r0 * 630u + g0 * 608u + b0 * 240u) >> 8 & mY;
                o[x + 4] = (r1 * 630u + g1 * 608u + b1 * 240u) >> 8 & mY;
                // Sum of all 4, only the lower halves count
                r0 += r1; g0 += g1; b0 += b1;
                b0 = addTop(b0, b0);
                const u32 rg = zipBot16(addTop(r0, r0), addTop(g0, g0));
                ((s16 *)U)[x] = (s16)((s32)mulAdd16(rg, kU, mulBot(b0, kB)) >> 14);
                ((s16 *)V)[x] = (s16)((s32)mulAdd16(rg, kV, mulBotTop(b0, kB)) >> 14);
            }
        }
    }
}

typedef void (*LoadFn)(const u16 *src, int stride, u32 Y[4][32], u32 *U, u32 *V);
static __attribute__((noinline)) void loadFull(const u16 *src, int stride, u32 Y[4][32], u32 *U, u32 *V) { loadMcu(src, 1, 1, stride, Y, U, V); }
static __attribute__((noinline)) void loadHalf(const u16 *src, int stride, u32 Y[4][32], u32 *U, u32 *V) { loadMcu(src, 2, 1, stride, Y, U, V); }
static __attribute__((noinline)) void loadQuarter(const u16 *src, int stride, u32 Y[4][32], u32 *U, u32 *V) { loadMcu(src, 2, 2, stride, Y, U, V); }

// Blocks over the edge of a frame get its last pixels again
#define EDGE 32
static void gather(const JpgView *v, const u16 *img, int x, int y, u16 *o)
{
    const int w = 16 * v->stepX, h = 16 * v->stepY;
    for (int r = 0; r < h; r++, o += EDGE) {
        const u16 *s = img + clampi(y + r, 0, v->srcH - 1) * v->srcW;
        for (int c = 0; c < w; c++) o[c] = s[clampi(x + c, 0, v->srcW - 1)];
    }
}

// Right over left, x = where the block starts after the beginning of the seam
static void blend(const JpgFast *j, u16 *l, const u16 *r, int x, int len)
{
    const int w = 16 * j->v.stepX, h = 16 * j->v.stepY;
    for (int y = 0; y < h; y++, l += EDGE, r += EDGE)
        for (int c = 0; c < w; c++) {
            const int at = x + c;
            if (at < 0) continue;
            if (at >= len) { l[c] = r[c]; continue; }
            const u32 k = j->alpha[at], m = 0x07E0F81Fu;
            u32 p = (l[c] | (u32)l[c] << 16) & m, q = (r[c] | (u32)r[c] << 16) & m;
            p = ((p * (32 - k) + q * k + 0x02008010u) >> 5) & m;
            l[c] = (u16)(p | p >> 16);
        }
}

#define MCU_MAX 2600          // 6 blocks of the longest codes, every byte stuffed
#define GATE_EVERY 8          // MCUs between looks at whether a camera needs its buffer
int jpgFastEncode(const JpgFast *j, const u16 *left, const u16 *right, const JpgRight *at, u8 *out, int cap)
{
    if (cap < j->headLen + MCU_MAX) return 0;
    memcpy(out, j->head, (size_t)j->headLen);
    const u8 *end = out + cap - MCU_MAX;
    Bits b = { out + j->headLen, 0, 32 };
    int dc[3] = { 0, 0, 0 };
    const JpgView *v = &j->v;
    const LoadFn load = v->stepY > 1 ? loadQuarter : v->stepX > 1 ? loadHalf : loadFull;
    const int bw = 16 * v->stepX, bh = 16 * v->stepY, eye = v->w / 16, fadeLen = v->srcW - j->fade0;
    u16 edge[2][EDGE * EDGE] __attribute__((aligned(4)));
    for (int row = 0; row * 16 < v->h; row++) {
        const int ly = v->y0 + row * bh;
        for (int m = 0; m < j->cols; m++) {
            if (!(m % GATE_EVERY)) camGate();
            if (b.o > end) return 0;
            const bool second = v->kind == JPG_PAIR && m >= eye;
            const int c = second ? m - eye : m, lx = v->x0 + c * bw;
            const bool useL = !second && (v->kind != JPG_WIDE || lx < v->srcW);
            const bool useR = second || (v->kind == JPG_WIDE && lx + bw > j->fade0);
            const u16 *img = left;
            int x = lx, y = ly;
            if (useR) {
                img = right;
                x = (at->u0 + c * at->uCol + row * at->uRow) >> 16;
                y = (at->v0 + c * at->vCol + row * at->vRow) >> 16;
            }
            const u16 *src = img + y * v->srcW + x;
            int stride = v->srcW;
            if ((useL && useR) || x < 0 || y < 0 || x + bw > v->srcW || y + bh > v->srcH) {
                gather(v, img, x, y, edge[0]);
                src = edge[0];
                stride = EDGE;
                if (useL && useR) {
                    gather(v, left, lx, ly, edge[1]);
                    blend(j, edge[1], edge[0], lx - j->fade0, fadeLen);
                    src = edge[1];
                }
            }
            u32 Y[4][32], U[32], V[32], t[32];
            load(src, stride, Y, U, V);
            for (int k = 0; k < 4; k++) {
                dctPass(Y[k], t); dctPass(t, Y[k]);
                dc[0] = putBlock(&b, Y[k], j, 0, dc[0], 128 * 64);
            }
            dctPass(U, t); dctPass(t, U);
            dc[1] = putBlock(&b, U, j, 1, dc[1], 0);
            dctPass(V, t); dctPass(t, V);
            dc[2] = putBlock(&b, V, j, 1, dc[2], 0);
        }
    }
    // Rest of the last byte is ones
    put(&b, 0x7F, 7);
    for (int s = 24; b.left <= s; s -= 8) {
        u8 c = (u8)(b.acc >> s);
        *b.o++ = c;
        if (c == 255) *b.o++ = 0;
    }
    *b.o++ = 0xFF; *b.o++ = 0xD9;
    return (int)(b.o - out);
}

// ---- Header and tables

static const u8 ZIG[64] = { 0,1,8,16,9,2,3,10,17,24,32,25,18,11,4,5,12,19,26,33,40,48,41,34,27,20,13,6,7,14,21,28,
    35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63 };

static u8 *seg(u8 *p, u8 id, int len) { *p++ = 0xFF; *p++ = id; *p++ = (u8)(len >> 8); *p++ = (u8)len; return p; }

// Blocks of the right camera move as a whole, to the closest pixel. Next to each other they're less than one apart
void jpgFastRight(const JpgFast *j, const Affine *m, JpgRight *out)
{
    const JpgView *v = &j->v;
    const double det = (double)m->a * m->d - (double)m->b * m->c;
    const double ia = m->d / det, ib = -m->b / det, ic = -m->c / det, id = m->a / det;
    const double mx = 8 * v->stepX - 0.5, my = 8 * v->stepY - 0.5;   // middle of a block
    const double x = v->x0 + mx - m->tx, y = v->y0 + my - m->ty;
    out->u0 = (s32)floor((ia * x + ib * y - mx + 0.5) * 65536.0);
    out->v0 = (s32)floor((ic * x + id * y - my + 0.5) * 65536.0);
    out->uCol = (s32)floor(ia * 16 * v->stepX * 65536.0 + 0.5);
    out->vCol = (s32)floor(ic * 16 * v->stepX * 65536.0 + 0.5);
    out->uRow = (s32)floor(ib * 16 * v->stepY * 65536.0 + 0.5);
    out->vRow = (s32)floor(id * 16 * v->stepY * 65536.0 + 0.5);
}

bool jpgFastSetup(JpgFast *j, const JpgView *view)
{
    static const double AAN[8] = { 1.0, 1.387039845, 1.306562965, 1.175875602, 1.0, 0.785694958, 0.541196100, 0.275899379 };
    memset(j, 0, sizeof *j);
    j->v = *view;
    const int w = view->w, h = view->h, quality = view->quality;
    if (w < 16 || w & 15 || h < 1 || view->srcW & 1 || view->x0 & 1 || quality < 1 || quality > 100) return false;
    if (view->x0 < 0 || view->y0 < 0 || view->y0 + h * view->stepY > view->srcH) return false;
    if (view->kind != JPG_WIDE && view->x0 + w * view->stepX > view->srcW) return false;
    j->cols = w / 16 * (view->kind == JPG_PAIR ? 2 : 1);
    // Same width as in photos
    const int fade = clampi(24 * view->srcW / 640, 2, 32);
    j->fade0 = view->srcW - fade;
    for (int i = 0; i < fade; i++) j->alpha[i] = (u8)((i * 64 + 32) / (fade * 2));
    const int full = j->cols * 16, sc = quality < 50 ? 5000 / quality : 200 - 2 * quality;
    u8 *p = j->head;
    *p++ = 0xFF; *p++ = 0xD8;
    p = seg(p, 0xE0, 16);
    memcpy(p, "JFIF\0\1\1\0\0\1\0\1\0\0", 14); p += 14;
    p = seg(p, 0xDB, 2 + 2 * 65);
    for (int c = 0; c < 2; c++) {
        *p++ = (u8)c;
        for (int k = 0; k < 64; k++) {
            int v = (BASE[c][k] * sc + 50) / 100;
            v = v < 1 ? 1 : v > 255 ? 255 : v;
            *p++ = (u8)v;
            const int n = ZIG[k];
            const double r = 4294967296.0 / (v * AAN[n >> 3] * AAN[n & 7] * 8.0);
            j->q[c][k].r = r > 2147483647.0 ? 2147483647u : (u32)(r + 0.5);
            j->q[c][k].at = (u32)n * 2;
            const u32 most = 2147483647u / j->q[c][k].r;
            ((u16 *)j->zero[c])[n] = (u16)(most > 32767 ? 32767 : most);
            j->zig[n] = (u8)k;
        }
    }
    p = seg(p, 0xC0, 17);
    const u8 sof[15] = { 8, (u8)(h >> 8), (u8)h, (u8)(full >> 8), (u8)full, 3, 1, 0x22, 0, 2, 0x11, 1, 3, 0x11, 1 };
    memcpy(p, sof, 15); p += 15;
    p = seg(p, 0xC4, 2 + DHT_BYTES);
    memcpy(p, DHT, DHT_BYTES); p += DHT_BYTES;
    p = seg(p, 0xDA, 12);
    memcpy(p, "\3\1\0\2\x11\3\x11\0\x3F\0", 10); p += 10;
    j->headLen = (int)(p - j->head);

    for (const u8 *d = DHT; d < DHT + DHT_BYTES; ) {
        const u8 id = *d++, *cnt = d, *val = d + 16;
        u32 *t = id & 0x10 ? j->ac[id & 1] : j->dc[id & 1], code = 0;
        for (int len = 1; len <= 16; len++, code <<= 1)
            for (int k = 0; k < cnt[len - 1]; k++, code++) t[*val++] = code << 8 | (u32)len;
        d = val;
    }
    return true;
}
