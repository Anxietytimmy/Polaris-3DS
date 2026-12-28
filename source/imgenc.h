// JPG and PNG enc, slightly more demented
#ifndef POLARIS_IMGENC_H
#define POLARIS_IMGENC_H

#include <3ds.h>

typedef void (*ImgWriteFn)(void *ctx, void *data, int size);
// RGB8 -> JPG, spread over cores 
int jpgEncode(ImgWriteFn fn, void *ctx, int w, int h, const u8 *rgb, int quality);
// RGB8 into a PNG with left prediction
u8 *pngEncode(const u8 *rgb, int w, int h, int level, int *len);

#endif
