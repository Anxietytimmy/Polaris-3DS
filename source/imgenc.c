// Faster image writing.
// JPGs were single threaded and PNGs were worse, but this needs more memory
#include <3ds.h>
#include <stdlib.h>
#include <string.h>
#include "imgenc.h"
#include "settings.h"
#include "simd.h"
#include "camgate.h"
#include "workers.h"
#include "stb_image_write.h"

extern unsigned char *stbi_write_png_to_mem(const unsigned char *pixels, int stride_bytes, int x, int y, int n, int *out_len);
extern int stbi_write_png_compression_level, stbi_write_force_png_filter;

static inline u32 rev32(u32 v) { return __builtin_bswap32(v); }

// Encoded block buffer before writing 
#define JPG_BATCH 24
#define JPG_MIN_ROWS 2
// Worse case, 22b of DC and 63 * 26b + 1 word
#define JPG_BLOCK_MAX 214
#define JPG_HEAD_MAX 1024

typedef struct { u32 *o; u32 acc; int left; } JBits;
// 1st bits on top, n -> 26. 
static inline void jput(JBits *b, u32 v, int n)
{
    int left = b->left - n;
    if (left >= 0) b->acc |= v << left;
    else {
        *b->o++ = b->acc | v >> -left;
        left += 32;
        b->acc = v << left;
    }
    b->left = left;
}

typedef struct {
    const u8 *rgb;
    int w, h, mcus, row0;
    bool sub;                // 4:2:0, MCU = 16x16
    int mcuMax;              // bytes
    size_t cap;              // bytes per row
    u8 *mem;
    u32 bits[JPG_BATCH];
    bool big[JPG_BATCH];     // If this didn't fit, do it in pieces
    float fd[2][64];
    u8 zz[64];
    u32 dc[2][16], ac[2][256];   // code << 8 | length
} Jpg;

static inline __attribute__((always_inline)) void dct8(float *d, const int s)
{
    float d0 = d[0], d1 = d[s], d2 = d[2 * s], d3 = d[3 * s], d4 = d[4 * s], d5 = d[5 * s], d6 = d[6 * s], d7 = d[7 * s];
    float tmp0 = d0 + d7, tmp7 = d0 - d7;
    float tmp1 = d1 + d6, tmp6 = d1 - d6;
    float tmp2 = d2 + d5, tmp5 = d2 - d5;
    float tmp3 = d3 + d4, tmp4 = d3 - d4;
    // Even part
    float tmp10 = tmp0 + tmp3, tmp13 = tmp0 - tmp3;
    float tmp11 = tmp1 + tmp2, tmp12 = tmp1 - tmp2;
    d[0] = tmp10 + tmp11;
    d[4 * s] = tmp10 - tmp11;
    float z1 = (tmp12 + tmp13) * 0.707106781f;
    d[2 * s] = tmp13 + z1;
    d[6 * s] = tmp13 - z1;
    // Odd part
    tmp10 = tmp4 + tmp5;
    tmp11 = tmp5 + tmp6;
    tmp12 = tmp6 + tmp7;
    float z5 = (tmp10 - tmp12) * 0.382683433f;
    float z2 = tmp10 * 0.541196100f + z5;
    float z4 = tmp12 * 1.306562965f + z5;
    float z3 = tmp11 * 0.707106781f;
    float z11 = tmp7 + z3, z13 = tmp7 - z3;
    d[5 * s] = z13 + z2;
    d[3 * s] = z13 - z2;
    d[s] = z11 + z4;
    d[7 * s] = z11 - z4;
}

static void dct2d(float *d)
{
    for (int k = 0; k < 64; k += 8) dct8(d + k, 1);
    for (int k = 0; k < 8; k++) dct8(d + k, 8);
}

// Scale and round from zero into zigzags
// round to avoid waiting for float flags for VFP
static void quantBlock(const float *d, const float *fd, const u8 *zz, s16 *du)
{
    const float half = 0.5f;
    for (int k = 0; k < 64; k += 4, d += 4, fd += 4, zz += 4) {
        union { float f; s32 i; } v[4], a[4];
        float v0 = d[0] * fd[0], v1 = d[1] * fd[1], v2 = d[2] * fd[2], v3 = d[3] * fd[3];
        v[0].f = v0; v[1].f = v1; v[2].f = v2; v[3].f = v3;
        a[0].i = (s32)(__builtin_fabsf(v0) + half); a[1].i = (s32)(__builtin_fabsf(v1) + half);
        a[2].i = (s32)(__builtin_fabsf(v2) + half); a[3].i = (s32)(__builtin_fabsf(v3) + half);
        for (int n = 0; n < 4; n++) { s32 s = v[n].i >> 31; du[zz[n]] = (s16)((a[n].i ^ s) - s); }
    }
}

