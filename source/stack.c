// So light is cool and all but the 3ds kinda stinks at low light.
// To handle that, we will now employ the insane technique of stacking images
// Also known as the thing that completely fucks over my space pictures 

#include <3ds.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "stack.h"
#include "autoalign.h"

// How much a frame can shift from the previous one visually and still count towards the final result
#define STACK_MAX_SHIFT 40

static u16 *accR = NULL, *accG = NULL, *accB = NULL;
static u8 *accN = NULL;
static int sW, sH, target, added, skipped;

// Free and reset image data
void stackAbort(void)
{
    free(accR); free(accG); free(accB); free(accN);
    accR = accG = accB = NULL; accN = NULL;
    added = skipped = target = 0;
}

bool stackBegin(int w, int h, int frames)
{
    stackAbort();
    size_t n = (size_t)w * h;
    accR = calloc(n, sizeof(u16));
    accG = calloc(n, sizeof(u16));
    accB = calloc(n, sizeof(u16));
    accN = calloc(n, sizeof(u8));
    if (!accR || !accG || !accB || !accN) { stackAbort(); return false; }
    sW = w; sH = h; target = frames;
    return true;
}

static inline void expand565(u16 p, int *r, int *g, int *b)
{
    int r5 = (p >> 11) & 31, g6 = (p >> 5) & 63, b5 = p & 31;
    *r = (r5 << 3) | (r5 >> 2);
    *g = (g6 << 2) | (g6 >> 4);
    *b = (b5 << 3) | (b5 >> 2);
}

// Accumulate image data
static void accumulate(const u16 *img, float dx, float dy)
{
    float sx = -dx, sy = -dy;
    int ix = (int)floorf(sx), iy = (int)floorf(sy);
    int fx = (int)((sx - ix) * 256.0f), fy = (int)((sy - iy) * 256.0f);   
    int w00 = (256 - fx) * (256 - fy), w01 = fx * (256 - fy);
    int w10 = (256 - fx) * fy, w11 = fx * fy;                     

    for (int y = 0; y < sH; y++) {
        int yy = y + iy;
        if (yy < 0 || yy + 1 >= sH) continue;
        const u16 *row0 = img + yy * sW, *row1 = row0 + sW;
        size_t o = (size_t)y * sW;
        for (int x = 0; x < sW; x++) {
            int xx = x + ix;
            if (xx < 0 || xx + 1 >= sW) continue;
            int r0, g0, b0, r1, g1, b1, r2, g2, b2, r3, g3, b3;
            expand565(row0[xx], &r0, &g0, &b0);
            expand565(row0[xx + 1], &r1, &g1, &b1);
            expand565(row1[xx], &r2, &g2, &b2);
            expand565(row1[xx + 1], &r3, &g3, &b3);
            accR[o + x] += (u16)((r0 * w00 + r1 * w01 + r2 * w10 + r3 * w11 + 32768) >> 16);
            accG[o + x] += (u16)((g0 * w00 + g1 * w01 + g2 * w10 + g3 * w11 + 32768) >> 16);
            accB[o + x] += (u16)((b0 * w00 + b1 * w01 + b2 * w10 + b3 * w11 + 32768) >> 16);
            accN[o + x]++;
        }
    }
}

bool stackAdd(const u16 *frame)
{
    if (!accR) return false;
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

u8 *stackFinish(int *w, int *h)
{
    if (!accR) return NULL;
    size_t n = (size_t)sW * sH;
    u8 *rgb = malloc(n * 3);
    if (rgb) {
        for (size_t i = 0; i < n; i++) {
            int c = accN[i];
            if (c == 0) { rgb[i * 3] = rgb[i * 3 + 1] = rgb[i * 3 + 2] = 0; continue; }
            rgb[i * 3 + 0] = (u8)((accR[i] + c / 2) / c);
            rgb[i * 3 + 1] = (u8)((accG[i] + c / 2) / c);
            rgb[i * 3 + 2] = (u8)((accB[i] + c / 2) / c);
        }
        *w = sW; *h = sH;
    }
    stackAbort();
    return rgb;
}
