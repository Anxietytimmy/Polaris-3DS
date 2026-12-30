#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "settings.h"
#include "photo.h"
#include "framerec.h"
#include "gifsave.h"
#include "thumbs.h"
#include "postfx.h"
#include "hfralign.h"
#include "workers.h"
#include "camgate.h"
#include "px565.h"

// Save frames written into RAM as a GIF

#define GIF_TRANSP 255
#define GIF_KEEP 16
#define GIF_DITHER 24
// Bullshit with A11, PT insomnia
// Its got no prefetcher, so fuck it, we get 128 bytes ahead instead, speeds up by about 3%
#ifndef GIF_PLD
#define GIF_PLD 1
#endif
#ifndef GIF_PLD_LZW
#define GIF_PLD_LZW 0
#endif
#define PF_AHEAD 128
// Buffered bytes before writes
#define GIF_BUF (256 * 1024)
#define PAL_FRAMES 64
#define PAL_FRAMES_FILTERED 16
// Buffer for color sampling
#define PAL_FRAMES_LIVE 8

enum { GIF_IDLE, GIF_BUSY, GIF_DONE, GIF_FAILED, GIF_STOPPED };
static Thread gifThread = NULL;
static volatile int gifState = GIF_IDLE;
static volatile bool gifStop = false;
static bool gifLiveJob = false;
// Buffer errors, time GIF recording can functino
static volatile u32 camTrouble;
static volatile int liveDuty = 100;
void gifCamTrouble(void) { __atomic_add_fetch(&camTrouble, 1, __ATOMIC_RELAXED); }
// total time gif work is done while recording
int gifLiveDuty(void) { return gifLiveJob && gifState == GIF_BUSY ? liveDuty : 100; }
static volatile int gifFrame = 0, gifFrames = 0, gifPart = 1, gifParts = 1, gifSeq = 0;
static int gifNum;
static bool gifHalf, gifFbSide;
static bool gifThin;   // whole view at 58fps, only the width gets halved
static PostOpts gifPost;
static u32 gifBytes, gifMs;
// Save stats
static u32 gifTOpen, gifTFrames, gifTQuant, gifTEncode, gifTWrite, gifTClose;
// Track gif thread time
static volatile u32 gifBusyTicks, gifWaitTicks;
static inline void busyAdd(u64 t)
{
    u32 w = workersTakeWaitTicks();
    __atomic_fetch_add(&gifWaitTicks, w, __ATOMIC_RELAXED);
    __atomic_fetch_add(&gifBusyTicks, (u32)(t > w ? t - w : 0), __ATOMIC_RELAXED);
}
u32 gifTakeBusyTicks(void) { return __atomic_exchange_n(&gifBusyTicks, 0u, __ATOMIC_RELAXED); }
u32 gifTakeWaitTicks(void) { return __atomic_exchange_n(&gifWaitTicks, 0u, __ATOMIC_RELAXED); }
static char gifName[24];
// But why tho
static char gifWhy[48];
static void gifFail(const char *why, int frame)
{
    if (gifWhy[0]) return;
    // If we run out of memory mid record, display how much was left over
    char mb[16] = "";
    if (strncmp(why, "no RAM", 6) == 0) {
        snprintf(mb, sizeof mb, " (%luK)", (unsigned long)(heapFreeBytes() >> 10));
    }
    if (frame >= 0) snprintf(gifWhy, sizeof gifWhy, "%s, frame %d%s", why, frame + 1, mb);
    else snprintf(gifWhy, sizeof gifWhy, "%s%s", why, mb);
}

// Palette
//  P = in use frame
typedef struct {
    u8 pal[256][3];
    int n;
    // Shift to u8, takes less cahce
    u8 lut[32768];
} Pal;
static Pal *P;

typedef struct { int lo, hi; u32 n; int axis, span; } Box;

static inline int ch5(u16 c, int k) { return k == 0 ? c >> 10 : k == 1 ? (c >> 5) & 31 : c & 31; }
static inline int ex5(int v) { return (v << 3) | (v >> 2); }

static void histAdd(u32 *hist, const u16 *img, int w, int h)
{
    for (int y = 1; y < h; y += 4)
        for (int x = 1; x < w; x += 4) {
            u16 p = img[y * w + x];
            hist[((p >> 11) << 10) | (((p >> 6) & 31) << 5) | (p & 31)]++;
        }
}

// From RGB frames
static void histAddRGB(u32 *hist, const u8 *rgb, int w, int h)
{
    for (int y = 1; y < h; y += 4)
        for (int x = 1; x < w; x += 4) {
            const u8 *p = rgb + ((size_t)y * w + x) * 3;
            hist[((p[0] >> 3) << 10) | ((p[1] >> 3) << 5) | (p[2] >> 3)]++;    
        }
}

static void boxStats(Box *b, const u16 *cols, const u32 *hist)
{
    static const int WT[3] = { 3, 4, 2 };
    int mn[3] = { 31, 31, 31 }, mx[3] = { 0, 0, 0 };
    u32 n = 0;
    for (int i = b->lo; i < b->hi; i++) {
        for (int k = 0; k < 3; k++) {
            int v = ch5(cols[i], k);
            if (v < mn[k]) mn[k] = v;
            if (v > mx[k]) mx[k] = v;
        }
        n += hist[cols[i]];
    }
    b->n = n; b->axis = 0; b->span = -1;
    for (int k = 0; k < 3; k++) {
        int s = (mx[k] - mn[k]) * WT[k];
        if (s > b->span) { b->span = s; b->axis = k; }
    }
}

