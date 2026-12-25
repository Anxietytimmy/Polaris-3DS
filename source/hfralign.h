#ifndef POLARIS_HFRALIGN_H
#define POLARIS_HFRALIGN_H

#include <3ds.h>
#include "settings.h"


// Displacement grid
#define HA_MAX_NODES 1024
typedef struct {
    int gw, gh;
    float x0, y0, step;
    s32 du[HA_MAX_NODES], dv[HA_MAX_NODES];
} HfrField;

void hfrAlignEnable(bool on);

// Crop cam1, or warp cam2 into cam1's view (by field f when given, fill covers past cam2's edge)
// done/pct: optional row counter and percent for progress
u8 *hfrCompose(const u16 *cam1, const u16 *cam2, const u16 *fill, const HfrField *f, int w, int h, const Affine *xf, int outX0, int outW, int *picW,
               volatile int *done, volatile int *pct);

// RGB888 of frame 1
u8 *hfrComposeRec(int i, int *picW, int *picH);

// Frame drawn rows at a time, reduces memory accesses
typedef struct HfrRows HfrRows;
HfrRows *hfrRowsBegin(int i, int *picW, int *picH);
void hfrRowsDraw(const HfrRows *r, int y0, int y1, u8 *out);
void hfrRowsEnd(HfrRows *r);

#endif
