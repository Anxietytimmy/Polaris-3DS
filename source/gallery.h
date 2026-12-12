#ifndef POLARIS_GALLERY_H
#define POLARIS_GALLERY_H

#include <3ds.h>

void galleryOpen(void);
void galleryStep(int dir);
void galleryInfoText(char *out, size_t n);
bool galleryPictureSize(int *w, int *h);
bool galleryIsStereo(void);
bool galleryOnRecording(void);
void galleryRescan(int gifNum);
void galleryFree(void);
bool galleryTick(void);
void galleryClose(void);

#endif