// Split until 255 colors
static void buildPalette(const u32 *hist, u16 *cols)
{
    static Box box[255];
    int nc = 0;
    for (int c = 0; c < 32768; c++) if (hist[c]) cols[nc++] = (u16)c;
    int nb = 0;
    if (nc) { box[0].lo = 0; box[0].hi = nc; boxStats(&box[0], cols, hist); nb = 1; }
    while (nb < 255) {
        int best = -1;
        u64 bestScore = 0;
        for (int i = 0; i < nb; i++) {
            if (box[i].hi - box[i].lo < 2 || box[i].span <= 0) continue;
            u64 sc = (u64)box[i].n * (u32)box[i].span;
            if (best < 0 || sc > bestScore) { best = i; bestScore = sc; }
        }
        if (best < 0) break;
        Box *b = &box[best];
        int k = b->axis;
        u32 lvl[32] = { 0 };
        int lo = 31, hi = 0;
        for (int i = b->lo; i < b->hi; i++) {
            int v = ch5(cols[i], k);
            lvl[v] += hist[cols[i]];
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
        u32 acc = 0;
        int m = lo;
        for (; m < hi; m++) { acc += lvl[m]; if (acc * 2 >= b->n) break; }
        if (m >= hi) m = hi - 1;
        int i = b->lo, j = b->hi - 1;
        while (i <= j) {
            if (ch5(cols[i], k) <= m) i++;
            else { u16 t = cols[i]; cols[i] = cols[j]; cols[j] = t; j--; }
        }
        Box *nbx = &box[nb++];
        nbx->lo = i; nbx->hi = b->hi;
        b->hi = i;
        boxStats(b, cols, hist);
        boxStats(nbx, cols, hist);
    }
    for (int i = 0; i < nb; i++) {
        u64 s[3] = { 0, 0, 0 }, n = 0;
        for (int c = box[i].lo; c < box[i].hi; c++) {
            u32 h = hist[cols[c]];
            for (int k = 0; k < 3; k++) s[k] += (u64)ex5(ch5(cols[c], k)) * h;
            n += h;
        }
        for (int k = 0; k < 3; k++) P->pal[i][k] = n ? (u8)((s[k] + n / 2) / n) : 0;
    }
    P->n = nb ? nb : 1;
    if (!nb) P->pal[0][0] = P->pal[0][1] = P->pal[0][2] = 0;
    for (int i = P->n; i < 256; i++) P->pal[i][0] = P->pal[i][1] = P->pal[i][2] = 0;
    memset(P->lut, 0xFF, sizeof P->lut);
}

// Run once per color 
static __attribute__((noinline)) u8 nearestSlow(int key)
{
    u8 v = P->lut[key];
    if (v != 0xFF) return v;
    int r = ex5(key >> 10), g = ex5((key >> 5) & 31), b = ex5(key & 31);
    int best = 0, bestD = 0x7FFFFFFF;
    for (int i = 0; i < P->n; i++) {
        int dr = r - P->pal[i][0], dg = g - P->pal[i][1], db = b - P->pal[i][2];
        int d = 3 * dr * dr + 4 * dg * dg + 2 * db * db;
        if (d < bestD) { bestD = d; best = i; }
    }
    P->lut[key] = (u8)best;
    return (u8)best;
}

// Save with 2 threads.
// One builds data while the other writes in 256kb chunks on SD


// SD writer
#define GIF_POOL_MAX 4
typedef struct { FILE *f; u8 *p; size_t n; volatile bool *err; } WrReq;
static struct {
    Thread th;
    LightLock lock;
    CondVar cv;
    u8 *mem, *free[GIF_POOL_MAX];
    int nFree;
    WrReq q[GIF_POOL_MAX];
    int qn;
    bool busy, quit, on;
} wr;

// Wait time on SD
static u32 encStallMs;

static void writerFn(void *arg)
{
    LightLock_Lock(&wr.lock);
    for (;;) {
        while (!wr.qn && !wr.quit) CondVar_Wait(&wr.cv, &wr.lock);
        if (!wr.qn) break;
        WrReq r = wr.q[0];
        wr.qn--;
        memmove(wr.q, wr.q + 1, (size_t)wr.qn * sizeof r);
        wr.busy = true;
        LightLock_Unlock(&wr.lock);
        u64 t0 = svcGetSystemTick();
        bool bad = fwrite(r.p, 1, r.n, r.f) != r.n;
        u32 ms = msSince(t0);
        LightLock_Lock(&wr.lock);
        gifTWrite += ms;
        if (bad) { *r.err = true; gifFail("SD write error", -1); }
        wr.free[wr.nFree++] = r.p;
        wr.busy = false;
        CondVar_Broadcast(&wr.cv);
    }
    LightLock_Unlock(&wr.lock);
}

// Free buffer
static u8 *wrGetBuf(void)
{
    u64 t0 = svcGetSystemTick();
    LightLock_Lock(&wr.lock);
    while (!wr.nFree) CondVar_Wait(&wr.cv, &wr.lock);
    u8 *p = wr.free[--wr.nFree];
    LightLock_Unlock(&wr.lock);
    encStallMs += msSince(t0);
    return p;
}

static void wrSubmit(FILE *f, u8 *p, size_t n, volatile bool *err)
{
    LightLock_Lock(&wr.lock);
    if (n) wr.q[wr.qn++] = (WrReq){ f, p, n, err };
    else wr.free[wr.nFree++] = p;
    CondVar_Broadcast(&wr.cv);
    LightLock_Unlock(&wr.lock);
}

// Queue on SD
static void wrDrain(void)
{
    if (!wr.on) return;
    LightLock_Lock(&wr.lock);
    while (wr.qn || wr.busy) CondVar_Wait(&wr.cv, &wr.lock);
    LightLock_Unlock(&wr.lock);
}

typedef struct {
    FILE *f;
    u8 *buf;            
    bool ownBuf;
    size_t len, total;  
    u8 blk[256];
    volatile bool err;
} Out;

static void outWrite(Out *o, const void *p, size_t n)
{
    u64 t0 = svcGetSystemTick();
    if (fwrite(p, 1, n, o->f) != n) { o->err = true; gifFail("SD write error", -1); }
    u32 ms = msSince(t0);
    gifTWrite += ms;
    encStallMs += ms;
    o->total += n;
}
static void outFlush(Out *o)
{
    if (!o->buf) return;
    if (!o->ownBuf) {
        wrSubmit(o->f, o->buf, o->err ? 0 : o->len, &o->err);
        o->total += o->len;
        o->buf = NULL;
    } else if (o->len && !o->err) outWrite(o, o->buf, o->len);
    o->len = 0;
}
static void outBytes(Out *o, const void *p, size_t n)
{
    if (o->err) return;
    if (!o->buf && wr.on) { o->buf = wrGetBuf(); o->len = 0; }
    if (!o->buf) { outWrite(o, p, n); return; }
    const u8 *s = (const u8 *)p;
    while (n) {
        size_t k = GIF_BUF - o->len;
        if (k > n) k = n;
        memcpy(o->buf + o->len, s, k);
        o->len += k; s += k; n -= k;
        if (o->len == GIF_BUF) {
            outFlush(o);
            if (n && !o->buf && wr.on) { o->buf = wrGetBuf(); o->len = 0; }
            if (!o->buf && n) { outWrite(o, s, n); return; }
        }
    }
}
static void outU16(Out *o, int v) { u8 b[2] = { (u8)v, (u8)(v >> 8) }; outBytes(o, b, 2); }

static void flushBlk(Out *o, int n)
{
    if (!n) return;
    u8 c = (u8)n;
    outBytes(o, &c, 1);
    outBytes(o, o->blk, (size_t)n);
}

// Downsized to 2048 for bandwidth reasons. Because the N64 wasn't bad enough I guess.
#define LZW_CODES 2048
#define HSIZE (LZW_CODES * 2)
// Frame strips, easier to split between cores
#define LZW_STRIPS 8
// One word per key/code, saves us a load
static u32 hTabs[WORKERS_SLOTS][HSIZE];
// On O3DS, use a smaller LZW code size to keep more data in cache
#ifndef GIF_LZW_SMALL_O3DS
#define GIF_LZW_SMALL_O3DS 1
#endif

typedef struct {
    const u8 *idx;
    int stride, x0, y0, w, h, strips;
    u8 *bits;
    size_t off[LZW_STRIPS];
    u32 nbits[LZW_STRIPS];
} LzwJob;

// Bit in local
#define PUT(code, n) do {                                           \
        bits |= (u32)(code) << nBits;                               \
        nBits += (n);                                               \
        u16 two_ = (u16)bits;                                       \
        __builtin_memcpy(op, &two_, 2);                             \
        op += nBits >> 3;                                           \
        bits >>= nBits & ~7;                                        \
        nBits &= 7;                                                 \
    } while (0)

// Code width = bit length most recent
static inline int codeLen(int top) { return 32 - __builtin_clz((u32)top); }

// Either 2048 or 1024.
static inline __attribute__((always_inline)) void lzwStripsT(int s0, int s1, int slot, void *arg, const int codes)
{
    LzwJob *j = (LzwJob *)arg;
    // Hash to ensure prefixes don't overflow
    const u32 hsize = (u32)codes * 2;
    const int sh = codes == LZW_CODES ? 4 : 3;
    const u32 CLEAR = 256, EOI = 257;
    u32 *hTab = hTabs[slot];
    for (int s = s0; s < s1; s++) {
        int ya = j->h * s / j->strips, yb = j->h * (s + 1) / j->strips;
        u8 *out = j->bits + j->off[s], *op = out;
        u32 bits = 0;
        int nBits = 0, top = (int)EOI;
        memset(hTab, 0, hsize * sizeof(u32));
        if (s == 0) PUT(CLEAR, 9);
        u32 prefix = j->idx[(size_t)(j->y0 + ya) * j->stride + j->x0];
        for (int y = ya; y < yb; y++) {
            camGate();
            const u8 *row = j->idx + (size_t)(j->y0 + y) * j->stride + j->x0;
            const u8 *px = row + (y == ya ? 1 : 0), *end = row + j->w;
            if (px >= end) continue;
            // Bullshit with A11, hell
            // Its in order, so we load pixels a step early
            u32 c = *px;
            for (;;) {
                const u8 *nx = px + 1;
                u32 cNext = *nx;   
                if (GIF_PLD_LZW) __builtin_prefetch(nx + 64);
                u32 ks = prefix << 20 | c << 12, e;
                u32 hp = prefix ^ (c << sh);
                for (;;) {
                    e = hTab[hp];
                    if (!e || (e << 12) == ks) break;
                    hp = (hp + 1) & ~hsize;
                }
                if (e) prefix = e >> 20;
                else {
                    PUT(prefix, codeLen(top));
                    hTab[hp] = (u32)++top << 20 | ks >> 12;
                    // top + 1 == codes
                    if ((top + 1) & codes) {
                        PUT(CLEAR, codeLen(top));
                        memset(hTab, 0, hsize * sizeof(u32));
                        top = (int)EOI;
                    }
                    prefix = c;
                }
                if (nx >= end) break;
                px = nx;
                c = cNext;
            }
        }
        PUT(prefix, codeLen(top));
        if (s == j->strips - 1) PUT(EOI, codeLen(top));
        else {
            // Decoding adds an entry, clear accordingly
            int len = codeLen(top);
            if (top + 1 == (1 << len)) len++;
            PUT(CLEAR, len);
        }
        j->nbits[s] = (u32)((size_t)(op - out) * 8 + (size_t)nBits);
        if (nBits) *op = (u8)bits;
    }
}
#undef PUT

static void lzwStrips(int s0, int s1, int slot, void *arg) { lzwStripsT(s0, s1, slot, arg, LZW_CODES); }
static void lzwStripsSmall(int s0, int s1, int slot, void *arg) { lzwStripsT(s0, s1, slot, arg, LZW_CODES / 2); }

