#ifndef POLARIS_CAMREGS_H
#define POLARIS_CAMREGS_H

// Alright so long story short, you can set manual exposure settings on the 3DS camera.
// cam:c is required since its the only one that will actually let us write registers.
// ISO isn't really directly exposed, only a "Gain setting", officially it can be set to 4x on O3DS and 6X on N3DS
// However you can force it to almost 63x
// Exposure I only tried down to about 0.5ms, which was basically rejected and just snapped to 1ms
// It ends up peaking at 1000ms, while in theory you can hit 1300ms it can just fail, and in which case the camera snaps back to 30ms.
// The really cursed thing here, 60fps
// As it turns the fuck out, you can go about this by halving the lines read per frame
// Either you get 320x224 or 640x240. By some miracle every camera supports this and even two at once
// Now you can go higher to around 80fps, however this causes a ton of random issues as you'll eventually end up completely corrupting the camera buffer.
// For some godforsaken reason though, straight 60 doesn't work on N3DS, like at all.
// So instead, 58fps is the closest we can getm which is fine

#include <3ds.h>
#include "settings.h"


void camRegsInit(void);     
void camRegsExit(void);
bool camRegsReady(void);     

// Meter whatever values were picked
bool camRegsMeter(u32 sel, u32 first);
// us0 or iso0 keeps automatic, slowClock for fixed rates below 30, maxLines0 unlocks limit
void camRegsSet(u32 us, u32 iso, bool slowClock, u32 maxLines);
// Colours of one camera on top of that, r g b
// Match cameras by exposure
void camRegsTrimMetered(void);
void camRegsTrim(u32 sel, const float *mul);
// More or less light overall, false if there's nothing left to change
bool camRegsLight(float mul, u32 maxLines);
// Rewrite registers if something changed
enum { CAM_FINE, CAM_REWRITTEN, CAM_LOST };
int  camRegsCheck(void);
bool camRegsWrong(void);    
// track whenever cameras reconfigured instead of being locked to manual control
u32 camRegsResets(void);    
// cached writes
bool camRegsBusy(void);
void camRegsService(int port);
// Offset outer2 data by given lines of 64us
bool camRegsNudge(int lines);
bool camRegsNudging(void);
void camRegsRelease(void);  // back to what was metered

// Stop captures on fast mode
bool camRegsMode(u32 sel, const FastOpt *f, int frame);
// Reset camera registers, if a camera is stuck then call this twice
void camRegsModeBack(void);

#endif
