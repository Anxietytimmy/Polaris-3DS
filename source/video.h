// Videos: JPG frames in an AVI, written while recording
#ifndef POLARIS_VIDEO_H
#define POLARIS_VIDEO_H

#include <3ds.h>
#include "settings.h"

// Size and speed this console manages with these settings, like "320x240" or "320x192 x2"
void videoSizeText(const Settings *s, char *out, size_t n);

// Camera size to record from, if it isn't the one in the settings
const SizeOpt *videoSource(const Settings *s);
// The pump has to run already. msg says why if it doesn't work
bool videoStart(const Settings *s, char *msg, size_t n);
// Every frame the cameras bring, in order
void videoAdd(const u16 *left, const u16 *right, u64 tick);
void videoStop(const char *why);     // NULL = nothing special. The rest gets written in the background
// Call now and then. True once when everything is written
bool videoDone(void);
// Waits for all of it
void videoFinish(void);

bool videoOn(void);                  // recording
bool videoBusy(void);                // or still writing
bool videoBehind(void);              // frames are piling up
const char *videoStopReason(void);   // set if it can't go on, like a full card
bool videoLastFailed(void);
void videoStatusText(char *out, size_t n);

#endif