// Smaller dictionary on O3DS
static bool lzwSmall(void)
{
    static int small = -1;
    if (small < 0) {
        bool n3ds = false;
        APT_CheckNew3DS(&n3ds);
        small = GIF_LZW_SMALL_O3DS && !n3ds;
    }
    return small;
}

// Built in outbuut buffers when data can actually fit
typedef struct { Out *o; u8 *d; int n; } Blk;
static void blkBegin(Blk *b)
{
    Out *o = b->o;
    b->n = 0;
    b->d = o->blk;
    if (o->err) return;
    if (!o->buf && wr.on) { o->buf = wrGetBuf(); o->len = 0; }
    if (o->buf && GIF_BUF - o->len >= 256) b->d = o->buf + o->len + 1;
}
static void blkEnd(Blk *b)
{
    Out *o = b->o;
    if (b->d == o->blk) { flushBlk(o, b->n); return; }
    if (!b->n) return;
    b->d[-1] = (u8)b->n;
    o->len += (size_t)b->n + 1;
    if (o->len == GIF_BUF) outFlush(o);
}
static inline void blkPut(Blk *b, u8 v)
{
    b->d[b->n++] = v;
    if (b->n == 255) { blkEnd(b); blkBegin(b); }
}

// n bytes of p moved up by na bits (1-7), acc holds previous bits
static u32 joinBits(u8 *d, const u8 *p, size_t n, u32 acc, int na)
{
    const int up = 32 - na;
    for (; n >= 4; n -= 4, p += 4, d += 4) {
        u32 v = load32(p), t = acc | v << na;
        __builtin_memcpy(d, &t, 4);
        acc = v >> up;
    }
    for (; n; n--) { acc |= (u32)*p++ << na; *d++ = (u8)acc; acc >>= 8; }
    return acc;
}

// Join strips
static void lzwJoin(Out *o, const LzwJob *j)
{
    u8 minSize = 8;
    outBytes(o, &minSize, 1);
    Blk b = { o, NULL, 0 };
    blkBegin(&b);
    u32 acc = 0;
    int na = 0;
    for (int s = 0; s < j->strips; s++) {
        const u8 *p = j->bits + j->off[s];
        size_t full = j->nbits[s] / 8;
        int rem = (int)(j->nbits[s] % 8);
        while (full) {
            size_t k = (size_t)(255 - b.n);
            if (k > full) k = full;
            if (na) acc = joinBits(b.d + b.n, p, k, acc, na);
            else memcpy(b.d + b.n, p, k);
            b.n += (int)k; p += k; full -= k;
            if (b.n == 255) { blkEnd(&b); blkBegin(&b); }
        }
        if (rem) {
            acc |= ((u32)*p & ((1u << rem) - 1)) << na;
            na += rem;
            if (na >= 8) { blkPut(&b, (u8)acc); acc >>= 8; na -= 8; }
        }
    }
    if (na) blkPut(&b, (u8)acc);
    blkEnd(&b);
    u8 end = 0;
    outBytes(o, &end, 1);
}

// Handle worst case
static size_t lzwCap(int pixels) { return (size_t)pixels * 3 / 2 + 16; }

static void lzw(Out *o, const u8 *idx, int stride, int x0, int y0, int w, int h, u8 *bits)
{
    LzwJob j = { idx, stride, x0, y0, w, h, h < LZW_STRIPS ? h : LZW_STRIPS, bits, { 0 }, { 0 } };
    size_t at = 0;
    for (int s = 0; s < j.strips; s++) {
        j.off[s] = at;
        at += lzwCap(w * (h * (s + 1) / j.strips - h * s / j.strips));
    }
    parallelFor(j.strips, 1, lzwSmall() ? lzwStripsSmall : lzwStrips, &j);
    lzwJoin(o, &j);
}

static const u8 BAYER[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };

static inline int to5(int v) { v = v < 0 ? 0 : v > 255 ? 255 : v; return (v * 31 + 128) >> 8; }
// to5 of -16..271 (pixel + dither), one load instead of clamp and multiply per channel
static u8 T5[288];

// Average 2x2
static void halve(u8 *rgb, int w, int h)
{
    const int step = gifThin ? 1 : 2;
    int hw = w / 2, hh = h / step;
    for (int y = 0; y < hh; y++) {
        const u8 *a = rgb + (size_t)(step * y) * w * 3, *b = a + (size_t)(step - 1) * w * 3;
        u8 *o = rgb + (size_t)y * hw * 3;
        for (int x = 0; x < hw; x++, a += 6, b += 6, o += 3) {
            // 2 pixels are 6 bytes, the second load starts at 2 so it never goes past them
            u32 a0 = load32(a), a1 = load32(a + 2) >> 8, b0 = load32(b), b1 = load32(b + 2) >> 8;
            u32 rb = addLo16(addLo16(addLo16(addLo16(0x00020002u, a0), a1), b0), b1);
            u32 g = addHi16(addHi16(addHi16(addHi16(2, a0), a1), b0), b1);
            o[0] = (u8)(rb >> 2); o[1] = (u8)((g & 0xFFFF) >> 2); o[2] = (u8)(rb >> 18);
        }
    }
}

// Don't build full size frames first, saves us about 6x the memory for fuck all reason
typedef struct { const u16 *src; int stride, hw; u8 *out; } HalfJob;
static void halfRows(int y0, int y1, int slot, void *arg)
{
    const HalfJob *j = (const HalfJob *)arg;
    const int hw = j->hw, st = gifThin ? 0 : j->stride;
    u32 k8 = BLEND_K8, k4 = BLEND_K4;
    __asm__("" : "+r"(k8), "+r"(k4));
    for (int y = y0; y < y1; y++) {
        const u16 *a = j->src + (size_t)(gifThin ? y : 2 * y) * j->stride;
        u8 *o = j->out + (size_t)y * hw * 3;
        for (int x = 0; x < hw; x++, a += 2, o += 3) {
            if (GIF_PLD && !(x & 7)) { __builtin_prefetch(a + 48); __builtin_prefetch(a + st + 48); }
            u32 p = load32(a), q = load32(a + st);
            u32 r = wide5(p >> 8 & k8) + wide5(q >> 8 & k8);
            u32 g = wide6(p >> 3 & k4) + wide6(q >> 3 & k4);
            u32 b = wide5(p << 3 & k8) + wide5(q << 3 & k8);
            o[0] = (u8)(((r & 0xFFFF) + (r >> 16) + 2) >> 2);
            o[1] = (u8)(((g & 0xFFFF) + (g >> 16) + 2) >> 2);
            o[2] = (u8)(((b & 0xFFFF) + (b >> 16) + 2) >> 2);
        }
    }
}

// Data for tonemapping
// Hold source frame in view until frames are unpacked
typedef struct { u8 *rgb; const u16 *src; int stride, x0; HfrRows *rows; RecView view; PicRows *pic; } FrameSrc;

static void srcFree(FrameSrc *fs)
{
    if (fs->rgb) picFree(fs->rgb);
    // Keep trimming if no more images are built
    else picTrim();  
    hfrRowsEnd(fs->rows);
    picRowsEnd(fs->pic);
    if (fs->view.px) recViewEnd(&fs->view);
    fs->rgb = NULL;
    fs->rows = NULL;
    fs->pic = NULL;
}

// Left and right halves of a recorded frame
static void viewLR(const RecView *v, const u16 **L, const u16 **R)
{
    const RecSetup *su = recSetup();
    *L = v->px;
    *R = v->px && su->both ? v->px + (size_t)su->w * su->h : NULL;
}

// Rows per run, 640 wide bands < 8kB
#define QUANT_BAND 4

// Pick one frame, then write in textured rectangle
// Colours are picked per row on all cores (rows don't depend on each other), the changed area is joined after
typedef struct {
    const u8 *rgb;
    u8 *shown, *idx;
    int w, *rowX;
    bool first;
    int dith[16];
    const u16 *src;   
    int stride, sx0;
    const HfrRows *rows;  
    const PicRows *pic;
    int bandH;
    u8 **band;
    // Shown in 565, saves BW
    bool s565;   
} QuantJob;

// More in order memes. 
// Row in 4 passes, one per dither column to keep it in L1
static u32 W565[512];
static void w565Init(void)
{
    for (int v = 0; v < 256; v++) {
        int gh = v & 7, gl = v >> 5;
        W565[v] = E5[v >> 3] | (u32)((gh << 5) | (gh >> 1)) << 8;
        W565[256 + v] = (u32)(gl << 2) << 8 | (u32)E5[v & 31] << 16;
    }
}
static inline u32 widen565(const u32 *th, const u32 *tl, u32 c) { return th[c >> 8] | tl[c & 255]; }

