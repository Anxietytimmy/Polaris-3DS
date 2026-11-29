#ifndef POLARIS_AUTOALIGN_H
#define POLARIS_AUTOALIGN_H

#include <3ds.h>

typedef struct {
    bool ok;
    float dx, dy;
    char msg[48];
} AlignResult;

AlignResult runAutoAlign(const u16 *left, const u16 *right, int w, int h, float focalPx, float baselineMm);


int  alignDownsampleFactor(int w, int h);
void alignDownsample(const u16 *src, int w, int h, u8 *dst);   // CPU version of the shrink
AlignResult alignMeasureLuma(const u8 *L, const u8 *R, int sw, int sh, int ds, int w, float focalPx, float baselineMm, u64 t0);

// Set reference frames and align for them
void alignSetReference(const u16 *ref, int w, int h);
bool alignToReference(const u16 *img, int maxShiftPx, float *dx, float *dy);

#endif