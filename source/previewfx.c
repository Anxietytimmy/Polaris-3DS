// Filter previews in realtime
#include "previewfx.h"
#include "bluenoise.h"

static u8 q8(float v)
{
    v = v * 255.0f + 0.5f;
    return v <= 0.0f ? 0 : v >= 255.0f ? 255 : (u8)v;
}

// Run RGB+A from the last stage
static void passStage(PfStage *e)
{
    e->rgbFunc = PF_REPLACE; e->aFunc = PF_REPLACE;
    for (int i = 0; i < 3; i++) {
        e->rgbSrc[i] = PF_PREV; e->aSrc[i] = PF_PREV;
        e->rgbOp[i] = PF_OP_COLOR; e->aOp[i] = PF_OP_ALPHA;
    }
    e->scale = 1;
    e->cr = e->cg = e->cb = e->ca = 0;
}

static void rgb3(PfStage *e, int func, int s0, int o0, int s1, int o1, int s2, int o2)
{
    e->rgbFunc = func;
    e->rgbSrc[0] = s0; e->rgbOp[0] = o0;
    e->rgbSrc[1] = s1; e->rgbOp[1] = o1;
    e->rgbSrc[2] = s2; e->rgbOp[2] = o2;
}

static void alpha3(PfStage *e, int func, int s0, int o0, int s1, int o1, int s2, int o2)
{
    e->aFunc = func;
    e->aSrc[0] = s0; e->aOp[0] = o0;
    e->aSrc[1] = s1; e->aOp[1] = o1;
    e->aSrc[2] = s2; e->aOp[2] = o2;
}