// Byte 1 of a word in one instruction
static inline u32 byte1(u32 v)
{
#if defined(__arm__) && !defined(__thumb__)
    u32 r;
    __asm__("uxtb %0, %1, ror #8" : "=r"(r) : "r"(v));
    return r;
#else
    return (v >> 8) & 255;
#endif
}

// Pixels as one word load, try to keep as many things in cache as possible
// 565 used to display, saves bandwidth
// n pixels 4 apart 
static inline __attribute__((always_inline)) void quantPass(int n, const u16 *__restrict sr, const u8 *__restrict p, void *__restrict shown,
    u8 *__restrict q, const u8 *t5, const u8 *lut, bool src565, bool sh565, bool first, bool bytewise, bool pf)
{
    const u32 keep = 0x01010101u * GIF_KEEP;
    // Table halves in registers
    const u32 *th = W565, *tl = W565 + 256;
    __asm__("" : "+r"(th), "+r"(tl));
    u16 *s16 = (u16 *)shown;
    u8 *s8 = (u8 *)shown;
    // Load cam pixels early to avoid waiting
    u32 cNext = src565 && n > 0 ? *sr : 0;
    for (; n > 0; n--, q += 4) {
        u32 pw, c = 0;
        if (GIF_PLD && pf) {
            if (src565) __builtin_prefetch((const u8 *)sr + PF_AHEAD);
            else __builtin_prefetch(p + PF_AHEAD + PF_AHEAD / 2);   // 3 bytes a pixel
            if (!first) __builtin_prefetch(sh565 ? (const u8 *)s16 + PF_AHEAD : s8 + PF_AHEAD + PF_AHEAD / 2);
        }
        // Same as camera data
        if (src565) {
            c = cNext;
            sr += 4;
            if (n > 1) cNext = *sr;
            pw = widen565(th, tl, c);
        }
        else {
            // Last pixel of row read
            pw = bytewise ? (p[0] | (u32)p[1] << 8 | (u32)p[2] << 16) : load32(p);
            // RGB from frame 0
            if (sh565) c = (u32)(p[0] >> 3) << 11 | (u32)(p[1] >> 2) << 5 | (p[2] >> 3);
            p += 12;
        }
        if (!first) {
            u32 sw = sh565 ? widen565(th, tl, *s16) : load32(s8);
            u32 d = uqsub8(pw, sw) | uqsub8(sw, pw);
            if (!(uqsub8(d, keep) & 0xFFFFFFu)) {
                *q = GIF_TRANSP;
                if (sh565) s16 += 4; else s8 += 12;
                continue;
            }
        }
        u32 r = pw & 255, g = byte1(pw), b = src565 ? pw >> 16 : (pw >> 16) & 255;
        if (sh565) { *s16 = (u16)c; s16 += 4; }
        else { s8[0] = (u8)r; s8[1] = (u8)g; s8[2] = (u8)b; s8 += 12; }
        u32 key = (u32)t5[r] << 10 | (u32)t5[g] << 5 | t5[b];
        // Make sure two cores write the same values
        u8 v = lut[key];
        *q = v != 0xFF ? v : nearestSlow((int)key);
    }
}

// First and last changed pixel of a finished row
static void rowSpan(const u8 *q, int w, int *rx0, int *rx1)
{
    int a = 0, b = w - 1;
    while (a < w && ((uintptr_t)(q + a) & 3) && q[a] == GIF_TRANSP) a++;
    if (a < w && !((uintptr_t)(q + a) & 3)) while (a + 4 <= w && load32(q + a) == 0xFFFFFFFFu) a += 4;
    while (a < w && q[a] == GIF_TRANSP) a++;
    if (a == w) { *rx0 = w; *rx1 = -1; return; }
    while (b > a && ((uintptr_t)(q + b + 1) & 3) && q[b] == GIF_TRANSP) b--;
    if (!((uintptr_t)(q + b + 1) & 3)) while (b - 4 >= a && load32(q + b - 3) == 0xFFFFFFFFu) b -= 4;
    while (b > a && q[b] == GIF_TRANSP) b--;
    *rx0 = a; *rx1 = b;
}

// 4 dither columns
static void quantRow(const QuantJob *j, int y, const u16 *sr, const u8 *p, const u8 *lut)
{
    // Prefetch flag as a constant
    #define QP(...) (ph == 0 ? quantPass(__VA_ARGS__, true) : quantPass(__VA_ARGS__, false))
    const int w = j->w;
    const int *dr = j->dith + (y & 3) * 4;
    const bool first = j->first, sh = j->s565;
    void *shown = sh ? (void *)((u16 *)j->shown + (size_t)y * w) : (void *)(j->shown + (size_t)y * w * 3);
    u8 *q = j->idx + (size_t)y * w;
    for (int ph = 0; ph < 4 && ph < w; ph++) {
        int n = (w - ph + 3) / 4;
        const u8 *t5 = T5 + 16 + dr[ph];
        void *s0 = sh ? (void *)((u16 *)shown + ph) : (void *)((u8 *)shown + ph * 3);
        if (sr) {
            if (sh) QP(n, sr + ph, NULL, s0, q + ph, t5, lut, true, true, false, false);
            else if (first) QP(n, sr + ph, NULL, s0, q + ph, t5, lut, true, false, true, false);
            else QP(n, sr + ph, NULL, s0, q + ph, t5, lut, true, false, false, false);
            continue;
        }
        // Passes holding the final pixel done one byte at a time
        bool last = (w - 1 - ph) % 4 == 0;
        int nw = last ? n - 1 : n;
        const u8 *pp = p + ph * 3;
        if (sh) {
            if (first) QP(nw, NULL, pp, s0, q + ph, t5, lut, false, true, true, false);
            else QP(nw, NULL, pp, s0, q + ph, t5, lut, false, true, false, false);
        } else {
            if (first) QP(nw, NULL, pp, s0, q + ph, t5, lut, false, false, true, false);
            else QP(nw, NULL, pp, s0, q + ph, t5, lut, false, false, false, false);
        }
        if (last) {
            int x = w - 1;
            void *sx = sh ? (void *)((u16 *)shown + x) : (void *)((u8 *)shown + x * 3);
            if (sh) quantPass(1, NULL, p + x * 3, sx, q + x, t5, lut, false, true, first, true, false);
            else quantPass(1, NULL, p + x * 3, sx, q + x, t5, lut, false, false, first, true, false);
        }
    }
    rowSpan(q, w, &j->rowX[2 * y], &j->rowX[2 * y + 1]);
    #undef QP
}

static void quantRows(int y0, int y1, int slot, void *arg)
{
    const QuantJob *j = (const QuantJob *)arg;
    const int w = j->w;
    const u8 *lut = P->lut;
    u8 *band = j->band ? j->band[slot] : NULL;
    int bandY = y0, bandEnd = y0;
    for (int y = y0; y < y1; y++) {
        camGate();
        const u8 *__restrict p = j->rgb ? j->rgb + (size_t)y * w * 3 : NULL;
        if (band) {
            // Avoid building a full frame
            if (y >= bandEnd) {
                bandY = y;
                bandEnd = y + j->bandH < y1 ? y + j->bandH : y1;
                if (j->pic) picRowsDraw(j->pic, bandY, bandEnd, band);
                else hfrRowsDraw(j->rows, bandY, bandEnd, band);
            }
            p = band + (size_t)(y - bandY) * w * 3;
        }
        const u16 *__restrict sr = j->src ? j->src + (size_t)y * j->stride + j->sx0 : NULL;
        quantRow(j, y, sr, p, lut);
    }
}

typedef struct { int x0, y0, x1, y1; } Rect4;

// Color from RGB or 565 cam direct data
static Rect4 quantFrame(const FrameSrc *fs, u8 *shown, bool s565, u8 *idx, int *rowX, int w, int h, bool first)
{
    QuantJob j = { fs->rgb, shown, idx, w, rowX, first, { 0 }, fs->src, fs->stride, fs->x0, fs->rows, fs->pic, w > MAX_CAM_W ? QUANT_BAND / 2 : QUANT_BAND, NULL, s565 };
    // 1 band per worker slot
    static u8 bandMem[WORKERS_SLOTS][((MAX_CAM_W * 3 * QUANT_BAND + 4) + 31) & ~31] __attribute__((aligned(32)));
    u8 *bands[WORKERS_SLOTS];
    if (fs->rows || fs->pic) {
        for (int k = 0; k < WORKERS_SLOTS; k++) bands[k] = bandMem[k];
        j.band = bands;
    }
    for (int i = 0; i < 16; i++) j.dith[i] = (BAYER[i] * 2 + 1) * GIF_DITHER / 32 - GIF_DITHER / 2;
    if (!T5[287]) for (int v = 0; v < 288; v++) T5[v] = (u8)to5(v - 16);
    if (!W565[511]) w565Init();
    parallelFor(h, 8, quantRows, &j);
    Rect4 r = { w, h, -1, -1 };
    for (int y = 0; y < h; y++) {
        int rx0 = rowX[2 * y], rx1 = rowX[2 * y + 1];
        if (rx1 < 0) continue;
        if (rx0 < r.x0) r.x0 = rx0;
        if (rx1 > r.x1) r.x1 = rx1;
        if (r.y0 > y) r.y0 = y;
        r.y1 = y;
    }
    if (r.x1 < 0) { r.x0 = r.y0 = r.x1 = r.y1 = 0; idx[0] = GIF_TRANSP; }
    return r;
}

