// Camera frames -> JPG for videos, straight from 565. One whole picture per call, so every core can have its own
// Also crops, shrinks and lines both cameras up on the way, as there's no time for a pass of its own
#ifndef POLARIS_JPGFAST_H
#define POLARIS_JPGFAST_H

#include <3ds.h>
#include "settings.h"

#define JPG_HEAD 640          // more than the header needs
enum { JPG_ONE, JPG_PAIR, JPG_WIDE };   // left only, next to each other, right one behind the seam

typedef struct {
    int kind;
    int w, h;                 // of the picture, or one half of a pair. w is a multiple of 16
    int srcW, srcH;           // camera frame
    int x0, y0;               // first camera pixel used, x0 is even
    int stepX, stepY;         // camera pixels per pixel, 1 or 2. 2 is an average
    int quality;
} JpgView;

// Where a block starts in the right camera, 16.16
typedef struct { s32 u0, v0, uCol, vCol, uRow, vRow; } JpgRight;
typedef struct { u32 r, at; } JpgCoef;
typedef struct {
    JpgView v;
    int cols;                 // blocks across
    int fade0;                // the seam, in camera pixels
    u8 alpha[32];             // right camera's part of it, out of 32
    int headLen;
    u8 head[JPG_HEAD];
    JpgCoef q[2][64];
    u32 zero[2][32];          // two at a time, anything up to this rounds to 0
    u8 zig[64];               // where a coefficient goes in the file
    u32 dc[2][16], ac[2][256];   // code << 8 | length
} JpgFast;

bool jpgFastSetup(JpgFast *j, const JpgView *v);
// m = right camera -> left camera, can change with every frame
void jpgFastRight(const JpgFast *j, const Affine *m, JpgRight *out);
// Bytes written, 0 if it didn't fit. right and at are only needed for two cameras
int jpgFastEncode(const JpgFast *j, const u16 *left, const u16 *right, const JpgRight *at, u8 *out, int cap);

#endif
