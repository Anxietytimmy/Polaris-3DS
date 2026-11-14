#ifndef POLARIS_AUTOALIGN_H
#define POLARIS_AUTOALIGN_H

#include <3ds.h>

typedef struct {
    bool ok;
    float dx, dy;
    char msg[48];
} AlignResult;

AlignResult runAutoAlign(const u16 *left, const u16 *right, int w, int h, float focalPx, float baselineMm);

// Set reference frames and align for them
void alignSetReference(const u16 *ref, int w, int h);
bool alignToReference(const u16 *img, int maxShiftPx, float *dx, float *dy);

#endif