#ifndef POLARIS_GALLERY_H
#define POLARIS_GALLERY_H

#include <3ds.h>

void galleryOpen(bool preferRam);
void gallerySetTab(int tab);         
int galleryTab(void);
int galleryCount(void);
int galleryIndex(void);
const char *galleryKey(int i);      
void gallerySelect(int i);
void galleryStatusLine(char *out, size_t n);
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