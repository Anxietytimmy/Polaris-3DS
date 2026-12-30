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

void startPhotoRGB(const Settings *s, u8 *rgb, u16 *raw12, int w, int h, float rawGain);

void startPhotoFrames(const Settings *s, const u16 *left, const u16 *right, int w, int h, const Affine *xf, int outX0, int outW);
bool photoLastFailed(void);

bool photoBusy(void);           // true if a photo is being written
void waitPhotoThread(void);     // Blocks if a save is occuring
const char *photoStatusText(void);

void photoPrepareRaw(bool on);

// time spend allocating/writing 
const char *photoTimingText(void);

// Saving frames from ram as gifs.
// Compose parts when a photo would be 2 seperate files
int photoComposeParts(int mode, bool fbSide, bool hasRight);
// Hold picture buffer
void picHold(bool on);
void picTrim(void); 
u8 *picAlloc(size_t n);
void picFree(u8 *p);
u8 *photoCompose(int part, int mode, bool fbSide, const u16 *left, const u16 *right, int w, int h,
                 const Affine *xf, int outX0, int outW, int *picW, int *picH, const char **suffix);
// Next free POL_ number
int photoTakeNumber(void);
// Same as photoCompose, but leaves whole view 58fps frames at half height
// Handle 58 fps frames at half height
u8 *photoComposeRaw(int part, int mode, bool fbSide, const u16 *left, const u16 *right, int w, int h,
                    const Affine *xf, int outX0, int outW, int *picW, int *picH, const char **suffix);

// 3D/Dual in a few rows, reserve L/R until we are done
typedef struct PicRows PicRows;
PicRows *picRowsBegin(int mode, const u16 *left, const u16 *right, int w, int h, const Affine *xf, int outX0, int outW, int *picW, int *picH, const char **suffix);
void picRowsDraw(const PicRows *r, int y0, int y1, u8 *out);
void picRowsEnd(PicRows *r);

#endif