// Magnitude class of v
static inline int jclass(int v, u32 *bits)
{
    int s = v >> 31, n = 32 - __builtin_clz((u32)((v ^ s) - s));
    *bits = (u32)(v + s) & ((1u << n) - 1);
    return n;
}

static int putBlock(JBits *out, const s16 *du, int prevDC, const u32 *dc, const u32 *ac)
{
    JBits b = *out;
    int diff = du[0] - prevDC;
    if (!diff) jput(&b, dc[0] >> 8, dc[0] & 255);
    else {
        u32 v;
        int n = jclass(diff, &v);
        jput(&b, dc[n] >> 8 << n | v, (int)(dc[n] & 255) + n);
    }
    int end = 63;
    while (end > 0 && !du[end]) end--;
    int run = 0;
    for (int i = 1; i <= end; i++) {
        int c = du[i];
        if (!c) { run += 16; continue; }
        while (run >= 256) { jput(&b, ac[0xF0] >> 8, ac[0xF0] & 255); run -= 256; }
        u32 v;
        int n = jclass(c, &v);
        u32 e = ac[run + n];
        jput(&b, e >> 8 << n | v, (int)(e & 255) + n);
        run = 0;
    }
    if (end != 63) jput(&b, ac[0] >> 8, ac[0] & 255);
    *out = b;
    return du[0];
}

// 8x8 RGB -> 3 float planes, bx/by blocks. past edges, repeat pixels
static void loadBlock(const Jpg *j, int bx, int by, float *Y, float *U, float *V)
{
    const int w = j->w, h = j->h, st = w * 3;
    // 4:2:0 can have blocks entirely past the right edge
    int x0 = bx * 8 < w ? bx * 8 : w - 1, n = w - x0;
    if (n > 8) n = 8;
    for (int r = 0; r < 8; r++, Y += 8, U += 8, V += 8) {
        int y = by * 8 + r;
        const u8 *p = j->rgb + (size_t)(y < h ? y : h - 1) * st + x0 * 3;
        if (n == 8) __builtin_prefetch(p + 48);
        for (int x = 0; x < n; x++, p += 3) {
            float cr = p[0], cg = p[1], cb = p[2];
            Y[x] = +0.29900f * cr + 0.58700f * cg + 0.11400f * cb - 128;
            U[x] = -0.16874f * cr - 0.33126f * cg + 0.50000f * cb;
            V[x] = +0.50000f * cr - 0.41869f * cg - 0.08131f * cb;
        }
        for (int x = n; x < 8; x++) { Y[x] = Y[n - 1]; U[x] = U[n - 1]; V[x] = V[n - 1]; }
    }
}

// avg 2x2 of 1 color -> 1/4 of shared
static void shrinkBlock(const float *s, float *d)
{
    for (int y = 0; y < 4; y++, s += 16, d += 8)
        for (int x = 0; x < 4; x++) d[x] = (s[2 * x] + s[2 * x + 1] + s[2 * x + 8] + s[2 * x + 9]) * 0.25f;
}

// mcu block, YUV or 4Y (1/2)u (1/2)v
static void quantMcu(const Jpg *j, int mx, int my, s16 du[6][64])
{
    float y[64], u[64], v[64];
    if (!j->sub) {
        loadBlock(j, mx, my, y, u, v);
        dct2d(y); quantBlock(y, j->fd[0], j->zz, du[0]);
        dct2d(u); quantBlock(u, j->fd[1], j->zz, du[1]);
        dct2d(v); quantBlock(v, j->fd[1], j->zz, du[2]);
        return;
    }
    float su[64], sv[64];
    for (int k = 0; k < 4; k++) {
        const int at = (k >> 1) * 32 + (k & 1) * 4;
        loadBlock(j, 2 * mx + (k & 1), 2 * my + (k >> 1), y, u, v);
        shrinkBlock(u, su + at);
        shrinkBlock(v, sv + at);
        dct2d(y); quantBlock(y, j->fd[0], j->zz, du[k]);
    }
    dct2d(su); quantBlock(su, j->fd[1], j->zz, du[4]);
    dct2d(sv); quantBlock(sv, j->fd[1], j->zz, du[5]);
}

