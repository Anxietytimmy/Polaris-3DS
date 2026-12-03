// So light is cool and all but the 3ds kinda stinks at low light.
// To handle that, we will now employ the insane technique of stacking images
// Also known as the thing that completely fucks over my space pictures 

#include <3ds.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "stack.h"
#include "autoalign.h"
#include "settings.h"
#include "workers.h"

// How much a frame can shift from the previous one visually and still count towards the final result
#define STACK_MAX_SHIFT 48

static u32 *accRB = NULL;
static u16 *accG = NULL;
static u8 *accN = NULL;
static int sW, sH, target, added, skipped;
#define ACC_R(i) (accRB[i] & 0xFFFFu)
#define ACC_B(i) (accRB[i] >> 16)

// Free and reset image data
void stackAbort(void)
{
    free(accRB); 
    free(accG); 
    free(accN);
    accRB = NULL;
    accG = NULL;
    accN = NULL;
    added = skipped = target = 0;
}

bool stackBegin(int w, int h, int frames)
{
    stackAbort();
    size_t n = (size_t)w * h;
    if (frames > 255) frames = 255;
    accRB = calloc(n, sizeof(u32));
    accG = calloc(n, sizeof(u16));
    accN = calloc(n, sizeof(u8));
    if (!accRB || !accG || !accN) { stackAbort(); return false; }
    sW = w; sH = h; target = frames;
    return true;
}

// 565 -> red and blue << 16
static inline u32 rb0f(u32 p)
{
    u32 r5 = (p >> 11) & 31, b5 = p & 31;
    return ((r5 << 3) | (r5 >> 2)) | (((b5 << 3) | (b5 >> 2)) << 16);
}

// 565 -> geen
// WHY IS HE GEEN
static inline u32 g0f(u32 p)
{
    u32 g6 = (p >> 5) & 63;
    return (g6 << 2) | (g6 >> 4);
}

// Blend 2 packed values
static inline u32 lerpRB(u32 a, u32 b, u32 f)
{
    return ((a * (256 - f) + b * f + 0x00800080u) >> 8) & 0x00FF00FFu;
}

static u32 rowRB[WORKERS_SLOTS][2][MAX_CAM_W];
static u16 rowG[WORKERS_SLOTS][2][MAX_CAM_W];

static void shiftRow(const u16 *src, int xa, int xb, int ix, int fx, u32 *outRB, u16 *outG)
{
    const u16 *s = src + ix;
    if (fx == 0) {
        for (int x = xa; x < xb; x++) { 
            u32 p = s[x];
            outRB[x] = rb0f(p); 
            outG[x] = (u16)g0f(p); }
        return;
    }
    u32 p0 = s[xa], rb0 = rb0f(p0), g0 = g0f(p0);
    for (int x = xa; x < xb; x++) {
        u32 p1 = s[x + 1], rb1 = rb0f(p1), g1 = g0f(p1);
        outRB[x] = lerpRB(rb0, rb1, (u32)fx);
        outG[x] = (u16)((g0 * (256 - fx) + g1 * fx + 128) >> 8);
        rb0 = rb1; g0 = g1;
    }
}

typedef struct {
    const u16 *img;
    int ix, iy, fx, fy, xa, xb, ya;
} AccJob;

