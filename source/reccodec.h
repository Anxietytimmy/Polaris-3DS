// Packs RGB565 for memory
#ifndef POLARIS_RECCODEC_H
#define POLARIS_RECCODEC_H

#include <3ds.h>

// Scratch needed by rcEncode for a w x h frame (the worst case, a little over raw)
size_t rcBound(int w, int h);
// Packs src into tmp, returns the packed size (tmp holds it from the start)
size_t rcEncode(const u16 *src, int w, int h, u8 *tmp);
// Unpacks a frame made by rcEncode with the same w, h
void rcDecode(const u8 *in, int w, int h, u16 *dst);s
// Same, for a frame stored in two pieces: in holds the header and strips before split, tail the strips from split on
void rcDecodeSplit(const u8 *in, const u8 *tail, int split, int w, int h, u16 *dst);
// Strips in a w x h frame, and where strip k starts in a packed frame (k = strips gives the end)
int rcStrips(int h);
size_t rcStripStart(const u8 *in, int h, int k);

#endif