// mcu m0 -> m1 of row my
static bool putMcus(const Jpg *j, int my, int m0, int m1, int dc[3], JBits *b, const u32 *end)
{
    s16 du[6][64];
    const int ny = j->sub ? 4 : 1, room = j->mcuMax;
    for (int m = m0; m < m1; m++) {
        if ((const u8 *)end - (const u8 *)b->o < room) return false;
        quantMcu(j, m, my, du);
        for (int k = 0; k < ny; k++) dc[0] = putBlock(b, du[k], dc[0], j->dc[0], j->ac[0]);
        dc[1] = putBlock(b, du[ny], dc[1], j->dc[1], j->ac[1]);
        dc[2] = putBlock(b, du[ny + 1], dc[2], j->dc[1], j->ac[1]);
    }
    return true;
}

// Bits written since base
static u32 jfinish(JBits *b, const u32 *base)
{
    u32 n = (u32)(b->o - base) * 32 + (u32)(32 - b->left);
    *b->o = b->acc;
    return n;
}

// DC = dif to previous block.
static void dcBefore(const Jpg *j, int mx, int my, int dc[3])
{
    dc[0] = dc[1] = dc[2] = 0;
    if (mx > 0) mx--;
    else if (my > 0) { my--; mx = j->mcus - 1; }
    else return;
    s16 du[6][64];
    const int ny = j->sub ? 4 : 1;
    quantMcu(j, mx, my, du);
    dc[0] = du[ny - 1][0]; dc[1] = du[ny][0]; dc[2] = du[ny + 1][0];
}

static void jpgRows(int r0, int r1, int slot, void *arg)
{
    (void)slot;
    Jpg *j = (Jpg *)arg;
    int dc[3];
    bool have = false;
    for (int r = r0; r < r1; r++) {
        camGate();
        if (!have) dcBefore(j, 0, j->row0 + r, dc);
        u32 *base = (u32 *)(j->mem + (size_t)r * j->cap);
        JBits b = { base, 0, 32 };
        have = putMcus(j, j->row0 + r, 0, j->mcus, dc, &b, (const u32 *)((u8 *)base + j->cap));
        j->big[r] = !have;
        j->bits[r] = have ? jfinish(&b, base) : 0;
    }
}

// Joined rows in 1 stream
typedef struct { ImgWriteFn fn; void *ctx; u32 acc; int na, n; u8 buf[2048]; } JOut;
static void joinRow(JOut *o, const u32 *p, u32 bits)
{
    // na 0 -> 31bn on acc
    u32 acc = o->acc;
    int na = o->na, n = o->n;
    while (bits) {
        u32 v = *p++, k = bits < 32 ? bits : 32;
        bits -= k;
        u32 w = acc | v >> na;
        if (na + (int)k < 32) { acc = w; na += (int)k; break; }
        acc = na ? v << (32 - na) : 0;
        na += (int)k - 32;
        if (n > (int)sizeof o->buf - 8) { o->fn(o->ctx, o->buf, n); n = 0; }
        // Any FF in there?
        u32 t = ~w;
        if (!((t - 0x01010101u) & w & 0x80808080u)) {
            w = rev32(w);
            __builtin_memcpy(o->buf + n, &w, 4);
            n += 4;
        } else for (int s = 24; s >= 0; s -= 8) {
            u8 c = (u8)(w >> s);
            o->buf[n++] = c;
            if (c == 255) o->buf[n++] = 0;
        }
    }
    o->acc = acc; o->na = na; o->n = n;
}

// Header from stb
typedef struct { u8 b[JPG_HEAD_MAX]; int n; } JHead;
static void headWrite(void *ctx, void *data, int size)
{
    JHead *h = (JHead *)ctx;
    if (h->n + size <= JPG_HEAD_MAX) memcpy(h->b + h->n, data, (size_t)size);
    h->n += size;
}

// Code length/val of DHT seg -> code << 8 | length
static const u8 *huffTable(const u8 *p, u32 *t, int max)
{
    const u8 *cnt = p, *val = p + 16;
    u32 code = 0;
    for (int len = 1; len <= 16; len++, code <<= 1)
        for (int k = 0; k < cnt[len - 1]; k++, code++, val++) if (*val < max) t[*val] = code << 8 | (u32)len;
    return val;
}