static void emitFrame(Out *o, const u8 *idx, int w, Rect4 r, int delay, u8 *bits)
{
    u8 gce[8] = { 0x21, 0xF9, 4, (1 << 2) | 1, (u8)delay, (u8)(delay >> 8), GIF_TRANSP, 0 };
    outBytes(o, gce, sizeof gce);
    u8 sep = 0x2C;
    outBytes(o, &sep, 1);
    outU16(o, r.x0); outU16(o, r.y0); outU16(o, r.x1 - r.x0 + 1); outU16(o, r.y1 - r.y0 + 1);
    u8 flags = 0;
    outBytes(o, &flags, 1);
    lzw(o, idx, w, r.x0, r.y0, r.x1 - r.x0 + 1, r.y1 - r.y0 + 1, bits);
}

// Take a recorded frame already in image, not used in HFR as it lacks combination or warping
static const u16 *plainSrc(int part, const u16 *L, const u16 *R)
{
    const RecSetup *su = recSetup();
    int m = su->mode;
    if (m == MODE_HFR || !L || ((m == MODE_3D || m == MODE_DUAL || (m == MODE_FB && gifFbSide)) && R)) return NULL;
    bool two = (m == MODE_ALIGN || m == MODE_FB) && R;
    return two && part ? R : L;
}
// Source frame for tonemapping GIF
static const u16 *directSrc(int part, const u16 *L, const u16 *R)
{
    return gifHalf || gifThin || postActive(&gifPost) ? NULL : plainSrc(part, L, R);
}
static const char *plainSuffix(int part, const u16 *R)
{
    int m = recSetup()->mode;
    if (!R || (m != MODE_ALIGN && m != MODE_FB)) return "";
    return part ? (m == MODE_FB ? "_F" : "_R") : (m == MODE_FB ? "_B" : "_L");
}
// Cam1 frame in HFR, only needs its crop
static bool hfrCam1(int i)
{
    const RecSetup *su = recSetup();
    return su->mode == MODE_HFR && !recCam(i) && su->outX0 >= 0 && su->outW <= su->w && su->outW > su->outX0;
}
// 1/2 frame from rec, NULL if we need to built it first
static u8 *halfFrame(int part, int i, int *w, int *h, const char **suffix)
{
    const RecSetup *su = recSetup();
    RecView v;
    if (!recView(i, &v)) return NULL;
    const u16 *L = NULL, *R = NULL;
    viewLR(&v, &L, &R);
    u8 *out = NULL;
    int sw = su->w;
    const u16 *src = plainSrc(part, L, R);
    const char *name = plainSuffix(part, R);
    if (L && hfrCam1(i)) { src = L + su->outX0; sw = su->outW - su->outX0; name = "_HFR"; }
    int hw = sw / 2, hh = gifThin ? su->h : su->h / 2;
    if (src && hw && hh && (out = picAlloc((size_t)hw * hh * 3))) {
        HalfJob j = { src, su->w, hw, out };
        parallelFor(hh, 8, halfRows, &j);
        *w = hw; *h = hh; *suffix = name;
    }
    if (v.px) recViewEnd(&v);
    return out;
}

// Finished frame for GIF
static u8 *buildFrame(int part, int i, int *w, int *h, const char **suffix)
{
    const RecSetup *su = recSetup();
    u8 *rgb = gifHalf || gifThin ? halfFrame(part, i, w, h, suffix) : NULL;
    const bool halved = rgb != NULL;
    if (!halved && su->mode == MODE_HFR) {
        // Align cam2 frames with cam1 when HFR is enabled
        rgb = hfrComposeRec(i, w, h);
        *suffix = "_HFR";
    } else if (!halved) {
        RecView v;
        const u16 *L = NULL, *R = NULL;
        if (recView(i, &v)) viewLR(&v, &L, &R);
        rgb = photoComposeRaw(part, su->mode, gifFbSide, L, R, su->w, su->h, &su->xf, su->outX0, su->outW, w, h, suffix);
        if (v.px) recViewEnd(&v);
    }
    if (!rgb) { gifFail("no RAM for frame", i); return NULL; }
    if ((gifHalf || gifThin) && !halved) {
        halve(rgb, *w, *h);
        *w /= 2;
        if (gifHalf) *h /= 2;
    }
    if (postActive(&gifPost) && !postProcess(rgb, *w, *h, &gifPost, NULL)) {
        picFree(rgb);
        gifFail("no RAM for filters", i);
        return NULL;
    }
    return rgb;
}

// Source frame, avoid building it
static bool frameSrc(int part, int i, FrameSrc *fs, int *w, int *h, const char **suffix)
{
    memset(fs, 0, sizeof *fs);
    const RecSetup *su = recSetup();
    if (!gifHalf && !postActive(&gifPost)) {
        const u16 *L = NULL, *R = NULL;
        // Kept in fs while src points into it
        if (recView(i, &fs->view)) viewLR(&fs->view, &L, &R);
        int m = su->mode;
        if (L && hfrCam1(i)) {
            fs->src = L; fs->stride = su->w; fs->x0 = su->outX0;
            *w = su->outW - su->outX0; *h = su->h; *suffix = "_HFR";
            return true;
        }
        // Measure cam2 in HFR
        if (m == MODE_HFR && L) {
            recViewEnd(&fs->view);
            *suffix = "_HFR";
            fs->rows = hfrRowsBegin(i, w, h);
            if (!fs->rows) gifFail("no RAM for frame", i);
            return fs->rows != NULL;
        }
        if (directSrc(part, L, R)) {
            fs->src = directSrc(part, L, R); fs->stride = su->w; fs->x0 = 0;
            *w = su->w; *h = su->h;
            *suffix = plainSuffix(part, R);
            return true;
        }
        // Same for 3D and dual, as long as a band fits
        if (L && R && (m == MODE_3D || m == MODE_DUAL)) {
            fs->pic = picRowsBegin(m, L, R, su->w, su->h, &su->xf, su->outX0, su->outW, w, h, suffix);
            if (fs->pic && *w <= 2 * MAX_CAM_W) return true;
            picRowsEnd(fs->pic);
            fs->pic = NULL;
        }
        if (fs->view.px) recViewEnd(&fs->view);
    }
    fs->rgb = buildFrame(part, i, w, h, suffix);
    return fs->rgb != NULL;
}

static int gifSpeed;   // GIF60_, full for anything slower

// Frame end delay in cs, 0 to leave the frame out
static int nextDelay(u32 endUs, u32 *shownCs, int minCs)
{
    if (gifSpeed == GIF60_SLOW) endUs *= 2;
    // Round initially
    int dl = (int)((endUs + 5000) / 10000) - (int)*shownCs;
    if (gifSpeed == GIF60_50) {
        // Every frame starts on a 1/50s step
        dl = (int)((endUs + 10000) / 20000) * 2 - (int)*shownCs;
        if (dl <= 0 && *shownCs) return 0;
    }
    if (dl < minCs) dl = minCs;
    if (dl > 65535) dl = 65535;
    *shownCs += (u32)dl;
    return dl;
}

static int minDelay(void) { const RecSetup *su = recSetup(); return (su->mode == MODE_HFR || isFast(su->w, su->h)) && gifSpeed != GIF60_50 ? 1 : 2; }

// Frame delays
static void makeDelays(u16 *d, int n)
{
    // correect for real time 60, any dropped frames are just held
    int minCs = minDelay();
    u32 avg = n > 1 ? recTimeUs(n - 1) / (u32)(n - 1) : 100000;
    if (avg < (u32)minCs * 10000) avg = (u32)minCs * 10000;
    u32 shownCs = 0;
    for (int i = 0; i < n; i++) {
        u32 endUs = i + 1 < n ? recTimeUs(i + 1) : recTimeUs(n - 1) + avg;
        d[i] = (u16)nextDelay(endUs, &shownCs, minCs);
    }

}