int previewProgram(const PostOpts *p, bool forDither, PfStage out[PF_MAX_STAGES])
{
    const ColorOpt *col = &COLORS[p-> color < NUM_COLORS ? p->color : 0];
    // postfx factors
    float k = (256 + p->contrast * 40) / 256.0f;
    float s = (256 + p->sat * 72) / 256.0f;
    int n = 0;

    PfStage *e = &out[n++];
    passStage(e);
    rgb3(e, PF_REPLACE, PF_TEX, PF_OP_COLOR, PF_PREV, PF_OP_COLOR, PF_PREV, PF_OP_COLOR);
    alpha3(e, PF_REPLACE, PF_PRIMARY, PF_OP_ALPHA, PF_PREV, PF_OP_ALPHA, PF_PREV, PF_OP_ALPHA);

    if (col->mono) {
        // DOT3 brightness, IE 4 * sum(a - 0.5) * (b - 0.5)
        // Requires q = 0.5+ x / 2 and b = 0.5 + weight / 2 to get luma
        if ( k <= 1.0f){
            // Mainly so less contrast doesn't clip oddly
            rgb3(e, PF_MULADD, PF_TEX, PF_OP_COLOR, PF_CONST, PF_OP_R, PF_CONST, PF_OP_G);
            e->cr = q8(k * 0.5f);
            e->cg = q8(0.75f - k * 0.25f);
        } else {
            // More contrast clips itself to B/W, 0.5x scale -> 2x clams, -> q
            rgb3(e, PF_MULADD, PF_TEX, PF_OP_COLOR, PF_CONST, PF_OP_R, PF_CONST, PF_OP_G);
            e->cr = q8(k * 0.5f);
            e->cg = q8(0.5f - k * 0.25f);
            e = &out[n++];
            passStage(e);
            rgb3(e, PF_ADD_SIGNED, PF_PREV, PF_OP_COLOR, PF_PREV, PF_OP_COLOR, PF_PREV, PF_OP_COLOR);
            // q = x / 2 + 0.5 for DOT3
            e = &out[n++];
            passStage(e);
            rgb3(e, PF_MULADD, PF_PREV, PF_OP_COLOR, PF_CONST, PF_OP_R, PF_CONST, PF_OP_G);
            e->cr = 128;
            e->cg = 128;
        }
        e = &out[n++];
        passStage(e);
        rgb3(e, PF_DOT3, PF_PREV, PF_OP_COLOR, PF_CONST, PF_OP_COLOR, PF_PREV, PF_OP_COLOR);
        // 0.5 + (0.299, 0.587, 0.114) / 2
        e->cr = 166;
        e->cg = 202;
        e->cb = 142;
    } else if (p->sat || p->contrast) {
        // u = 0.5 + k * (t - 0.5) / 2
        rgb3(e, PF_MULADD, PF_TEX, PF_OP_COLOR, PF_CONST, PF_OP_R, PF_CONST, PF_OP_G);
        e->cr = q8(k * 0.5f);
        e->cg = q8(0.5f - k * 0.25f);
        if (p->sat) {
            // Brightness for u -> alpha
            // Y = 0.886 * (0.6625G + 0.3375 R) + 0.114B = 0.299R + 0.587G + 0.114B
            e = &out[n++];
            passStage(e);
            alpha3(e, PF_INTERPOLATE, PF_PREV, PF_OP_G, PF_PREV, PF_OP_R, PF_CONST, PF_OP_ALPHA);
            e->ca = 169;
            e = &out[n++];
            passStage(e);
            alpha3(e, PF_INTERPOLATE, PF_PREV, PF_OP_ALPHA, PF_PREV, PF_OP_B, PF_CONST, PF_OP_ALPHA);
            e->ca = 226;

            e = &out[n++];
            passStage(e);

            if (s <= 1.0f){
                // Y + s * (u - Y) -> 2v - 0.5
                rgb3(e, PF_INTERPOLATE, PF_PREV, PF_OP_COLOR, PF_PREV, PF_OP_ALPHA, PF_CONST, PF_OP_R);
                e->cr = q8(s);
                e = &out[n++];
                passStage(e);
                rgb3(e, PF_ADD_SIGNED, PF_PREV, PF_OP_COLOR, PF_PREV, PF_OP_COLOR, PF_PREV, PF_OP_COLOR);
            } else {
                // Saturation needs to be interpolated more than once
                // m = Y + (s / 2)(u - Y)
                // A = Y / 2 + 0.125
                // 4 * (m - A) = 2R
                rgb3(e, PF_INTERPOLATE, PF_PREV, PF_OP_COLOR, PF_PREV, PF_OP_ALPHA, PF_CONST, PF_OP_R);
                alpha3(e, PF_MULADD, PF_PREV, PF_OP_ALPHA, PF_CONST, PF_OP_G, PF_CONST, PF_OP_B);
                e->cr = q8(s * 0.5f);
                e->cg = 128;
                e->cb = 32;
                e = &out[n++];
                passStage(e);
                rgb3(e, PF_SUBTRACT, PF_PREV, PF_OP_COLOR, PF_PREV, PF_OP_ALPHA, PF_PREV, PF_OP_COLOR);
                e->scale = 4;
            }      
        } else {
            //2x back for contrast
            e = &out[n++];
            passStage(e);
            rgb3(e, PF_ADD_SIGNED, PF_PREV, PF_OP_COLOR, PF_PREV, PF_OP_COLOR, PF_PREV, PF_OP_COLOR);
        }
    }

        // Color, V * mul / 255 + add
        // Mono filters are dithered before tints are applied 
        if (p->color && !(forDither && col->mono)) {
            if ((col->mul[0] & col->mul[1] & col->mul[2]) != 255 && n < PF_MAX_STAGES){
                e = &out[n++];
                passStage(e);
                rgb3(e, PF_MODULATE, PF_PREV, PF_OP_COLOR, PF_CONST, PF_OP_COLOR, PF_PREV, PF_OP_COLOR);
                e->cr = col->mul[0];
                e->cg = col->mul[1];
                e->cb = col->mul[2];
            }
            // Color doesn't need to be added
            if ((col->add[0] | col->add[1] | col->add[2]) && n < PF_MAX_STAGES) {
                e = &out[n++];
                passStage(e);
                rgb3(e, PF_ADD, PF_PREV, PF_OP_COLOR, PF_CONST, PF_OP_COLOR, PF_PREV, PF_OP_COLOR);
                e->cr = col->add[0];
                e->cg = col->add[1];
                e->cb = col->add[2];
            }
        }
        alpha3(&out[n - 1], PF_REPLACE, PF_PRIMARY, PF_OP_ALPHA, PF_PREV, PF_OP_ALPHA, PF_PREV, PF_OP_ALPHA);
        return n;
    
}

static const u8 BAYER4[4][4] = { { 0, 8, 2, 10 }, { 12, 4, 14, 6 }, { 3, 11, 1, 9 }, { 15, 7, 13, 5 } };

static int ditherLevels(const PostOpts *p)
{
    if (p->dither == DITHER_FS1 || p->dither == DITHER_BAYER1) return 2;
    if (p->dither == DITHER_FS2 || p->dither == DITHER_BAYER2) return 4;
    return 0;
}

int previewDitherDraws(const PostOpts *p) { int l = ditherLevels(p); return l ? l - 1 : 0; }
bool previewDitherNoise(const PostOpts *p) { return p->dither == DITHER_FS1 || p->dither == DITHER_FS2; }