// Fill tables, return header size or 0 if unexpected
static int jpgSetup(Jpg *j, JHead *hd, int quality)
{
    static const u8 black[8 * 8 * 3];
    // Zigzag position of each coefficient, JPG spec
    static const u8 ZZ[64] = { 0,1,5,6,14,15,27,28,2,4,7,13,16,26,29,42,3,8,12,17,25,30,41,43,9,11,18,24,31,40,44,53,
        10,19,23,32,39,45,52,54,20,22,33,38,46,51,55,60,21,34,37,47,50,56,59,61,35,36,48,49,57,58,62,63 };
    static const float AAN[8] = { 1.0f * 2.828427125f, 1.387039845f * 2.828427125f, 1.306562965f * 2.828427125f, 1.175875602f * 2.828427125f,
                                  1.0f * 2.828427125f, 0.785694958f * 2.828427125f, 0.541196100f * 2.828427125f, 0.275899379f * 2.828427125f };
    hd->n = 0;
    if (!stbi_write_jpg_to_func(headWrite, hd, 8, 8, 3, black, quality) || hd->n > JPG_HEAD_MAX) return 0;
    memcpy(j->zz, ZZ, 64);
    // DQT with both tables at 20, SOF at 154, DHT with all four at 173, then SOS
    const u8 *b = hd->b;
    if (hd->n < 607 || b[20] != 0xFF || b[21] != 0xDB || b[154] != 0xFF || b[155] != 0xC0 || b[165] != (j->sub ? 0x22 : 0x11) ||
        b[173] != 0xFF || b[174] != 0xC4 || b[593] != 0xFF || b[594] != 0xDA) return 0;
    for (int c = 0; c < 2; c++) {
        const u8 *q = b + 25 + c * 65;
        for (int r = 0, k = 0; r < 8; r++)
            for (int x = 0; x < 8; x++, k++) j->fd[c][k] = 1 / (q[ZZ[k]] * AAN[r] * AAN[x]);
    }
    memset(j->dc, 0, sizeof j->dc);
    memset(j->ac, 0, sizeof j->ac);
    const u8 *p = b + 177;
    for (int c = 0; c < 2; c++) {
        p = huffTable(p + 1, j->dc[c], 16);
        p = huffTable(p + 1, j->ac[c], 256);
    }
    return p == b + 593 ? 607 : 0;
}

int jpgEncode(ImgWriteFn fn, void *ctx, int w, int h, const u8 *rgb, int quality)
{
    // color res is halved below 90
    const bool sub = quality <= 90;
    const int side = sub ? 16 : 8, rows = (h + side - 1) / side, mcus = (w + side - 1) / side;
    // Same amount of image per batch either way
    const int batch = sub ? JPG_BATCH / 2 : JPG_BATCH;
    int head = 0;
    Jpg *j = NULL;
    JHead *hd = NULL;
    JOut *o = NULL;
    if (rgb && w > 0 && h > 0 && w < 65536 && h < 65536 && quality >= 1 && quality <= 100 && (j = malloc(sizeof *j))) {
        j->rgb = rgb; j->w = w; j->h = h; j->mcus = mcus;
        j->sub = sub; j->mcuMax = (sub ? 6 : 3) * JPG_BLOCK_MAX;
        // 2x noisy photo, 9bpp (4:2:0), 12bpp in 4:4:4, 18bpp ~ 100
        j->cap = ((size_t)mcus * (sub ? 256 : quality > 95 ? 144 : 96) + (size_t)j->mcuMax + 31) & ~(size_t)31;
        j->mem = malloc((size_t)(rows < batch ? rows : batch) * j->cap);
        hd = malloc(sizeof *hd);
        o = malloc(sizeof *o);
        if (j->mem && hd && o) head = jpgSetup(j, hd, quality);
    }
    if (head) {
        hd->b[159] = (u8)(h >> 8); hd->b[160] = (u8)h;
        hd->b[161] = (u8)(w >> 8); hd->b[162] = (u8)w;
        fn(ctx, hd->b, head);
        o->fn = fn; o->ctx = ctx; o->acc = 0; o->na = o->n = 0;
        for (j->row0 = 0; j->row0 < rows; j->row0 += batch) {
            int n = rows - j->row0 < batch ? rows - j->row0 : batch;
            parallelFor(n, JPG_MIN_ROWS, jpgRows, j);
            for (int r = 0; r < n; r++) {
                u32 *base = (u32 *)(j->mem + (size_t)r * j->cap);
                if (!j->big[r]) { joinRow(o, base, j->bits[r]); continue; }
                // Always fits this many
                const int step = (int)(j->cap / (size_t)j->mcuMax);
                int dc[3];
                dcBefore(j, 0, j->row0 + r, dc);
                for (int m = 0; m < mcus; m += step) {
                    JBits b = { base, 0, 32 };
                    putMcus(j, j->row0 + r, m, m + step < mcus ? m + step : mcus, dc, &b, (const u32 *)((u8 *)base + j->cap));
                    joinRow(o, base, jfinish(&b, base));
                }
            }
        }
        // Fill the last byte with ones
        const u32 ones = 0xFE000000u;
        joinRow(o, &ones, 7);
        for (int s = 24; o->na >= 8; s -= 8, o->na -= 8) {
            u8 c = (u8)(o->acc >> s);
            o->buf[o->n++] = c;
            if (c == 255) o->buf[o->n++] = 0;
        }
        o->buf[o->n++] = 0xFF; o->buf[o->n++] = 0xD9;
        fn(ctx, o->buf, o->n);
    }
    if (j) free(j->mem);
    free(j); free(hd); free(o);
    return head ? 1 : stbi_write_jpg_to_func(fn, ctx, w, h, 3, rgb, quality);
}

