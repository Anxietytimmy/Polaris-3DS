#ifndef POLARIS_STACK_H
#define POLARIS_STACK_H

#include <3ds.h>

bool stackBegin(int w, int h, int frames);
bool stackAdd(const u16 *frame);
int stackCount(void);
int stackSkipped(void);
u8 *stackFinish(int *w, int *h, bool boost, float *gainOut, u16 **rawOut);
void stackAbort(void);

#endif