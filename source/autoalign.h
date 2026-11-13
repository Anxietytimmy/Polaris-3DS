#ifndef POLARIS_AUTOALIGN_H
#define POLARIS_AUTOALIGN_H

#include <3ds.h>

typedef struct {
    bool ok;
    float dx, dy;
    char msg[48];
} AlignResult;

AlignResult runAutoAlign(const u16 *left, const u16 *right, int w, int h, float focalPx, float baselineMm);

#endif