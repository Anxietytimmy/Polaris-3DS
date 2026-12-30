#ifndef POLARIS_THUMBS_H
#define POLARIS_THUMBS_H

#include <3ds.h>
#include <citro2d.h>

#define THUMB_W 64
#define THUMB_H 48
#define THUMB_COLS 4
#define THUMB_ROWS 3
#define THUMB_PAGE (THUMB_COLS * THUMB_ROWS)

// Load/unload thumbnails and start gen thread
void thumbsInit(void);
void thumbsExit(void);

// Makes thumbnail data 
void thumbsAddRGB(const char *name, const u8 *rgb, int w, int h);

// Page show on bottom screen, if thumbnails are missing then they get queued to be generated
bool thumbsPage(const char *const *keys, int n);

// Thumbnails left to make
bool thumbsBusy(void);

// Per cell status
// Where 0 = loading, 1 = ready, 2 = failed
int thumbsCellState(int cell);
bool thumbsCellImage(int cell, C2D_Image *img);

// Discard thumbnails if list changes
void thumbsDropRam(void);

// Cancel queue and wait before freeing memory
void thumbsIdle(void);

#endif