// Quantize
static int quantize(int v, int offset, int levels)
{
    int val = v + offset;
    if (val <= 0) return 0;
    if (val >= 255) return levels - 1;
    int x = val * (levels - 1);
    return (x + 128 + ((x + 128) >> 8)) >> 8;   // div255
}

// Pixels are enabled when v > t, to t must be one below lowest v that reaches k
static u8 threshold(int offset, int levels, int k)
{
    for (int v = 0; v < 256; v++)
        if (quantize(v, offset, levels) >= k) return (u8)(v > 0 ? v - 1 : 0);
    return 255;
}

void previewThresholds(u8 *rgba, int size, bool noise)
{
    for (int y = 0; y < size; y++)
        for (int x = 0; x < size; x++) {
            u8 *o = rgba + ((size_t)y * size + x) * 4;
            for (int c = 0; c < 4; c++) {
                int levels = c == 3 ? 2 : 4, k = c == 3 ? 1 : c + 1;
                int step = 255 / (levels - 1);
                int off;
                if (noise) {
                    int r = BLUE_NOISE[(y % BLUE_NOISE_SIZE) * BLUE_NOISE_SIZE + x % BLUE_NOISE_SIZE];
                    off = ((r * 2 + 1) * step >> 9) - step / 2;
                } else {
                    off = ((BAYER4[y & 3][x & 3] * 2 + 1) * step >> 5) - step / 2;
                }
                o[c] = threshold(off, levels, k);
            }
        }
}

// Draw dither pass, clamp(4 * (v - t)) x4 x4 x4 = 1 for any v above t, else 0
// TEV cant round, so scale 0/1 to one level and apply mono tints there
int previewDitherProgram(const PostOpts *p, int k, PfStage out[PF_MAX_STAGES])
{
    const ColorOpt *col = &COLORS[p->color < NUM_COLORS ? p->color : 0];
    int draws = previewDitherDraws(p);
    if (draws <= 0) return 0;
    static const u8 OPS[3] = { PF_OP_R, PF_OP_G, PF_OP_B };
    int n = 0;

    PfStage *e = &out[n++];
    passStage(e);
    rgb3(e, PF_SUBTRACT, PF_TEX, PF_OP_COLOR, PF_TEX1, draws == 1 ? PF_OP_ALPHA : OPS[k], PF_PREV, PF_OP_COLOR);
    alpha3(e, PF_REPLACE, PF_PRIMARY, PF_OP_ALPHA, PF_PREV, PF_OP_ALPHA, PF_PREV, PF_OP_ALPHA);
    e->scale = 4;
    for (int i = 0; i < 3; i++) {
        e = &out[n++];
        passStage(e);
        e->scale = 4;
    }

    // Add a step per draw, either 1/draws of a full pass or tint for mono
    bool tint = col->mono && p->color;
    e = &out[n++];
    passStage(e);
    rgb3(e, PF_MODULATE, PF_PREV, PF_OP_COLOR, PF_CONST, PF_OP_COLOR, PF_PREV, PF_OP_COLOR);
    e->cr = (u8)(((tint ? col->mul[0] : 255) + draws / 2) / draws);
    e->cg = (u8)(((tint ? col->mul[1] : 255) + draws / 2) / draws);
    e->cb = (u8)(((tint ? col->mul[2] : 255) + draws / 2) / draws);

    // Tint offset
    if (tint && k == 0 && (col->add[0] | col->add[1] | col->add[2])) {
        e = &out[n++];
        passStage(e);
        rgb3(e, PF_ADD, PF_PREV, PF_OP_COLOR, PF_CONST, PF_OP_COLOR, PF_PREV, PF_OP_COLOR);
        e->cr = col->add[0];
        e->cg = col->add[1];
        e->cb = col->add[2];
    }
    return n;
}

int previewLerpProgram(u8 w, PfStage out[PF_MAX_STAGES])
{
    PfStage *e = &out[0];
    passStage(e);
    // 128 / 255 and 127 / 255 = 1
    rgb3(e, PF_INTERPOLATE, PF_TEX, PF_OP_COLOR, PF_TEX1, PF_OP_COLOR, PF_CONST, PF_OP_ALPHA);
    alpha3(e, PF_REPLACE, PF_PRIMARY, PF_OP_ALPHA, PF_PREV, PF_OP_ALPHA, PF_PREV, PF_OP_ALPHA);
    e->ca = w;
    return 1;
}

int previewDenoiseRadius(const PostOpts *p) 
{
    return p->denoise == 1 ? 1 : p->denoise >= 2 ? 2 : 0;
}

