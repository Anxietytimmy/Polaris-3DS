#ifndef POLARIS_PHOTO_H
#define POLARIS_PHOTO_H

#include <3ds.h>
#include "settings.h"

// Photo save location
#define PHOTO_DIR "sdmc:/Polaris"

// Search for unused filename numbers.
void photoInit(void);

// Copies camera data and saves
// Takes given camera, resolution, transform and width for dual mode
// X0 for 3D.
void startPhoto(const Settings *s, const u16 *left, const u16 *right, int w, int h, const Affine *xf, int outX0, int outW);

void startPhotoRGB(const Settings *s, u8 *rgb, int w, int h);

void startPhotoFrames(const Settings *s, const u16 *left, const u16 *right, int w, int h, const Affine *xf, int outX0, int outW);
bool photoLastFailed(void);

bool photoBusy(void);           // true if a photo is being written
void waitPhotoThread(void);     // Blocks if a save is occuring
const char *photoStatusText(void);

// time spend allocating/writing 
const char *photoTimingText(void);

#endif