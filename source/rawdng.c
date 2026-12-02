// Write DNG from the camera 
// Technially we don't get RAW from the camera data but close enough
#include <string.h>
#include <math.h>
#include "rawdng.h"

static u16 linLut[256];
static bool lutReady = false;

static void buildLut(void)
{
    for (int i = 0; i < 256; i++) {
        float c = i / 255.0f;
        float l = c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
        linLut[i] = (u16)(l * 65535.0f + 0.5f);
    }
    lutReady = true;
}

void dngRows(const u8 *rgb, int w, int y0, int y1, u16 *out)
{
    if (!lutReady) buildLut();
    const u8 *s = rgb + (size_t)y0 * w * 3;
    size_t n = (size_t)(y1 - y0) * w * 3;
    for (size_t i = 0; i < n; i++) out[i] = linLut[s[i]];
}

static void put16(u8 *p, u32 v) { p[0] = v; p[1] = v >> 8; }
static void put32(u8 *p, u32 v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

enum { T_BYTE = 1, T_ASCII = 2, T_SHORT = 3, T_LONG = 4, T_RATIONAL = 5, T_SRATIONAL = 10 };

typedef struct { u8 *buf; u32 ifd, n, extra; } Tiff;

// < 4 Bytes go into tag entries
static void tag(Tiff *t, u16 id, u16 type, u32 count, const void *data, u32 bytes)
{
    u8 *e = t->buf + t->ifd + 2 + t->n * 12;
    put16(e, id);
    put16(e + 2, type);
    put32(e + 4, count);
    memset(e + 8, 0, 4);
    if (bytes <= 4) memcpy(e + 8, data, bytes);
    else {
        put32(e + 8, t->extra);
        memcpy(t->buf + t->extra, data, bytes);
        t->extra += (bytes + 1) & ~1u; 
    }
    t->n++;
}

static void tagShort(Tiff *t, u16 id, u16 v) { u8 b[2]; put16(b, v); tag(t, id, T_SHORT, 1, b, 2); }
static void tagLong(Tiff *t, u16 id, u32 v)  { u8 b[4]; put32(b, v); tag(t, id, T_LONG, 1, b, 4); }
static void tagText(Tiff *t, u16 id, const char *s) { tag(t, id, T_ASCII, strlen(s) + 1, s, strlen(s) + 1); }

#define NUM_TAGS 21

// Header setting + data
u32 dngHeader(u8 *out, int w, int h)
{
    memset(out, 0, DNG_HEADER_MAX);
    out[0] = 'I'; out [1] = 'I';
    put16(out + 2, 42);
    put32(out + 4, 8);

    Tiff t = { out, 8, 0, 8 + 2 + NUM_TAGS * 12 + 4};
    u32 dataOff = DNG_HEADER_MAX;

    static const s32 CM[9] = { 32405, -15371, -4985, -9693, 18760, 416, 556, -2040, 10572 };
    u8 cm[72];
    for (int i = 0; i < 9; i++) { put32(cm + i * 8, (u32)CM[i]); put32(cm + i * 8 + 4, 10000); }
    u8 neutral[24];
    for (int i = 0; i < 3; i++) { put32(neutral + i * 8, 1); put32(neutral + i * 8 + 4, 1); }
    u8 bps[6];
    put16(bps, 16); put16(bps + 2, 16); put16(bps + 4, 16);
    static const u8 ver[4] = { 1, 4, 0, 0 }, back[4] = { 1, 1, 0, 0 };

    tagLong(&t, 254, 0);                           // NewSubFileType
    tagLong(&t, 256, (u32)w);
    tagLong(&t, 257, (u32)h);
    tag(&t, 258, T_SHORT, 3, bps, 6);              // BitsPerSample
    tagShort(&t, 259, 1);                          // uncompressed
    tagShort(&t, 262, 34892);                      // LinearRaw
    tagText(&t, 271, "Nintendo");
    tagText(&t, 272, "3DS");
    tagLong(&t, 273, dataOff);                     // StripOffsets
    tagShort(&t, 274, 1);                          // Orientation
    tagShort(&t, 277, 3);                          // SamplesPerPixel
    tagLong(&t, 278, (u32)h);                      // RowsPerStrip
    tagLong(&t, 279, (u32)w * h * 6);              // StripByteCounts
    tagShort(&t, 284, 1);                          // chunky
    tagText(&t, 305, "Polaris-3DS");
    tag(&t, 50706, T_BYTE, 4, ver, 4);             // DNGVersion 1.4
    tag(&t, 50707, T_BYTE, 4, back, 4);            // DNGBackwardVersion 1.1
    tagText(&t, 50708, "Nintendo 3DS Polaris");    // UniqueCameraModel
    tag(&t, 50721, T_SRATIONAL, 9, cm, 72);        // ColorMatrix1
    tag(&t, 50728, T_RATIONAL, 3, neutral, 24);    // AsShotNeutral
    tagShort(&t, 50778, 21);                       // CalibrationIlluminant1: D65

    put16(out + 8, (u16)t.n);
    put32(out + 8 + 2 + t.n * 12, 0);              // no next IFD
    return dataOff;


}