// Accumulate rowws ya+start through ya+end-1
static void accumulateRows(int start, int end, int slot, void *arg)
{
    const AccJob *j = (const AccJob *)arg;
    const u16 *img = j->img;
    int ix = j->ix, iy = j->iy, fx = j->fx, fy = j->fy, xa = j->xa, xb = j->xb;
    int y0 = j->ya + start, y1 = j->ya + end;
    u32 (*rowRBs)[MAX_CAM_W] = rowRB[slot];
    u16 (*rowGs)[MAX_CAM_W] = rowG[slot];

    int cur = 0;
    shiftRow(img + (y0 + iy) * sW, xa, xb, ix, fx, rowRBs[0], rowGs[0]);
    for (int y = y0; y < y1; y++) {
        const u32 *rb0 = rowRBs[cur], *rb1 = rowRBs[cur ^ 1];
        const u16 *g0 = rowGs[cur], *g1 = rowGs[cur ^ 1];
        if (fy) shiftRow(img + (y + iy + 1) * sW, xa, xb, ix, fx, rowRBs[cur ^ 1], rowGs[cur ^ 1]);
        size_t o = (size_t)y * sW;
        if (fy == 0) {
            for (int x = xa; x < xb; x++) {
                accRB[o + x] += rb0[x];
                accG[o + x] += g0[x];
                accN[o + x]++;
            }
        } else {
            u32 wf = (u32)fy, wi = 256 - wf;
            for (int x = xa; x < xb; x++) {
                accRB[o + x] += lerpRB(rb0[x], rb1[x], wf);
                accG[o + x] += (u16)((g0[x] * wi + g1[x] * wf + 128) >> 8);
                accN[o + x]++;
            }
            cur ^= 1;
        }
        if (!fy && y + 1 < y1) shiftRow(img + (y + 1 + iy) * sW, xa, xb, ix, fx, rowRBs[cur], rowGs[cur]);
    }
}

// Acumulate accross cores
static void accumulate(const u16 *img, float dx, float dy)
{
    float sx = -dx, sy = -dy;
    AccJob j;
    j.img = img;
    j.ix = (int)floorf(sx); j.iy = (int)floorf(sy);
    j.fx = (int)((sx - j.ix) * 256.0f); j.fy = (int)((sy - j.iy) * 256.0f);
    if (j.fx > 255) j.fx = 255;
    if (j.fy > 255) j.fy = 255;

    j.xa = -j.ix > 0 ? -j.ix : 0; j.xb = (j.fx ? sW - 1 : sW) - j.ix;
    j.ya = -j.iy > 0 ? -j.iy : 0;
    int yb = (j.fy ? sH - 1 : sH) - j.iy;
    if (j.xb > sW) j.xb = sW;
    if (yb > sH) yb = sH;
    if (j.xa >= j.xb || j.ya >= yb) return;

    parallelFor(yb - j.ya, 16, accumulateRows, &j);
}




bool stackAdd(const u16 *frame)
{
    if (!accRB) return false;
    if (added == 0) {
        // Use the first frame as a refernce for all others
        alignSetReference(frame, sW, sH);  
        accumulate(frame, 0.0f, 0.0f);
        added = 1;
    } else {
        float dx, dy;
        if (alignToReference(frame, STACK_MAX_SHIFT, &dx, &dy)) {
            accumulate(frame, dx, dy);
            added++;
        } else {
            skipped++;
        }
    }
    // stop once max accumulation has been reached, or give up after too many failures.
    return added >= target || skipped >= target;
}

int stackCount(void) { return added; }
int stackSkipped(void) { return skipped; }

// Boost exposure IF enabled
#define LUT_N 4096

static float toLinear(float v)   
{ 
    return powf(v, 2.2f); 
}  

static float fromLinear(float v)
{
    return powf(v, 1.0f / 2.2f);
}

// Soft made for hightlights
static float shoulder(float x)
{
    if (x <= 0.8f) return x;
    return 0.8f + 0.2f * (1.0f - expf(-(x - 0.8f) * 5.0f));
}

// recip31 of frame counts to remove devision from averages
static u32 recipN[256];

static inline int avg12(u32 sum, int c) 
{
    int v = (int)mulDiv(sum * 16u + ((u32)c >> 1), recipN[c]);
    return v < LUT_N ? v : LUT_N - 1; 
}