// One GIF file being written
typedef struct {
    Out o;
    Pal *pal;
    u8 *shown, *idx, *bits;
    int *rowX;
    int w, h;
    char path[64], tmp[72];
    bool open;
    bool s565;   
} GifFile;

static s32 gifMainPrio = 0x30;

// Start writer + one SD buffer
static void pipeStart(int files)
{
    memset(&wr, 0, sizeof wr);
    LightLock_Init(&wr.lock); CondVar_Init(&wr.cv);
    encStallMs = 0;
    int nb = files + 1;
    if (nb > GIF_POOL_MAX) nb = GIF_POOL_MAX;
    wr.mem = malloc((size_t)nb * GIF_BUF);
    if (!wr.mem) return;
    for (int k = 0; k < nb; k++) wr.free[wr.nFree++] = wr.mem + (size_t)k * GIF_BUF;
    // Go ahead of main to free write buffers as soon as possible
    s32 prio = gifMainPrio - 1 < 0x18 ? 0x18 : gifMainPrio - 1;
    wr.th = threadCreate(writerFn, NULL, 16 * 1024, prio, -2, false);
    wr.on = wr.th != NULL;
    if (!wr.on) { free(wr.mem); wr.mem = NULL; }
}

static void pipeStop(void)
{
    if (wr.th) {
        LightLock_Lock(&wr.lock); wr.quit = true; CondVar_Broadcast(&wr.cv); LightLock_Unlock(&wr.lock);
        threadEnd(&wr.th);
    }
    free(wr.mem);
    memset(&wr, 0, sizeof wr);
}

static bool gifOpen(GifFile *g, int part, Pal *pal, const u8 *rgb0, int w, int h, const char *suffix, bool live)
{
    memset(g, 0, sizeof *g);
    g->pal = pal; g->w = w; g->h = h;
    snprintf(g->path, sizeof g->path, PHOTO_DIR "/POL_%04d%s.gif", gifNum, suffix);
    snprintf(g->tmp, sizeof g->tmp, "%s%s", g->path, live ? ".tmp" : "");
    if (part == 0) snprintf(gifName, sizeof gifName, "POL_%04d%s.gif", gifNum, suffix);
    else snprintf(gifName, sizeof gifName, "POL_%04d_%c/%s.gif", gifNum, gifName[9], suffix + 1);   // POL_0001_B/F.gif
    thumbsAddRGB(g->path + sizeof(PHOTO_DIR "/") - 1, rgb0, w, h);
    // Grab directly from camera data, F0 stretched 565 into RGB
    RecView v0;
    const u16 *L0 = NULL, *R0 = NULL;
    if (recView(0, &v0)) viewLR(&v0, &L0, &R0);
    const u16 *src0 = directSrc(part, L0, R0);
    const RecSetup *su = recSetup();
    g->s565 = src0 && w == su->w && h == su->h;
    for (int y = 0; g->s565 && y < h; y++) {
        const u16 *sr = src0 + (size_t)y * su->w;
        const u8 *p = rgb0 + (size_t)y * w * 3;
        for (int x = 0; x < w; x++, p += 3) {
            u32 c = sr[x];
            if (p[0] != E5[c >> 11] || p[1] != E6[(c >> 5) & 63] || p[2] != E5[c & 31]) { g->s565 = false; break; }
        }
    }
    if (v0.px) recViewEnd(&v0);
    g->shown = malloc((size_t)w * h * (g->s565 ? 2 : 3) + 4);
    // LZW after last pixel
    g->idx = malloc((size_t)w * h + 4);
    g->bits = malloc(lzwCap(w * h) + LZW_STRIPS * 16);
    g->rowX = malloc((size_t)h * 2 * sizeof(int));
    bool ok = g->shown && g->idx && g->bits && g->rowX;
    if (!wr.on && ok) {
        g->o.buf = malloc(GIF_BUF);
        g->o.ownBuf = g->o.buf != NULL;
    }
    u64 t0 = svcGetSystemTick();
    FILE *f = ok ? fopen(g->tmp, "wb") : NULL;
    gifTOpen += msSince(t0);
    if (!ok) gifFail("no RAM for GIF buffers", -1);
    else if (!f) gifFail("can't create file", -1);
    if (!f) {
        free(g->shown); free(g->idx); free(g->bits); free(g->rowX); free(g->o.ownBuf ? g->o.buf : NULL);
        memset(g, 0, sizeof *g);
        return false;
    }
    setvbuf(f, NULL, _IONBF, 0);
    g->o.f = f;
    g->open = true;

    Out *o = &g->o;
    outBytes(o, "GIF89a", 6);
    outU16(o, w); outU16(o, h);
    u8 lsd[3] = { 0xF7, 0, 0 };   // 256 colour global palette
    outBytes(o, lsd, 3);
    outBytes(o, pal->pal, sizeof pal->pal);
    static const u8 loop[19] = { 0x21, 0xFF, 11, 'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0', 3, 1, 0, 0, 0 };
    outBytes(o, loop, sizeof loop);
    return true;
}

// Get colors and compress
static void gifPut(GifFile *g, int i, const FrameSrc *fs, int delay)
{
    P = g->pal;
    u64 t0 = svcGetSystemTick(), tq = t0;
    Rect4 r = quantFrame(fs, g->shown, g->s565, g->idx, g->rowX, g->w, g->h, i == 0);
    gifTQuant += msSince(t0);
    t0 = svcGetSystemTick();
    u32 stall = encStallMs;
    emitFrame(&g->o, g->idx, g->w, r, delay, g->bits);
    u32 st = encStallMs - stall;
    gifTEncode += msSince(t0) - st;
    // Time on the SD queue isn't work
    u64 busy = svcGetSystemTick() - tq, wait = (u64)st * (SYSCLOCK_ARM11 / 1000);
    busyAdd(busy > wait ? busy - wait : 0);
}

static bool gifClose(GifFile *g, bool good)
{
    if (!g->open) return false;
    Out *o = &g->o;
    wrDrain();
    if (fseek(o->f, 0, SEEK_END) != 0) o->err = true;
    u8 trailer = 0x3B;
    outBytes(o, &trailer, 1);
    outFlush(o);
    wrDrain();
    good = good && !o->err;
    u64 t0 = svcGetSystemTick();
    if (fclose(o->f) != 0) { good = false; gifFail("SD close error", -1); }
    if (good && strcmp(g->tmp, g->path) && rename(g->tmp, g->path) != 0) { good = false; gifFail("rename failed", -1); }
    gifTClose += msSince(t0);
    if (o->ownBuf) free(o->buf);
    else if (o->buf) wrSubmit(NULL, o->buf, 0, NULL);
    free(g->shown); free(g->idx); free(g->bits); free(g->rowX);
    if (!good) remove(g->tmp);
    else gifBytes += (u32)o->total;
    g->open = false;
    return good;
}

// Gonna burn this to a disc eventually
static u8 *liveBuild(int part, int i, int *w, int *h, const char **suffix);
static bool liveSrc(int part, int i, FrameSrc *fs, int *w, int *h, const char **suffix);

// Frame i data.
enum { SRC_SAVED, SRC_LIVE, SRC_LIVE_RGB };
static bool timedSrc(int part, int i, FrameSrc *fs, int how)
{
    int fw, fh;
    const char *suffix;
    u64 t0 = svcGetSystemTick();
    bool got;
    if (how == SRC_LIVE_RGB) {
        memset(fs, 0, sizeof *fs);
        fs->rgb = liveBuild(part, i, &fw, &fh, &suffix);
        got = fs->rgb != NULL;
    } else got = how == SRC_LIVE ? liveSrc(part, i, fs, &fw, &fh, &suffix) : frameSrc(part, i, fs, &fw, &fh, &suffix);
    gifTFrames += msSince(t0);
    busyAdd(svcGetSystemTick() - t0);
    return got;
}

static bool writeGif(int part, Pal *pal, const u16 *delays, int n)
{
    int w, h;
    const char *suffix;
    u64 t0 = svcGetSystemTick();
    u8 *rgb = buildFrame(part, 0, &w, &h, &suffix);
    gifTFrames += msSince(t0);
    if (!rgb) return false;

    GifFile g;
    if (!gifOpen(&g, part, pal, rgb, w, h, suffix, false)) { picFree(rgb); return false; }
    bool good = true;
    for (int i = 0; i < n && good && !g.o.err; i++) {
        if (gifStop) { good = false; break; }
        gifFrame = i + 1;
        if (!delays[i]) continue;
        FrameSrc fs = { rgb, NULL, 0, 0, NULL };
        rgb = NULL;
        if (i > 0 && !timedSrc(part, i, &fs, SRC_SAVED)) { good = false; break; }
        gifPut(&g, i, &fs, delays[i]);
        srcFree(&fs);
    }
    picFree(rgb);
    return gifClose(&g, good);
}

