#ifndef POLARIS_PREVIEWFX_H
#define POLARIS_PREVIEWFX_H

#include <3ds.h>
#include "settings.h"

#define PF_MAX_STAGES 6

// Same as GPU_* combine 
enum { PF_REPLACE, PF_MODULATE, PF_ADD, PF_ADD_SIGNED, PF_INTERPOLATE, PF_SUBTRACT, PF_DOT3, PF_MULADD };

enum { PF_PREV, PF_TEX, PF_CONST, PF_PRIMARY };

enum { PF_OP_COLOR, PF_OP_ALPHA, PF_OP_R, PF_OP_G, PF_OP_B };

typedef struct {
    u8 rgbFunc, aFunc;
    u8 rgbSrc[3], aSrc[3];
    u8 rgbOp[3], aOp[3];
    u8 scale;        // RGB result x1, x2 or x4
    u8 cr, cg, cb, ca;   // stage constant
} PfStage;

// Fills out[] for s0 texture ->
// Last stage always outputs alpha
int previewProgram(const PostOpts *p, PfStage out[PF_MAX_STAGES]);

#endif
