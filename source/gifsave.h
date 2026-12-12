#ifndef POLARIS_GIFSAVE_H
#define POLARIS_GIFSAVE_H

#include <3ds.h>
#include "settings.h"

// Video is too much of a meme, have GIF instead. 
bool gifStart(const Settings *s);
bool gifBusy(void);
bool gifLastFailed(void);
void gifCancel(void);

void gifStatusText(char *out, size_t n);
int gifProgressKey(void);
int gifLastNumber(void);

#endif