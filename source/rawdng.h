// 3DS cameras dont really support RAW, but this is as close as we can really get
// Its basically the frame that the camera writes as 16bit linear RGB
#ifndef POLARIS_RAWDNG_H
#define POLARIS_RAWDNG_H

#include <3ds.h>

#define DNG_HEADER_MAX 512

// Header before pixel data
u32 dngHeader(u8 *out, int w, int h);

// sRGB RGB888 -> L 16Bit RGB
void dngRows(const u8 *rgb, int w, int y0, int y1, u16 *out);

#endif
