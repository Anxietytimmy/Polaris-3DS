#ifndef POLARIS_GALLERY_H
#define POLARIS_GALLERY_H

#include <3ds.h>

void galleryOpen(void);
void galleryStep(int dir);
void galleryRedrawInfo(void);
bool galleryPictureSize(int *w, int *h);
bool galleryIsStereo(void);
void galleryFree(void);

#endif