#ifndef POLARIS_HFR_H
#define POLARIS_HFR_H

#include <3ds.h>
#include <stddef.h>

// Stream restart
void hfrReset(u64 now);
// Frame on P0/P1, true when the status line should be updated
bool hfrFrame(int port, u64 tick);
// offset by 16ms~
bool hfrPhaseStep(bool idle);
// Display counts for the Info page
void hfrShown(u64 now);
void hfrDropped(void);
void hfrBufferError(void);
void hfrStatusText(char *out, size_t n);
void hfrInfoText(char *out, size_t n);

#endif
