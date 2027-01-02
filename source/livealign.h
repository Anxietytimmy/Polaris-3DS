#ifndef POLARIS_LIVEALIGN_H
#define POLARIS_LIVEALIGN_H

#include <3ds.h>
#include "settings.h"

// Realign at this value in ms
#define LIVE_ALIGN_MS 33
#define LIVE_ALIGN_MS_N3DS 33
// Used on O3DS for alignment when recoding videos
#define LIVE_ALIGN_MS_VIDEO 250   

bool liveAlignAvailable(void);

bool liveAlignUpdate(Settings *s, const u16 *left, const u16 *right, bool active, char *msg, size_t msgSize);

void liveAlignFrame(int eye);

void liveAlignCancel(void);

void liveAlignExit(void); 

// Write debug logs when active
#define LIVE_DEBUG_LOG 0
#if LIVE_DEBUG_LOG
void liveAlignLog(const char *fmt, int a, int b);
#else
#define liveAlignLog(fmt, a, b) ((void)(fmt), (void)(a), (void)(b))
#endif
extern int liveDbgFrames;  
#endif