// Palette color from frames 0..n-1
// Apply filters if needed, if not, grab data straight from cameras
static bool histFrames(u32 *hist, int part, int n, int fStep, int step, bool live)
{
    memset(hist, 0, 32768 * sizeof(u32));
    if (postActive(&gifPost)) {
        // Make sure to get colors from a filtered frame
        for (int i = 0; i < n && (live || !gifStop); i += fStep) {
            int w, h;
            const char *suffix;
            u8 *rgb = live ? liveBuild(part, i, &w, &h, &suffix) : buildFrame(part, i, &w, &h, &suffix);
            if (!rgb) return false;
            histAddRGB(hist, rgb, w, h);
            picFree(rgb);
        }
        return live || !gifStop;
    }
    const RecSetup *su = recSetup();
    for (int i = 0; i < n; i += step) {
        RecView v;
        const u16 *L, *R;
        if (!recView(i, &v)) continue;
        viewLR(&v, &L, &R);
        if (gifParts == 1 || part == 0) histAdd(hist, L, su->w, su->h);
        if (R && (gifParts == 1 || part == 1)) histAdd(hist, R, su->w, su->h);
        recViewEnd(&v);
    }
    return true;
}

static void gifWorker(void *arg)
{
    u64 t0 = svcGetSystemTick();
    int n = recCount();
    gifFrames = n;
    u16 *delays = malloc((size_t)n * sizeof(u16));
    u32 *hist = malloc(32768 * sizeof(u32));
    u16 *cols = malloc(32768 * sizeof(u16));
    Pal *pal = malloc(sizeof *pal);
    bool ok = n > 0 && delays && hist && cols && pal;
    if (ok) makeDelays(delays, n);
    P = pal;
    picHold(true);
    pipeStart(1);

    for (int part = 0; ok && part < gifParts; part++) {
        gifPart = part + 1;
        gifFrame = 0;
        // only use one palette for GIF
        if (!histFrames(hist, part, n, n > PAL_FRAMES_FILTERED ? n / PAL_FRAMES_FILTERED : 1, n > PAL_FRAMES ? n / PAL_FRAMES : 1, false)) { ok = false; break; }

        P = pal;
        buildPalette(hist, cols);
        ok = writeGif(part, pal, delays, n);
    }
    pipeStop();
    picHold(false);
    free(delays); free(hist); free(cols); free(pal);
    gifMs = msSince(t0);
    gifState = ok ? GIF_DONE : gifStop ? GIF_STOPPED : GIF_FAILED;
}

// Frame i out once appropriate frames are ahead of it
static bool liveReady(int i, int look, bool *done)
{
    for (;;) {
        if (gifStop) return false;
        int n = recCount(), sc = recSafeCount();
        bool fin = recFinal();
        gifFrames = n;
        if (fin && sc >= n) { *done = i >= n; return !*done; }
        if (sc > i + look) return true;
        svcSleepThread(2 * 1000000LL);
    }
}

// Assuming threads have not cleared memory correctly, wait a bit before stopping
static bool liveSrc(int part, int i, FrameSrc *fs, int *w, int *h, const char **suffix)
{
    bool clean = !gifWhy[0];
    for (int tries = 0; ; tries++) {
        if (frameSrc(part, i, fs, w, h, suffix)) return true;
        if (gifStop || tries >= 300) return false;
        if (clean) gifWhy[0] = '\0';   
        svcSleepThread(10 * 1000000LL);
    }
}

static u8 *liveBuild(int part, int i, int *w, int *h, const char **suffix)
{
    bool clean = !gifWhy[0];
    for (int tries = 0; ; tries++) {
        u8 *rgb = buildFrame(part, i, w, h, suffix);
        if (rgb || gifStop || tries >= 300) return rgb;
        if (clean) gifWhy[0] = '\0';
        svcSleepThread(10 * 1000000LL);
    }
}

static void liveWorker(void *arg)
{
    u64 t0 = svcGetSystemTick();
    const RecSetup *su = recSetup();
    bool hfr = su->mode == MODE_HFR, done = false;
    int look = hfr ? 4 : 1, minCs = minDelay(), parts = gifParts;
    Pal *pals = malloc(sizeof(Pal) * (size_t)parts);
    GifFile *gf = calloc((size_t)parts, sizeof *gf);
    u32 *hist = malloc(32768 * sizeof(u32));
    u16 *cols = malloc(32768 * sizeof(u16));
    // Cam CLK fit, refresh every 32 frames
    u32 *est = hfr ? malloc(REC_MAX_FRAMES * sizeof(u32)) : NULL;
    int estN = 0;
    bool estOk = false;
    u8 *rgb0[2] = { NULL, NULL };
    bool ok = pals && gf && hist && cols && (!hfr || est);
    if (!ok) gifFail("no RAM to start", -1);
    picHold(true);
    pipeStart(parts);

    // Palette from the first frames
    int n0 = 0;
    if (ok && liveReady(PAL_FRAMES_LIVE - 1, 0, &done)) n0 = PAL_FRAMES_LIVE;
    else if (ok && !gifStop) n0 = recCount();
    if (n0 > PAL_FRAMES_LIVE) n0 = PAL_FRAMES_LIVE;
    if (ok && n0 <= 0 && !gifStop) gifFail("no frames", -1);
    ok = ok && n0 > 0;
    done = false;
    for (int part = 0; ok && part < parts; part++) {
        P = &pals[part];
        ok = histFrames(hist, part, n0, 2, 1, true);
        if (ok) buildPalette(hist, cols);
    }
    free(hist); free(cols);
    hist = NULL; cols = NULL;

    // Open every part with frame 0
    for (int part = 0; ok && part < parts; part++) {
        int w, h;
        const char *suffix;
        u64 tf = svcGetSystemTick();
        rgb0[part] = liveBuild(part, 0, &w, &h, &suffix);
        gifTFrames += msSince(tf);
        ok = rgb0[part] && gifOpen(&gf[part], part, &pals[part], rgb0[part], w, h, suffix, true);
        if (!ok) gifFail("no RAM for GIF buffers", -1);
        // Let go of F0 once its written
        if (parts > 1) { picFree(rgb0[part]); rgb0[part] = NULL; }
    }
    recLiveRamDone();

    // Frames, same delays as makeDelays one frame at a time
    u32 shownCs = 0;
    int i = 0;
    // Wait a bit since writing + saving is too bandwidth intensive for the 3DS, because nintendo thought the DS's memory issues were funny
    u32 seenTrouble = camTrouble;
    u64 calmSince = svcGetSystemTick();
    liveDuty = 100;
    // Distingush between camera errors while recording vs in rest, used to determine load
    u64 workT = 0, restT = 0, idleFrom = svcGetSystemTick();
    u32 workE = 0, restE = 0;
    // All core cam errors
    u64 lastErr = 0;   
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    // On O3DS, we share C1 with the OS, so its handled differently.
    // After one second, it joins and behaves similarly to N3DS
    // Despite this, O3DS is too slow to handle 640x480 at 30fps and sustain it, but it gives us about 20 more frames
    const u64 SEC = SYSCLOCK_ARM11;
    u64 c1After = svcGetSystemTick() + SEC, c1Cool = 2 * SEC, c1Clean = 0;
    bool c1Was = false;
    while (ok && liveReady(i, look, &done)) {
        u64 workStart = svcGetSystemTick();
        // Waiting = rest
        {
            u32 t0r = camTrouble;
            if (t0r != seenTrouble) lastErr = workStart;
            restT += workStart - idleFrom;
            restE += t0r - seenTrouble;
            seenTrouble = t0r;
        }
        // On N3DS, recording is on C0/2. Once its done then encode on all cores
        // Because bandwidth is an issue, we only use all cores if we have full speed and cams have no errors for 2 seconds
        // If there is an error, only C0/2 are used.
        // You'd think more cores would be faster but we actually can't save at 60fps because the required bandwidth tanks writes
        // Technically dooable but later(tm)
        bool calmCams = n3ds && liveDuty >= 100 && workStart - lastErr > 2ull * SYSCLOCK_ARM11;
        bool c1 = false;
        if (n3ds) workersAllow(recActive() && !calmCams ? (1u << 0) | (1u << 2) : ~0u);
        else {
            c1 = recActive() && liveDuty >= 100 && workStart >= c1After;
            if (c1 && !c1Was) c1Clean = workStart;
            c1Was = c1;
            workersAllow(recActive() && !c1 ? 1u << 0 : ~0u);
        }
        int n = recCount();
        u32 avg = n > 1 ? recTimeUs(n - 1) / (u32)(n - 1) : 100000;
        u32 endUs = i + 1 < n ? recTimeUs(i + 1) : recTimeUs(n - 1) + avg;
        // HFR recording camera clk used so far instead of final while recording
        if (hfr && !recFinal() && i + 1 < n) {
            // Refresh every 32 frames, 4 if holding close
            if (!estOk || n - estN >= 32 || (i + 1 >= estN && n - estN >= 4)) { estOk = recSnapPreview(n, est); estN = n; }
            endUs = estOk && i + 1 < estN ? est[i + 1] : recArrivalUs(i + 1);
        }
        int dl = nextDelay(endUs, &shownCs, minCs);
        for (int part = 0; ok && dl && part < parts; part++) {
            FrameSrc fs = { rgb0[part], NULL, 0, 0, NULL };
            rgb0[part] = NULL;
            if (!fs.rgb && i == 0 && parts > 1 && !timedSrc(part, 0, &fs, SRC_LIVE_RGB)) { ok = false; gifFail("no RAM for frame", 0); break; }
            if (!fs.rgb && !timedSrc(part, i, &fs, SRC_LIVE)) { ok = false; break; }
            gifPut(&gf[part], i, &fs, dl);
            srcFree(&fs);
            if (gf[part].o.err) { ok = false; gifFail("SD write error", i); }
        }
        i++;
        gifFrame = i;
        recConsume(hfr ? (i > 3 ? i - 3 : 0) : i);

        u64 now = svcGetSystemTick();
        u32 tr = camTrouble;
        u32 errs = tr - seenTrouble;
        seenTrouble = tr;
        workT += now - workStart;
        if (errs) lastErr = now;
        // O3DS: blame C1 first
        bool c1Blamed = c1 && errs;
        if (c1Blamed) {
            c1After = now + c1Cool;
            if (c1Cool < 16 * SEC) c1Cool *= 2;
            c1Was = false;
        } else if (c1 && now - c1Clean > 8 * SEC) {
            if (c1Cool > 2 * SEC) c1Cool /= 2;
            c1Clean = now;
        }
        if (!c1Blamed) workE += errs;
        if (workT + restT > 8ull * SYSCLOCK_ARM11) { workT /= 2; restT /= 2; workE /= 2; restE /= 2; }
        // Reduce load when errors are constant 
        bool ours = workE >= 2;
        if (ours && restT > (u64)SYSCLOCK_ARM11)
            ours = (u64)workE * restT > 2 * (u64)(restE ? restE : 1) * workT;
        if (errs && ours && !c1Blamed) {
            // N3DS overflow cost in non HFR is only 1 frame
            const int least = n3ds && !hfr ? 50 : 10;
            liveDuty = liveDuty / 2 > least ? liveDuty / 2 : least;
            calmSince = now;
        } else if (now - calmSince > (u64)SYSCLOCK_ARM11 && liveDuty < 100) {
            liveDuty = liveDuty + 10 > 100 ? 100 : liveDuty + 10;
            calmSince = now;
        }
        if (recActive() && liveDuty < 100) {
            // Rest so work is liveDuty% of the time
            u64 rest = (now - workStart) * (u64)(100 - liveDuty) / (u64)liveDuty;
            u64 cap = (u64)SYSCLOCK_ARM11 / 5;
            if (rest > cap) rest = cap;
            svcSleepThread((s64)(rest * 1000000000ULL / SYSCLOCK_ARM11));
        }
        idleFrom = svcGetSystemTick();
    }
    ok = ok && done;
    workersAllow(~0u);

    for (int part = 0; gf && part < parts; part++) {
        picFree(rgb0[part]);
        if (!gifClose(&gf[part], ok)) ok = false;
    }
    pipeStop();
    picHold(false);
    recConsume(recCount());
    free(pals); free(gf); free(hist); free(cols); free(est);
    gifMs = msSince(t0);
    gifState = ok ? GIF_DONE : gifStop ? GIF_STOPPED : GIF_FAILED;
}

