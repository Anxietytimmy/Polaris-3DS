
// FAHHHHHHHHHHH
// So in the textbook definition of scope creep, the idea to very quickly compress frames in memory to extend recording times is here
// We split into 16Bit blocks, with a 9it header for RGB, and then CHL differences
// Obviously this isn't free, and with realtime saving it barely helps, especially on O3DS
// static saves do get more total recording time though.
#include <string.h>
#include "reccodec.h"
#include "workers.h"
#include "camgate.h"

// Rows per strip/Pixels per block
#define RC_STRIP 16     
#define RC_BLOCK 16     
// handle pixels in pairs, 565 per 16b lane
typedef u32 __attribute__((may_alias, aligned(2))) u32u;
#define HI 0x84108410u  // top bit of each field
#define HG 0x04000400u  // top bit of G only
#define LO 0x08210821u  // low bit of each field
#define LG 0x00200020u  // low bit of G only
// GCC would otherwise load these again on every use
#define KEEP(v) __asm__("" : "+r"(v))
// a - b and a + b per field, wrapped
static inline u32 sub565(u32 a, u32 b, u32 hi) { return ((a | hi) - (b & ~hi)) ^ (hi & ~(a ^ b)); }
static inline u32 add565(u32 a, u32 b, u32 hi) { return ((a & ~hi) + (b & ~hi)) ^ ((a ^ b) & hi); }
// Zigzag of a wrapped difference, and back. Sign bits turn into fields full of ones with a subtract
static inline u32 zig565(u32 d, u32 hi, u32 hg)
{
    u32 s = d & hi;
    return ((d & ~hi) << 1) ^ (s + s - (s >> 4) + ((s & hg) >> 5));
}
static inline u32 zag565(u32 z, u32 lo, u32 lg)
{
    u32 s = z & lo;
    return ((z ^ s) >> 1) ^ ((s << 5) - s + ((s & lg) << 5));
}
static inline int bitsOf(u32 v) { return v ? 32 - __builtin_clz(v) : 0; }

static int strips(int h) { return (h + RC_STRIP - 1) / RC_STRIP; }
// In the worst case, every block takes about 34B
static size_t stripMax(int w) { return (size_t)RC_STRIP * ((size_t)(w + RC_BLOCK - 1) / RC_BLOCK * 34 + 4) + 8; }
static size_t headBytes(int h) { return ((size_t)strips(h) + 1) * 4; }

size_t rcBound(int w, int h) { return headBytes(h) + (size_t)strips(h) * stripMax(w); }

// Output 32 bits at a time, w up to 32
typedef struct { u32 *o; u32 acc; int n; } BitOut;
static inline void put(BitOut *b, u32 v, int w)
{
    int n = b->n;
    b->acc |= v << n;
    b->n = n + w;
    if (n + w >= 32) { *b->o++ = b->acc; b->acc = v >> 1 >> (31 - n); b->n = n + w - 32; }
}

// Zigzag differences of np pairs, returns all of them ORed
static __attribute__((noinline)) u32 diffPairs(const u16 *px, u32 prev, int np, u32 *z)
{
    u32 hi = HI, hg = HG, m = 0;
    KEEP(hi); KEEP(hg);
    const u32 *end = z + np;
    do {
        u32 c = *(const u32u *)px;
        px += 2;
        u32 d = zig565(sub565(c, prev | c << 16, hi), hi, hg);
        *z++ = d;
        m |= d;
        prev = c >> 16;
    } while (z != end);
    return m;
}

static __attribute__((noinline)) void packPairs(BitOut *out, const u32 *z, int np, int wr, int sb, int wt)
{
    BitOut b = *out;
    u32 m5 = 0x001F001Fu, m6 = 0x003F003Fu;
    KEEP(m5); KEEP(m6);
    const u32 *end = z + np;
    do {
        u32 d = *z++;
        u32 v = (d >> 11 & m5) | (d >> 5 & m6) << wr | (d & m5) << sb;
        put(&b, (v & 0xFFFF) | v >> 16 << wt, 2 * wt);
    } while (z != end);
    *out = b;
}

typedef struct { const u16 *src; int w, h; u8 *tmp; u32 *size; } EncJob;

static void encStrips(int s0, int s1, int slot, void *arg)
{
    (void)slot;
    const EncJob *j = (const EncJob *)arg;
    const int w = j->w;
    for (int s = s0; s < s1; s++) {
        u8 *base = j->tmp + headBytes(j->h) + (size_t)s * stripMax(w);
        BitOut b = { (u32 *)base, 0, 0 };
        camGate();
        int y0 = s * RC_STRIP, y1 = y0 + RC_STRIP < j->h ? y0 + RC_STRIP : j->h;
        for (int y = y0; y < y1; y++) {
            const u16 *row = j->src + (size_t)y * w;
            u32 prev = y > y0 ? row[-w] : 0;
            for (int x0 = 0; x0 < w; x0 += RC_BLOCK) {
                int n = w - x0 < RC_BLOCK ? w - x0 : RC_BLOCK;
                u32 z[RC_BLOCK / 2 + 1], m = 0, last = 0;
                const u16 *px = row + x0;
                __builtin_prefetch(px + 48);
                int np = n >> 1;
                if (np) { m = diffPairs(px, prev, np, z); prev = px[2 * np - 1]; }
                if (n & 1) {
                    u32 c = px[n - 1];
                    last = zig565(sub565(c, prev, HI), HI, HG) & 0xFFFF;
                    m |= last;
                    prev = c;
                }
                m |= m >> 16;
                int wr = bitsOf(m >> 11 & 31), wg = bitsOf(m >> 5 & 63), wb = bitsOf(m & 31), sb = wr + wg, wt = sb + wb;
                put(&b, (u32)(wr | wg << 3 | wb << 6), 9);
                if (!wt) continue;
                if (np) packPairs(&b, z, np, wr, sb, wt);
                if (n & 1) put(&b, last >> 11 | (last >> 5 & 63) << wr | (last & 31) << sb, wt);
            }
        }
        // Strips end on 16 bits
        u32 sz = (u32)((u8 *)b.o - base);
        if (b.n) { *b.o = b.acc; sz += b.n > 16 ? 4 : 2; }
        j->size[s] = sz;
    }
}

