
// FAHHHHHHHHHHH
// So in the textbook definition of scope creep, the idea to very quickly compress frames in memory to extend recording times is here
// We split into 16Bit blocks, with a 9it header for RGB, and then CHL differences
// Obviously this isn't free, and with realtime saving it barely helps, especially on O3DS
// static saves do get more total recording time though.
#include <string.h>
#include "reccodec.h"
#include "workers.h"

// Rows per strip/Pixels per block
#define RC_STRIP 16     
#define RC_BLOCK 16     
// Zigzag of a wrapped difference, and back
static u8 Z5[32], Z6[64], U5[32], U6[64], BW[64];
static volatile int tablesReady;
static void tablesInit(void)
{
    if (__atomic_load_n(&tablesReady, __ATOMIC_ACQUIRE)) return;
    for (int d = 0; d < 32; d++) { int s = d < 16 ? d : d - 32; Z5[d] = (u8)(s >= 0 ? 2 * s : -2 * s - 1); U5[Z5[d]] = (u8)d; }
    for (int d = 0; d < 64; d++) { int s = d < 32 ? d : d - 64; Z6[d] = (u8)(s >= 0 ? 2 * s : -2 * s - 1); U6[Z6[d]] = (u8)d; }
    for (int v = 0; v < 64; v++) { int b = 0; while ((v >> b) > 0) b++; BW[v] = (u8)b; }
    __atomic_store_n(&tablesReady, 1, __ATOMIC_RELEASE);
}

static int strips(int h) { return (h + RC_STRIP - 1) / RC_STRIP; }
// In the worst case, every block takes about 34B
static size_t stripMax(int w) { return (size_t)RC_STRIP * ((size_t)(w + RC_BLOCK - 1) / RC_BLOCK * 34 + 4) + 8; }
static size_t headBytes(int h) { return ((size_t)strips(h) + 1) * 4; }

size_t rcBound(int w, int h) { return headBytes(h) + (size_t)strips(h) * stripMax(w); }

// Output 16bits at a time
typedef struct { u16 *o; u32 acc; int n; } BitOut;
static inline void put(BitOut *b, u32 v, int w)
{
    b->acc |= v << b->n;
    b->n += w;
    if (b->n >= 16) { *b->o++ = (u16)b->acc; b->acc >>= 16; b->n -= 16; }
}

typedef struct { const u16 *src; int w, h; u8 *tmp; u32 *size; } EncJob;

static void encStrips(int s0, int s1, int slot, void *arg)
{
    (void)slot;
    const EncJob *j = (const EncJob *)arg;
    const int w = j->w;
    for (int s = s0; s < s1; s++) {
        u8 *base = j->tmp + headBytes(j->h) + (size_t)s * stripMax(w);
        BitOut b = { (u16 *)base, 0, 0 };
        int y0 = s * RC_STRIP, y1 = y0 + RC_STRIP < j->h ? y0 + RC_STRIP : j->h;
        for (int y = y0; y < y1; y++) {
            const u16 *row = j->src + (size_t)y * w;
            u32 prev = y > y0 ? row[-w] : 0;
            for (int x0 = 0; x0 < w; x0 += RC_BLOCK) {
                int n = w - x0 < RC_BLOCK ? w - x0 : RC_BLOCK;
                u8 zr[RC_BLOCK], zg[RC_BLOCK], zb[RC_BLOCK];
                u32 mr = 0, mg = 0, mb = 0, p = prev;
                for (int k = 0; k < n; k++) {
                    u32 c = row[x0 + k];
                    zr[k] = Z5[((c >> 11) - (p >> 11)) & 31];
                    zg[k] = Z6[((c >> 5) - (p >> 5)) & 63];
                    zb[k] = Z5[(c - p) & 31];
                    mr |= zr[k]; mg |= zg[k]; mb |= zb[k];
                    p = c;
                }
                prev = p;
                int wr = BW[mr], wg = BW[mg], wb = BW[mb], sg = wr, sb = wr + wg, wt = sb + wb;
                put(&b, (u32)(wr | wg << 3 | wb << 6), 9);
                if (wt) for (int k = 0; k < n; k++) put(&b, (u32)zr[k] | (u32)zg[k] << sg | (u32)zb[k] << sb, wt);
            }
        }
        if (b.n) *b.o++ = (u16)b.acc;
        j->size[s] = (u32)((u8 *)b.o - base);
    }
}

size_t rcEncode(const u16 *src, int w, int h, u8 *tmp)
{
    tablesInit();
    int ns = strips(h);
    u32 *off = (u32 *)tmp;
    // Strip size -> offset
    EncJob j = { src, w, h, tmp, off + 1 };
    parallelFor(ns, 2, encStrips, &j);
    // Close gaps, offets from start of data
    size_t at = headBytes(h);
    off[0] = 0;
    for (int s = 0; s < ns; s++) {
        u32 sz = off[s + 1];
        u8 *from = tmp + headBytes(h) + (size_t)s * stripMax(w);
        if (tmp + at != from) memmove(tmp + at, from, sz);
        at += sz;
        off[s + 1] = (u32)(at - headBytes(h));
    }
    return at;
}

// Keep 16bits 
typedef struct { const u16 *i; u32 acc; int n; } BitIn;
static inline u32 get(BitIn *b, int w)
{
    if (b->n < 16) { b->acc |= (u32)*b->i++ << b->n; b->n += 16; }
    u32 v = b->acc & ((1u << w) - 1);
    b->acc >>= w;
    b->n -= w;
    return v;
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
        BitIn b = { (const u16 *)at, 0, 0 };
        int y0 = s * RC_STRIP, y1 = y0 + RC_STRIP < j->h ? y0 + RC_STRIP : j->h;
        for (int y = y0; y < y1; y++) {
            u16 *row = j->dst + (size_t)y * w;
            u32 p = y > y0 ? row[-w] : 0;
            for (int x0 = 0; x0 < w; x0 += RC_BLOCK) {
                int n = w - x0 < RC_BLOCK ? w - x0 : RC_BLOCK;
                u32 hd = get(&b, 9);
                int wr = hd & 7, wg = (hd >> 3) & 7, wb = hd >> 6, sg = wr, sb = wr + wg, wt = sb + wb;
                u32 mr = (1u << wr) - 1, mg = (1u << wg) - 1, mb = (1u << wb) - 1;
                u32 r = p >> 11, g = (p >> 5) & 63, bl = p & 31;
                for (int k = 0; k < n; k++) {
                    u32 v = wt ? get(&b, wt) : 0;
                    r = (r + U5[v & mr]) & 31;
                    g = (g + U6[(v >> sg) & mg]) & 63;
                    bl = (bl + U5[(v >> sb) & mb]) & 31;
                    row[x0 + k] = (u16)(r << 11 | g << 5 | bl);
                }
                p = row[x0 + n - 1];
            }
        }
    }
}

void rcDecodeSplit(const u8 *in, const u8 *tail, int split, int w, int h, u16 *dst)
{
    tablesInit();
    DecJob j = { in, tail, split, w, h, dst };
    parallelFor(strips(h), 2, decStrips, &j);
}

void rcDecode(const u8 *in, int w, int h, u16 *dst) { rcDecodeSplit(in, NULL, strips(h), w, h, dst); }

int rcStrips(int h) { return strips(h); }
size_t rcStripStart(const u8 *in, int h, int k) { return headBytes(h) + ((const u32 *)in)[k]; }
