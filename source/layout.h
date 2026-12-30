// and still im waiting
// for my muse

// to come
// and still the beating 
// of this lonely 
// into the star stolen sky
// into the last resort

// into the story I wrote

#ifndef POLARIS_LAYOUT_H
#define POLARIS_LAYOUT_H

#include <3ds.h>
#include "settings.h"
#include "autoalign.h"

// Stores photo data required for computing layouts
typedef struct {
    float camW, camH;
    float rowH;              // height of a row in pixels, 2 if every other one is missing
    Affine rightXf;
    float canvasX0, canvasX1;
    float originX, originY, kx, ky;
    float dispW, dispH;
    float extPct;
} View;

extern View view;
// Camera resolution, unless fast modes are enabled
extern const SizeOpt *fastSize;
static inline const SizeOpt *streamSize(const Settings *s) { return fastSize ? fastSize : &SIZES[s->size]; }
void layoutLoadCalibration(void);
const CAMU_StereoCameraCalibrationData *layoutCalibration(void);

// distance between cameras
float layoutBaseLineMm(void);


void layoutCompute(const Settings *s, bool wideScreen);
void applyXf(const Affine *m, float x, float y, float *ox, float *oy);
// Focal length in pixels
float focalPx(void);
// Camera shift in pixels
// Right camera shift
float currentShift(const Settings *s);;

void layoutAutoAlign(Settings *s, const u16 *left, const u16 *right, char *msg, size_t msgSize);
// Shift measured externally
void layoutApplyAlign(Settings *s, const AlignResult *r, float measuredW, bool live);
bool layoutAutoOn(void);
void layoutAutoOff(void);

#endif