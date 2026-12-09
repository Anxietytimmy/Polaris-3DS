#ifndef POLARIS_LIVEALIGN_H
#define POLARIS_LIVEALIGN_H

#include <3ds.h>
#include "settings.h"

// Realign at this value in ms
#define LIVE_ALIGN_MS 33
#define LIVE_ALIGN_MS_N3DS 33

bool liveAlignAvailable(void);

bool liveAlignUpdate(Settings *s, const u16 *left, const u16 *right, bool active, char *msg, size_t msgSize);

void liveAlignFrame(void);

void liveAlignCancel(void);

void liveAlignExit(void); 

// Write debug logs when active
void liveAlignLog(const char *fmt, int a, int b);
extern int liveDbgFrames;  
#endif