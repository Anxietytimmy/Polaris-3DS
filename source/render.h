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
void renderEndFrame(void);
void renderBeginUi(void);

void renderUploadFrame(const u16 *cam, int eye);
void renderSetHfrCam(int cam);
void renderDownscale(const u16 *cam, int w, int h, int factor, u16 *tmp, u16 *half, u16 *out);
void renderFrame(const Settings *s);
// Battery charge
void renderSetBattery(int pct);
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
