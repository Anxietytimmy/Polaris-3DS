#ifndef POLARIS_GIFSAVE_H
#define POLARIS_GIFSAVE_H

#include <3ds.h>
#include "settings.h"

// Video is too much of a meme, have GIF instead. 
bool gifStart(const Settings *s);
// Gifs encoded as they're recorded
bool gifLiveStart(const Settings *s);
bool gifLiveFinished(void);
void gifCamTrouble(void);
int gifLiveDuty(void);
bool gifBusy(void);
bool gifLastFailed(void);
void gifCancel(void);

void gifStatusText(char *out, size_t n);
void gifTimingText(char *out, size_t n);
// GIF thread time
u32 gifTakeBusyTicks(void);
// Wait time
u32 gifTakeWaitTicks(void);
int gifProgressKey(void);
int gifLastNumber(void);

#endif