#define PNG_HASH 16384
#define PNG_LEVEL_MAX 8
// Entries are position + 1 in lower bits, spare hash above.
#define POS_BITS 21
#define POS_MASK ((1u << POS_BITS) - 1)

static inline u32 zhash(const u8 *p)
{
    u32 h = load32(p) & 0xFFFFFFu;
    h ^= h << 3;
    h += h >> 5;
    h ^= h << 4;
    h += h >> 17;
    h ^= h << 25;
    h += h >> 6;
    return h;
}
static inline u32 ztag(u32 h) { return h >> 14 << POS_BITS; }

// Bytes in common, up to lim
static inline int matchLen(const u8 *a, const u8 *b, int lim)
{
    int i = 0;
    for (; i + 4 <= lim; i += 4) {
        u32 d = load32(a + i) ^ load32(b + i);
        if (d) return i + (__builtin_ctz(d) >> 3);
    }
    while (i < lim && a[i] == b[i]) i++;
    return i;
}

typedef struct { u8 *o; u32 acc; int n; } ZBits;
// Up to 16b
static inline void zput(ZBits *b, u32 v, int n)
{
    b->acc |= v << b->n;
    b->n += n;
    if (b->n >= 16) { u16 t = (u16)b->acc; __builtin_memcpy(b->o, &t, 2); b->o += 2; b->acc >>= 16; b->n -= 16; }
}

// Fixed Huffman codes, already reversed: code | length << 12
static u32 zlit[286];
static u16 zlen[259];        // symbol - 257 | extra bits << 8 of a match length
static u32 crcTab[4][256];
static const u16 LENC[30] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258,259 };
static const u8 LENEB[29] = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
static const u16 DISTC[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577 };

static u32 bitRev(u32 v, int n) { u32 r = 0; while (n--) { r = r << 1 | (v & 1); v >>= 1; } return r; }
static void pngTables(void)
{
    static volatile int ready;
    if (__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) return;
    for (int k = 0; k < 286; k++) {
        int n = k <= 143 ? 8 : k <= 255 ? 9 : k <= 279 ? 7 : 8;
        int c = k <= 143 ? 0x30 + k : k <= 255 ? 0x190 + k - 144 : k <= 279 ? k - 256 : 0xC0 + k - 280;
        zlit[k] = bitRev((u32)c, n) | (u32)n << 12;
    }
    for (int k = 3, s = 0; k < 259; k++) { while (k > LENC[s + 1] - 1) s++; zlen[k] = (u16)(s | LENEB[s] << 8); }
    for (u32 k = 0; k < 256; k++) {
        u32 c = k;
        for (int b = 0; b < 8; b++) c = c >> 1 ^ (c & 1 ? 0xEDB88320u : 0);
        crcTab[0][k] = c;
    }
    for (int k = 0; k < 256; k++)
        for (int t = 1; t < 4; t++) crcTab[t][k] = crcTab[t - 1][k] >> 8 ^ crcTab[0][crcTab[t - 1][k] & 255];
    __atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
}

