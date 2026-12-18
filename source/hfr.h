#ifndef POLARIS_HFR_H
#define POLARIS_HFR_H

#include <3ds.h>
#include <stddef.h>

// Stream restart
void hfrReset(u64 now);
// Frame on P0/P1                  
void hfrFrame(int port, u64 tick);       
bool hfrWantRetime(void);
// Switch cam2 back on                
u64  hfrRetimeTarget(u64 now);          
void hfrRetimed(u64 now, Result off, Result on);   
void hfrStatusText(char *out, size_t n);
void hfrInfoText(char *out, size_t n);   

#endif
