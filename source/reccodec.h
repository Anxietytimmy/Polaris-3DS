// Packs RGB565 for memory
#ifndef POLARIS_RECCODEC_H
#define POLARIS_RECCODEC_H

#include <3ds.h>

// Scratch needed by rcEncode 
size_t rcBound(int w, int h);
// Packs src into tmp, returns packed size. 
size_t rcEncode(const u16 *src, int w, int h, u8 *tmp);
// Strips k0 to k1 without gaps, with the header in front if k0 is 0
void rcCopyOut(const u8 *tmp, int w, int h, int k0, int k1, u8 *dst);
// Unpack frames
void rcDecode(const u8 *in, int w, int h, u16 *dst);
// Handle split frames
void rcDecodeSplit(const u8 *in, const u8 *tail, int split, int w, int h, u16 *dst);
// Strips in a w x h frame,
int rcStrips(int h);
size_t rcStripStart(const u8 *in, int h, int k);

#endif
