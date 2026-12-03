// 3DS cameras dont really support RAW, but this is as close as we can really get
// Its basically the frame that the camera writes as 16bit linear RGB
#ifndef POLARIS_RAWDNG_H
#define POLARIS_RAWDNG_H

#include <3ds.h>

#define DNG_HEADER_MAX 9216

// Header before pixel data
u32 dngHeader(u8 *out, int w, int h, int bits, float baselineEv);

u32 dngRowBytes(int w, int bits);

void dngPack12(const u16 *rgb12, int w, int y0, int y1, u8 *out);



#endif