size_t rcEncode(const u16 *src, int w, int h, u8 *tmp)
{
    int ns = strips(h);
    u32 *off = (u32 *)tmp;
    // Strip size -> offset
    EncJob j = { src, w, h, tmp, off + 1 };
    parallelFor(ns, 2, encStrips, &j);
    // size -> offset from start of data
    off[0] = 0;
    for (int s = 0; s < ns; s++) off[s + 1] += off[s];
    return headBytes(h) + off[ns];
}

void rcCopyOut(const u8 *tmp, int w, int h, int k0, int k1, u8 *dst)
{
    const u32 *off = (const u32 *)tmp;
    if (!k0) { memcpy(dst, tmp, headBytes(h)); dst += headBytes(h); }
    for (int s = k0; s < k1; s++) {
        size_t n = off[s + 1] - off[s];
        camGate();
        memcpy(dst, tmp + headBytes(h) + (size_t)s * stripMax(w), n);
        dst += n;
    }
}

// 32 bits at a time, w up to 32. only read once empty
typedef struct { const u32 *i; u32 acc; int n; } BitIn;
static inline u32 get(BitIn *b, int w)
{
    int n = b->n;
    u32 v = b->acc;
    if (n >= w) { b->acc = v >> w; b->n = n - w; return v; }
    u32 in = *b->i++;
    b->acc = in >> 1 >> (w - n - 1);
    b->n = n + 32 - w;
    return v | in << n;
}

// np pairs after pixel p, returns last pixel
static __attribute__((noinline)) u32 unpackPairs(BitIn *in, u16 *o, u32 p, int np, int wr, int wg, int wb)
{
    BitIn b = *in;
    int sb = wr + wg, wt = sb + wb;
    u32 mr = ((1u << wr) - 1) * 0x10001u, mg = ((1u << wg) - 1) * 0x10001u, mb = ((1u << wb) - 1) * 0x10001u;
    u32 hi = HI, lo = LO, lg = LG;
    KEEP(hi); KEEP(lo); KEEP(lg);
    const u16 *end = o + 2 * np;
    do {
        u32 v = get(&b, 2 * wt);
        // Bits left over masked with its fields
        v = (v & 0xFFFF) | v >> wt << 16;
        u32 d = zag565((v & mr) << 11 | (v >> wr & mg) << 5 | (v >> sb & mb), lo, lg);
        p = add565(p | p << 16, add565(d, d << 16, hi), hi);
        *(u32u *)o = p;
        o += 2;
        p >>= 16;
    } while (o != end);
    *in = b;
    return p;
}

typedef struct { const u8 *in, *tail; int split, w, h; u16 *dst; } DecJob;

static void decStrips(int s0, int s1, int slot, void *arg)
{
    (void)slot;
    const DecJob *j = (const DecJob *)arg;
    const int w = j->w;
    const u32 *off = (const u32 *)j->in;
    const u8 *data = j->in + headBytes(j->h);
    for (int s = s0; s < s1; s++) {
        const u8 *at = s < j->split ? data + off[s] : j->tail + (off[s] - off[j->split]);
        BitIn b = { (const u32 *)at, 0, 0 };
        camGate();
        if ((uintptr_t)at & 2) { b.acc = *(const u16 *)at; b.n = 16; b.i = (const u32 *)(at + 2); }
        int y0 = s * RC_STRIP, y1 = y0 + RC_STRIP < j->h ? y0 + RC_STRIP : j->h;
        for (int y = y0; y < y1; y++) {
            u16 *row = j->dst + (size_t)y * w;
            u32 p = y > y0 ? row[-w] : 0;
            for (int x0 = 0; x0 < w; x0 += RC_BLOCK) {
                int n = w - x0 < RC_BLOCK ? w - x0 : RC_BLOCK;
                u16 *o = row + x0;
                u32 hd = get(&b, 9);
                int wr = hd & 7, wg = (hd >> 3) & 7, wb = (hd >> 6) & 7, sb = wr + wg, wt = sb + wb;
                if (!wt) {
                    int k = 0;
                    for (; k + 1 < n; k += 2) *(u32u *)(o + k) = p | p << 16;
                    if (k < n) o[k] = (u16)p;
                    continue;
                }
                if (n > 1) p = unpackPairs(&b, o, p, n >> 1, wr, wg, wb);
                if (n & 1) {
                    u32 v = get(&b, wt), z = (v & ((1u << wr) - 1)) << 11 | (v >> wr & ((1u << wg) - 1)) << 5 | (v >> sb & ((1u << wb) - 1));
                    p = add565(p, zag565(z, LO, LG), HI) & 0xFFFF;
                    o[n - 1] = (u16)p;
                }
            }
        }
    }
}

void rcDecodeSplit(const u8 *in, const u8 *tail, int split, int w, int h, u16 *dst)
{
    DecJob j = { in, tail, split, w, h, dst };
    parallelFor(strips(h), 2, decStrips, &j);
}

void rcDecode(const u8 *in, int w, int h, u16 *dst) { rcDecodeSplit(in, NULL, strips(h), w, h, dst); }

int rcStrips(int h) { return strips(h); }
size_t rcStripStart(const u8 *in, int h, int k) { return headBytes(h) + ((const u32 *)in)[k]; }
