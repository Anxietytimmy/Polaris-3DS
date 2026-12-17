#ifndef POLARIS_PREVIEWFX_H
#define POLARIS_PREVIEWFX_H

#include <3ds.h>
#include "settings.h"

#define PF_MAX_STAGES 6

// Same as GPU_* combine 
enum { PF_REPLACE, PF_MODULATE, PF_ADD, PF_ADD_SIGNED, PF_INTERPOLATE, PF_SUBTRACT, PF_DOT3, PF_MULADD };

enum { PF_PREV, PF_TEX, PF_CONST, PF_PRIMARY, PF_TEX1 };

enum { PF_OP_COLOR, PF_OP_ALPHA, PF_OP_R, PF_OP_G, PF_OP_B, PF_OP_INV };  

typedef struct {
    u8 rgbFunc, aFunc;
    u8 rgbSrc[3], aSrc[3];
    u8 rgbOp[3], aOp[3];
    u8 scale;        // RGB result x1, x2 or x4
    u8 cr, cg, cb, ca;   // stage constant
} PfStage;

// Fills out[] for s0 texture ->
// Last stage always outputs alpha
// forDither: first of the two dither passes, mono tint is left for the second pass
int previewProgram(const PostOpts *p, bool forDither, PfStage out[PF_MAX_STAGES]);

// Realtime dither, 2nd pass gets a color toned image against a threshold
int previewDitherDraws(const PostOpts *p);
// Floyd-Steinberg modes preview with blue noise, Bayer modes with the same as their saved counterparts
bool previewDitherNoise(const PostOpts *p);
// Stages for draw k
int previewDitherProgram(const PostOpts *p, int k, PfStage out[PF_MAX_STAGES]);
// Threshold texels, as RGBA Bytes per texel, size x size and rows top to bottom
// Pixels are displayed once their values are above set threshold.
void previewThresholds(u8 *rgba, int size, bool noise);

// Live sharpening uses the same mask on brightness, while drawing blur averages textures 1/0 
int previewLerpProgram(u8 w, PfStage out[PF_MAX_STAGES]);

// Denoise in real time, average 3x3 or 5x5
int previewDenoiseRadius(const PostOpts *p);
int previewDenoiseProgram(const PostOpts *p, PfStage out[PF_MAX_STAGES]);

// Sharpened draw = k * luma(T0 - T1), clamped at 0
// where t0 contains picture data, and t1 contains blur.
int previewSharpenProgram(const PostOpts *p, bool neg, PfStage out[PF_MAX_STAGES]);

#endif