static u32 crc32Of(const u8 *p, size_t n)
{
    u32 c = ~0u;
    for (; n >= 4; n -= 4, p += 4) {
        c ^= load32(p);
        c = crcTab[3][c & 255] ^ crcTab[2][c >> 8 & 255] ^ crcTab[1][c >> 16 & 255] ^ crcTab[0][c >> 24];
    }
    while (n--) c = c >> 8 ^ crcTab[0][(*p++ ^ c) & 255];
    return ~c;
}

// Rows with left prediction, adler while in cache
static u32 filterRows(const u8 *rgb, int st, int h, u8 *o)
{
    u32 s1 = 1, s2 = 0;
    for (int y = 0; y < h; y++, rgb += st) {
        *o++ = 1;
        s1 += 1; s2 += s1;
        o[0] = rgb[0]; o[1] = rgb[1]; o[2] = rgb[2];
        int x = 3;
        for (; x + 4 <= st; x += 4) {
            u32 a = load32(rgb + x), b = load32(rgb + x - 3);
            u32 d = ((a | 0x80808080u) - (b & 0x7F7F7F7Fu)) ^ ((a ^ ~b) & 0x80808080u);
            __builtin_memcpy(o + x, &d, 4);
        }
        for (; x < st; x++) o[x] = (u8)(rgb[x] - rgb[x - 3]);
        // sums handle 5552B before modulo is needed
        for (x = 0; x < st; ) {
            int e = x + 5504 < st ? x + 5504 : st;
            for (; x + 4 <= e; x += 4) {
                u32 v = load32(o + x);
                s2 += 4 * s1;
                s2 = mulAdd16(lo16(v), 4 | 2 << 16, mulAdd16(hi16(v), 3 | 1 << 16, s2));
                s1 = usad8(v, 0, s1);
            }
            for (; x < e; x++) { s1 += o[x]; s2 += s1; }
            s1 %= 65521; s2 %= 65521;
        }
        o += st;
    }
    return s2 << 16 | s1;
}

// Deflate, matches like STB. NULL if stores are smaller
static u8 *deflateFixed(const u8 *data, int len, u32 *tab, int quality, u8 *out, size_t limit)
{
    const int per = 2 * quality;
    ZBits b = { out, 0, 0 };
    zput(&b, 1 | 1 << 1, 3);
    int i = 0;
    u32 h = 0;
    bool haveH = false;
    while (i < len - 3) {
        if (!haveH) h = zhash(data + i);
        haveH = false;
        const u8 *cur = data + i;
        u32 *e = tab + (h & (PNG_HASH - 1)) * (u32)per;
        const u32 tag = ztag(h);
        const int lim = len - i < 258 ? len - i : 258;
        int best = 3, from = -1, n = 0;
        for (; n < per && e[n]; n++) {
            if ((e[n] ^ tag) & ~POS_MASK) continue;
            int pos = (int)(e[n] & POS_MASK) - 1;
            if (pos <= i - 32768) continue;
            const u8 *p = data + pos;
            // tie/win only if this matches
            if (p[best - 1] != cur[best - 1]) continue;
            int d = matchLen(p, cur, lim);
            if (d >= best) { best = d; from = pos; }
        }
        // Full, drop the older half
        if (n == per) {
            memcpy(e, e + quality, (size_t)quality * 4);
            memset(e + quality, 0, (size_t)quality * 4);
            n = quality;
        }
        e[n] = tag | (u32)(i + 1);

        if (from >= 0) {
            h = zhash(cur + 1);
            haveH = true;
            const u32 *f = tab + (h & (PNG_HASH - 1)) * (u32)per;
            const u32 tag1 = ztag(h);
            const int lim1 = len - i - 1 < 258 ? len - i - 1 : 258;
            if (best < lim1) for (int k = 0; k < per && f[k]; k++) {
                if ((f[k] ^ tag1) & ~POS_MASK) continue;
                int pos = (int)(f[k] & POS_MASK) - 1;
                if (pos <= i - 32767) continue;
                const u8 *p = data + pos;
                if (p[best] != cur[1 + best]) continue;
                if (matchLen(p, cur + 1, best + 1) > best) { from = -1; break; }
            }
        }
        if (from >= 0) {
            int dist = i - from;
            u32 s = zlen[best], sym = s & 255, eb = s >> 8;
            u32 c = zlit[257 + sym];
            zput(&b, (c & 0xFFF) | (u32)(best - LENC[sym]) << (c >> 12), (int)((c >> 12) + eb));
            // Two distance codes per power of two
            u32 dc, de = 0;
            if (dist <= 4) dc = (u32)dist - 1;
            else { int t = 31 - __builtin_clz((u32)dist - 1); de = (u32)t - 1; dc = 2 * (u32)t + (((u32)dist - 1) >> (t - 1) & 1); }
            zput(&b, bitRev(dc, 5), 5);
            if (de) zput(&b, (u32)(dist - DISTC[dc]), (int)de);
            i += best;
            haveH = false;
        } else {
            u32 c = zlit[*cur];
            zput(&b, c & 0xFFF, (int)(c >> 12));
            i++;
        }
    }
    for (; i < len; i++) zput(&b, zlit[data[i]] & 0xFFF, (int)(zlit[data[i]] >> 12));
    zput(&b, zlit[256] & 0xFFF, (int)(zlit[256] >> 12));
    while (b.n > 0) { *b.o++ = (u8)b.acc; b.acc >>= 8; b.n -= 8; }
    return (size_t)(b.o - out) > limit ? NULL : b.o;
}

