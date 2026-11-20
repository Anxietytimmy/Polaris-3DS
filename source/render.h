#ifndef POLARIS_RENDER_H
#define POLARIS_RENDER_H

#include <3ds.h>

// Upload images plus a 3D component if needed
void renderUploadPicture(const u16 *pic, int w, int h, int eye);

#endif 
