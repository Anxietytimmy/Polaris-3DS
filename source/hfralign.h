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
bool hfrAlignEnabled(void);

// RGB888 of frame 1
u8 *hfrComposeRec(int i, int *picW, int *picH);

#endif