static u8 *put32(u8 *o, u32 v) { v = rev32(v); memcpy(o, &v, 4); return o + 4; }

u8 *pngEncode(const u8 *rgb, int w, int h, int level, int *lenOut)
{
    const int q = level < 5 ? 5 : level;
    const u64 total = rgb && w > 0 && h > 0 ? ((u64)w * 3 + 1) * (u64)h : 0;
    u8 *filt = NULL, *png = NULL;
    u32 *tab = NULL;
    if (total && total < POS_MASK && q <= PNG_LEVEL_MAX) {
        const int len = (int)total;
        // 9 bits is the longest literal, matches < replaced
        const size_t cap = 41 + 2 + (size_t)len + (size_t)len / 8 + 64;
        filt = malloc((size_t)len + 4);
        tab = calloc(PNG_HASH, (size_t)(2 * q) * 4);
        png = malloc(cap);
        if (filt && tab && png) {
            pngTables();
            const u32 adler = filterRows(rgb, w * 3, h, filt);
            static const u8 SIG[16] = { 137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 'I', 'H', 'D', 'R' };
            memcpy(png, SIG, 16);
            u8 *o = put32(put32(png + 16, (u32)w), (u32)h);
            *o++ = 8; *o++ = 2; *o++ = 0; *o++ = 0; *o++ = 0;
            o = put32(o, crc32Of(png + 12, 17));
            u8 *idat = o;
            memcpy(idat + 4, "IDAT", 4);
            u8 *z = idat + 8;
            z[0] = 0x78; z[1] = 0x5E;
            // Store blocks if they're smaller
            o = deflateFixed(filt, len, tab, q, z + 2, (size_t)len + (size_t)((len + 32766) / 32767) * 5);
            if (!o) {
                o = z + 2;
                for (int k = 0; k < len; ) {
                    int n = len - k < 32767 ? len - k : 32767;
                    *o++ = len - k == n;
                    *o++ = (u8)n; *o++ = (u8)(n >> 8); *o++ = (u8)~n; *o++ = (u8)(~n >> 8);
                    memcpy(o, filt + k, (size_t)n);
                    o += n; k += n;
                }
            }
            o = put32(o, adler);
            const u32 zl = (u32)(o - z);
            put32(idat, zl);
            o = put32(o, crc32Of(idat + 4, zl + 4));
            static const u8 IEND[12] = { 0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82 };
            memcpy(o, IEND, 12);
            o += 12;
            *lenOut = (int)(o - png);
            free(filt); free(tab);
            u8 *fit = realloc(png, (size_t)*lenOut);
            return fit ? fit : png;
        }
    }
    free(filt); free(tab); free(png);
    stbi_write_force_png_filter = 1;
    stbi_write_png_compression_level = level;
    return stbi_write_png_to_mem(rgb, w * 3, w, h, 3, lenOut);
}