// Use distance from pixel to its average as 16 * (dr^2 + dg^2 + db^2) / 255, squared in DOT3
int previewDenoiseProgram(const PostOpts *p, PfStage out[PF_MAX_STAGES])
{
    static const u8 THR[4] = { 0, 30, 36, 54 };
    static const u8 GAIN_LOG2[4] = { 0, 3, 3, 2 };
    int level = p->denoise < 4 ? p->denoise : 3;
    if (!level) return 0;
    int n = 0;
    
    // 0.5 + d per channel
    PfStage *e = &out[n++];
    passStage(e);
    rgb3(e, PF_ADD_SIGNED, PF_TEX, PF_OP_COLOR, PF_TEX1, PF_OP_INV, PF_PREV, PF_OP_COLOR);
    alpha3(e, PF_REPLACE, PF_PRIMARY, PF_OP_ALPHA, PF_PREV, PF_OP_ALPHA, PF_PREV, PF_OP_ALPHA);
    // 0.5 + 2d, (higher res once ^2)
    e = &out[n++];
    passStage(e);
    rgb3(e, PF_ADD_SIGNED, PF_PREV, PF_OP_COLOR, PF_PREV, PF_OP_COLOR, PF_PREV, PF_OP_COLOR);
    e = &out[n++];
    passStage(e);
    rgb3(e, PF_DOT3, PF_PREV, PF_OP_COLOR, PF_PREV, PF_OP_COLOR, PF_PREV, PF_OP_COLOR);

    // ramp 0 -> 1 (ie pixel -> kept) over 256 >> GAIN_LOG2
    int thr = THR[level], g = GAIN_LOG2[level];
    // Centre at half even split distance
    int mid = (8 * thr * thr + 3 * 255 / 2) / (3 * 255);
    int lo = mid - (128 >> g);
    if (lo < 0) lo = 0;
    e = &out[n++];
    passStage(e);
    rgb3(e, PF_SUBTRACT, PF_PREV, PF_OP_COLOR, PF_CONST, PF_OP_COLOR, PF_PREV, PF_OP_COLOR);
    e->cr = e->cg = e->cb = (u8)lo;
    e->scale = 4;
    if (g > 2) {
        e = &out[n++];
        passStage(e);
        e->scale = (u8)(1 << (g - 2));
    }
    e = &out[n++];
    passStage(e);
    rgb3(e, PF_INTERPOLATE, PF_TEX, PF_OP_COLOR, PF_TEX1, PF_OP_COLOR, PF_PREV, PF_OP_COLOR);
    return n;


}

// O = PX + d * amt / 4, where d = luma(px) - luma(3x3)
// S0 makes 0.5 + (a-b) per ch, -> DOT3 gives 4 * sum ((x - 0.5) * (w - 0.5))
// w = 0.5 + k * luma(weight) / 4. Leaving k * luma(a - b), with negatives clamped to 0
int previewSharpenProgram(const PostOpts *p, bool neg, PfStage out[PF_MAX_STAGES])
{
    static const u8 AMT[4] = { 0, 2, 4, 7 };
    static const u8 LUMA_W[3] = { 77, 150, 29 };   // postfx.c luma(), / 256
    int amt = AMT[p->sharpen < 4 ? p->sharpen : 3];
    if (!amt) return 0;

    PfStage *e = &out[0];
    passStage(e);
    if (!neg) rgb3(e, PF_ADD_SIGNED, PF_TEX, PF_OP_COLOR, PF_TEX1, PF_OP_INV, PF_PREV, PF_OP_COLOR);
    else      rgb3(e, PF_ADD_SIGNED, PF_TEX1, PF_OP_COLOR, PF_TEX, PF_OP_INV, PF_PREV, PF_OP_COLOR);
    alpha3(e, PF_REPLACE, PF_PRIMARY, PF_OP_ALPHA, PF_PREV, PF_OP_ALPHA, PF_PREV, PF_OP_ALPHA);

    e = &out[1];
    passStage(e);
    rgb3(e, PF_DOT3, PF_PREV, PF_OP_COLOR, PF_CONST, PF_OP_COLOR, PF_PREV, PF_OP_COLOR);
    // w - 0.5 = (amt / 4) * (LUMA_W / 256) / 4, in 255ths: amt * LUMA_W * 255 / 4096
    u8 *c[3] = { &e->cr, &e->cg, &e->cb };
    for (int i = 0; i < 3; i++) *c[i] = (u8)(128 + (amt * LUMA_W[i] * 255 + 2048) / 4096);
    if (neg) return 2;

    // Keep half brightended picture to save a draw.
    e = &out[2];
    passStage(e);
    rgb3(e, PF_ADD, PF_PREV, PF_OP_COLOR, PF_TEX, PF_OP_COLOR, PF_PREV, PF_OP_COLOR);
    return 3;
}
