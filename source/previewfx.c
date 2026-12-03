// Filter previews in realtime
#include "previewfx.h"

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

int previewProgram(const PostOpts *p, PfStage out[PF_MAX_STAGES])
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
        if (p->color) {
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