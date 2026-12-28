#ifndef POLARIS_RENDER_H
#define POLARIS_RENDER_H

#include <3ds.h>
#include "settings.h"

void renderInit(bool wide, bool allowWide, bool allow3D);
void renderExit(void);

bool renderIsWide(void);
bool renderStereoOn(void);
void renderSetStereo(bool on, bool wide);

void renderBeginFrame(void);
void renderBeginFrameNow(void);
// same as begin frame, just without vblank
void renderBeginFrameReady(void);
void renderEndFrame(void);
void renderBeginUi(void);

void renderUploadFrame(const u16 *cam, int eye);
// Picks where the camera textures live
void renderCamTextures(const Settings *s);
void renderSetHfrCam(int cam);
// tmp and half can be NULL if renderShrinkInVram
bool renderShrinkInVram(void);
void renderDownscale(const u16 *cam, int w, int h, int factor, u16 *tmp, u16 *half, u16 *out);
void renderFrame(const Settings *s);
// Battery charge
void renderSetBattery(int pct);
// Status monitor
void renderSetMonitor(const char *text);
// False on the slab
bool renderCanWide(void);
void renderSetStatus(const char *line1, const char *line2);

// Upload images plus a 3D component if needed
void renderUploadPicture(const u16 *pic, int w, int h, int eye);
void renderUploadPictureLinear(const u16 *pic, int stride, int h, int eye);
// Gives back linear, a whole ass megabyte
void renderGalleryDone(void);   
void renderGallery(int w, int h);

#endif 