static void gifWait(void)
{
    threadEnd(&gifThread);
}

static bool startJob(const Settings *s, ThreadFunc fn)
{
    gifWait();
    const RecSetup *su = recSetup();
    gifThin = isSquashed(su->w, su->h);
    gifHalf = s->gifHalf && !gifThin;
    gifFbSide = s->fbSide;
    gifPost = s->post;
    gifSpeed = su->mode == MODE_HFR || isFast(su->w, su->h) ? s->gif60 : GIF60_FULL;
    gifParts = photoComposeParts(su->mode, s->fbSide, su->both);
    gifNum = photoTakeNumber();
    gifStop = false;
    gifPart = 1; gifFrame = 0; gifFrames = recCount();
    gifBytes = 0; gifMs = 0;
    gifTOpen = gifTFrames = gifTQuant = gifTEncode = gifTWrite = gifTClose = 0;
    gifName[0] = '\0';
    gifWhy[0] = '\0';
    gifSeq++;
    gifState = GIF_BUSY;

    // Handles about the same as the photo worker
    gifMainPrio = prioBelow(0);
    // C0 included in work
    gifThread = threadCreate(fn, NULL, 32 * 1024, prioBelow(1), -2, false);
    return gifThread != NULL;
}

bool gifStart(const Settings *s)
{
    if (gifState == GIF_BUSY || recActive() || recCount() == 0) return false;
    gifLiveJob = false;
    if (!startJob(s, gifWorker)) gifWorker(NULL);
    return true;
}

// Gee, I wonder
bool gifLiveStart(const Settings *s)
{
    if (gifState == GIF_BUSY || !recActive() || !recLive()) return false;
    gifLiveJob = true;
    if (startJob(s, liveWorker)) return true;
    gifLiveJob = false;
    gifState = GIF_IDLE;
    return false;
}

// Report status, big if true
bool gifLiveFinished(void)
{
    if (!gifLiveJob || gifState == GIF_BUSY) return false;
    gifWait();
    gifLiveJob = false;
    return true;
}

bool gifBusy(void) { return gifState == GIF_BUSY; }
int gifLastNumber(void) { return gifNum; }
bool gifLastFailed(void) { return gifState == GIF_FAILED || gifState == GIF_STOPPED; }

void gifCancel(void)
{
    if (gifState == GIF_BUSY) gifStop = true;
    gifWait();
}

// Timings of last GIF
void gifTimingText(char *out, size_t n)
{
    if (!n) return;
    out[0] = '\0';
    if (gifState != GIF_DONE && gifState != GIF_FAILED && gifState != GIF_STOPPED) return;
    snprintf(out, n, "GIF ms: frames %lu colours %lu lzw %lu\nGIF ms: open %lu wr %lu close %lu\n",
             (unsigned long)gifTFrames, (unsigned long)gifTQuant, (unsigned long)gifTEncode,
             (unsigned long)gifTOpen, (unsigned long)gifTWrite, (unsigned long)gifTClose);
}

void gifStatusText(char *out, size_t n)
{
    char part[8] = "";
    if (gifParts > 1) snprintf(part, sizeof part, " %d/%d", gifPart, gifParts);
    switch (gifState) {
    case GIF_BUSY:
        if (gifFrame == 0) snprintf(out, n, "GIF%s: picking colours...", part);
        else if (gifLiveJob && recActive() && liveDuty < 100) snprintf(out, n, "Live GIF: frame %d / %d (%d%%)", gifFrame, gifFrames, liveDuty);
        else if (gifLiveJob) snprintf(out, n, "Live GIF: frame %d / %d%s", gifFrame, gifFrames, recActive() ? "" : " (finishing)");
        else snprintf(out, n, "GIF%s: frame %d / %d", part, gifFrame, gifFrames);
        break;
    case GIF_DONE: {
        u32 kb = (gifBytes + 1023) / 1024;
        snprintf(out, n, "Saved %s  %lu.%lu MB  %lu.%lu s", gifName,
                 (unsigned long)(kb / 1024), (unsigned long)(kb % 1024 * 10 / 1024),
                 (unsigned long)(gifMs / 1000), (unsigned long)(gifMs % 1000 / 100));
        break;
    }
    case GIF_FAILED:
        if (gifWhy[0]) snprintf(out, n, "GIF failed: %s", gifWhy);
        else snprintf(out, n, "GIF save failed");
        break;
    case GIF_STOPPED: snprintf(out, n, "GIF stopped at frame %d / %d", gifFrame, gifFrames); break;
    default: if (n) out[0] = '\0'; break;
    }
}

// Steps of 4 frames
int gifProgressKey(void) { return (int)((((u32)gifSeq * 8 + (u32)gifState) * 4 + (u32)gifPart) * 2048 + (((u32)gifFrame + 3) >> 2)); }
