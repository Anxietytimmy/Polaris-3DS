// What do you mean sepia filter
#ifndef POLARIS_POSTFX_H
#define POLARIS_POSTFX_H

#include <3ds.h>
#include "settings.h"

bool postActive(const PostOpts *p);

// Post process filter data
bool postProcess(u8 *rgb, int w, int h, const PostOpts *p, volatile int *pct);

#endif