// Build black levels and gain
// What do you mean a night mode should in fact, boost brightness
// output 8bit data + 8 fraction bits, so the last step can be dithered 
static float buildBoostLut(u16 *lut, size_t n, int frames)
{
    // Histogram of the brightest channel of each pixel
    static u32 hist[LUT_N];
    memset(hist, 0, sizeof hist);
    size_t counted = 0;
    for (size_t i = 0; i < n; i++) {
        int c = accN[i];
        if (!c) continue;
        int r = avg12(ACC_R(i), c), g = avg12(accG[i], c), b = avg12(ACC_B(i), c);
        int m = r > g ? (r > b ? r : b) : (g > b ? g : b);
        hist[m]++; counted++;
    }
    if (!counted) counted = 1;

    // Black level 
    size_t lo = counted / 200, acc = 0;
    int black = 0;
    for (int v = 0; v < LUT_N; v++) { acc += hist[v]; if (acc > lo) { black = v; break; } }
    const float toUnit = 1.0f / (float)(LUT_N -1);
    float blackLin = toLinear(black * toUnit);
    if (blackLin > 0.02f) blackLin = 0.02f;         

    // Average brightness
    double sumLin = 0.0;
    for (int v = 0; v < LUT_N; v++) {
        if (!hist[v]) continue;
        float x = toLinear(v * toUnit) - blackLin;
        if (x > 0.0f) sumLin += (double)x * hist[v];
    }
    float meanLin = (float)(sumLin / counted);
    if (meanLin < 1e-5f) meanLin = 1e-5f;

    const float target = 0.10f;   
    float gain = target / meanLin;
    if (gain > (float)frames) gain = (float)frames;
    if (gain < 1.0f) gain = 1.0f;

    for (int v = 0; v < LUT_N; v++) {
        float x = toLinear(v * toUnit) - blackLin;
        if (x < 0.0f) x = 0.0f;
        float y = fromLinear(shoulder(x * gain));
        if (y > 1.0f) y = 1.0f;
        lut[v] = (u16)(y * 255.0f * 256.0f + 0.5f);
    }
    return gain;
}


// Row colors
typedef struct { u8 *rgb; const u16 *lut; u16 *raw; } FinishJob;

static const u8 DITHER4[4][4] = {
    { 8, 136, 40, 168 }, { 200, 72, 232, 104 },
    { 56, 184, 24, 152 }, { 248, 120, 216, 88 },
};

static void finishRows(int start, int end, int slot, void *arg)
{
    const FinishJob *f = (const FinishJob *)arg;
    u8 *rgb = f->rgb;
    const u16 *lut = f->lut;
    for (int y = start; y < end; y++) {
        const u8 *th = DITHER4[y & 3];
    
        for (int x = 0; x < sW; x++) {
            size_t i = (size_t)y * sW + x;
            int c = accN[i];
            if (c == 0) {
                rgb[i * 3] = rgb[i * 3 + 1] = rgb[i * 3 + 2] = 0;
                if (f->raw) f->raw[i * 3] = f->raw[i * 3 + 1] = f->raw[i * 3 + 2] = 0;
                continue;
            }
            int r = avg12(ACC_R(i), c), g = avg12(accG[i], c), b = avg12(ACC_B(i), c);
            u32 t = th[x & 3];
            rgb[i * 3 + 0] = (u8)((lut[r] + t) >> 8);
            rgb[i * 3 + 1] = (u8)((lut[g] + t) >> 8);
            rgb[i * 3 + 2] = (u8)((lut[b] + t) >> 8);

            // keep 12bit data in RAW
            if (f->raw) { f->raw[i * 3 + 0] = (u16)r; f->raw[i * 3 + 1] = (u16)g; f->raw[i * 3 + 2] = (u16)b; }

        }
    }
}



u8 *stackFinish(int *w, int *h, bool boost, float *gainOut, u16 **rawOut)
{
    if (!accRB) return NULL;
    size_t n = (size_t)sW * sH;
    u8 *rgb = malloc(n * 3);
    u16 *raw = (rgb && rawOut) ? malloc(n * 3 * sizeof(u16)) : NULL;
    if (rawOut) *rawOut = raw;
    float gain = 1.0f;
    for (int c = 1; c < 256; c++) 
    recipN[c] = recip31((u32)c);
    if (rgb) {
        static u16 lut[LUT_N];
        if (boost) gain = buildBoostLut(lut, n, added);
        else for (int v = 0; v < LUT_N; v++) lut[v] = (u16)(v * 16 < 65280 ? v * 16 : 65280);   // plain average
        FinishJob f = { rgb, lut, raw };
        parallelFor(sH, 16, finishRows, &f);
        *w = sW;
        *h = sH; 
    }
    if (gainOut) *gainOut = gain;
    stackAbort();
    return rgb;
}
