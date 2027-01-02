// What do you mean I can clean up code what the FUCK
// Anyways, this holds various size definitions and tables that make main a tad more readable.
#ifndef POLARIS_SETTINGS_H
#define POLARIS_SETTINGS_H

#include "simd.h"
#include <3ds.h>
#include <malloc.h>
#include <string.h>

// Camera configs
#define MAX_CAM_W 640
#define MAX_CAM_H 480
#define TOP_H 240

// Camera texture resolution
#define TEX_W 1024
#define TEX_H 512

#define PI_F 3.14159265f

// Options
// What camera is active. Either Outer L/R or innter cam
typedef struct{ const char *name; u32 select; u32 port; } CamOpt;
static const CamOpt CAMS[] = 
{
    { "Outer 1", SELECT_OUT1, PORT_CAM1 },
    { "Outer 2", SELECT_OUT2, PORT_CAM2 },
    { "Inner", SELECT_IN1, PORT_CAM1 },
};

#define NUM_CAMS (int)(sizeof(CAMS) / sizeof(CAMS[0]))

// Resolutions
typedef struct { const char *name; CAMU_Size size; u16 w, h; } SizeOpt;
static const SizeOpt SIZES[] = 
{
    { "VGA   640x480", SIZE_VGA, 640, 480 },
    { "4xDS  512x384", SIZE_DS_LCDx4, 512, 384 },
    { "3DS   400x240", SIZE_CTR_TOP_LCD, 400, 240 },
    { "CIF   352x288", SIZE_CIF, 352,288 },
    { "QVGA  320x240", SIZE_QVGA, 320, 240 },
    { "NDS   256x192", SIZE_DS_LCD, 256, 192 },
    { "QCIF  176x144", SIZE_QCIF, 176, 144 },
    { "QQVGA 160x120", SIZE_QQVGA, 160, 120 },
};
#define NUM_SIZES (int)(sizeof(SIZES) / sizeof(SIZES[0]))

// Framerates
typedef struct { const char *name; CAMU_FrameRate fr; } RateOpt;
static const RateOpt RATES[] = 
{
    { "30FPS", FRAME_RATE_30 },
    { "30-10FPS", FRAME_RATE_30_TO_10 },
    { "30-5FPS", FRAME_RATE_30_TO_5 },
    { "20FPS", FRAME_RATE_20 },
    { "15FPS", FRAME_RATE_15 },
    { "10FPS", FRAME_RATE_10 },
    { "5FPS", FRAME_RATE_5 },
    { "58FPS", FRAME_RATE_30 },
    { "58FPS", FRAME_RATE_30 },
};
#define NUM_RATES (int)(sizeof(RATES) / sizeof(RATES[0]))
#define RATE_FAST 7
// below 20fps the camera's clockrate is lower
#define SLOW_CLOCK(rate) ((rate) >= 3 && (rate) < RATE_FAST)   

// 58fps is possible by reading only half the camera data, either every other pair or only middle rows.
// Two cameras get a longer frame so their time limits are the same as 30
typedef struct { SizeOpt size; u16 top, bottom, rows, frame[2]; } FastOpt;
static const FastOpt FASTS[NUM_RATES - RATE_FAST] = {
    { { "Whole 320x232", SIZE_VGA, 640, 232 }, 0, 487, 3 << 2 | 1 << 5, { 264, 280 } },
    { { "Half 640x240", SIZE_VGA, 640, 240 }, 120, 367, 1 << 2 | 1 << 5, { 268, 284 } },
};

static inline bool isFast(int w, int h) { return w == 640 && h <= 240; }
static inline bool isSquashed(int w, int h) { return w == 640 && h == 232; }

// For switching into 58fps, pick whichever resolution was the closest 
static inline int fastRateFor(int size)
{
    int best = 0, bestD = 0;
    for (int i = 0; i < NUM_RATES - RATE_FAST; i++) {
        const SizeOpt *z = &FASTS[i].size;
        int dx = (isSquashed(z->w, z->h) ? z->w / 2 : z->w) - SIZES[size].w, dy = z->h - SIZES[size].h, d = dx * dx + dy * dy;
        if (!i || d < bestD) { best = i; bestD = d; }
    }
    return RATE_FAST + best;
}

// Manual shutter/ISO. 100 is about the lowest gain equivalent, and above 1000ms the camera restarts
typedef struct { const char *name; u32 us; } SpeedOpt;
static const SpeedOpt SPEEDS[] = {
    { "Hold", 0 }, { "1/8000", 125 }, { "1/4000", 250 }, { "1/2000", 500 }, { "1/1000", 1000 }, { "1/500", 2000 }, { "1/250", 4000 }, { "1/125", 8000 },
    { "1/100", 10000 }, { "1/60", 16667 }, { "1/50", 20000 }, { "1/30", 33333 }, { "1/15", 66667 }, { "1/8", 125000 },
    { "1/4", 250000 }, { "1/2", 500000 }, { "1s", 1000000 },
};
#define SPEED_FAST 9         // 1/60, the longest one that fits 58fps
#define NUM_SPEEDS (int)(sizeof(SPEEDS) / sizeof(SPEEDS[0]))
static const u16 ISOS[] = { 0, 100, 150, 200, 300, 400, 600, 800, 1200, 1600 };   // 0 = Hold
#define NUM_ISOS (int)(sizeof(ISOS) / sizeof(ISOS[0]))

// WB values
typedef struct { const char *name; CAMU_WhiteBalance wb; } WbOpt;
static const WbOpt WBS[] = {
    { "Auto",  WHITE_BALANCE_AUTO },
    { "3200K", WHITE_BALANCE_3200K },
    { "4150K", WHITE_BALANCE_4150K },
    { "5200K", WHITE_BALANCE_5200K },
    { "6000K", WHITE_BALANCE_6000K },
    { "7000K", WHITE_BALANCE_7000K },
};
#define NUM_WBS (int)(sizeof(WBS) / sizeof(WBS[0]))

// View modes, for extended vs single camera
enum { MODE_SINGLE, MODE_DUAL, MODE_ALIGN, MODE_3D, MODE_FB, MODE_HFR, NUM_MODES };
static const char *const MODE_NAMES[NUM_MODES] = { "Single Camera", "Dual", "Alignment Test", "3D", "Front + Back", "HFR (Experimental)" };

// Distance from subject
typedef struct { const char *name; float mm; } DistOpt;
static const DistOpt DISTS[] = {
    { "0.3 m", 300.0f }, { "0.5 m", 500.0f }, { "1 m", 1000.0f },
    { "2 m", 2000.0f },  { "5 m", 5000.0f },  { "10 m", 10000.0f },
};

#define NUM_DISTS (int)(sizeof(DISTS) / sizeof(DISTS[0]))

typedef struct { const char *name; int frames; bool boost; } StackOpt;
static const StackOpt STACKS[] = {
    { "Off", 0, false },
    { "4 frames", 4, true }, { "8 frames", 8, true }, { "16 frames", 16, true },
    { "16 denoise", 16, false }, { "32 frames", 32, true}, { "32 denoise", 32, false},
    { "64 denoise", 64, false }, {"64 frames", 64, true}
};

#define NUM_STACKS (int)(sizeof(STACKS) / sizeof(STACKS[0]))

static const char *const CAL_NAMES[3] = { "Off", "On", "Inverted" };

enum { SAVE_SD, SAVE_RAM, };

// Handling of recorded frames once saved
enum { CLEAR_ASK, CLEAR_ALWAYS, CLEAR_NEVER, NUM_CLEARS };
static const char *const CLEAR_NAMES[NUM_CLEARS] = { "Ask", "Always", "Never" };

// Handle HFR/58fps gifs, since their step rate isn't entirely standard
enum { GIF60_FULL, GIF60_50, GIF60_SLOW, NUM_GIF60 };
static const char *const GIF60_NAMES[NUM_GIF60] = { "Full speed", "50FPS", "Slow 0.5x" };

// Post process
typedef struct { const char *name; bool mono; u8 mul[3], add[3]; } ColorOpt;
static const ColorOpt COLORS[] = {
    { "None", false, { 255, 255, 255 }, { 0, 0, 0 } },
    { "B/W", true, { 255, 255, 255 }, { 0, 0, 0 } },
    { "Sepia", true, { 235, 220, 190 }, { 20, 10, 0 } },
    { "Warm", false, { 255, 232, 200 }, { 0, 0, 0 } },
    { "Cool", false, { 205, 225, 255 }, { 0, 0, 0 } },
    { "Cyanotype", true, { 190, 195, 185 }, { 10, 30, 70 } },
    { "Game Boy", true, { 140, 132, 0}, { 15, 56, 15 } },
};
#define NUM_COLORS (int)(sizeof(COLORS) / sizeof(COLORS[0]))

static const char *const LEVEL_NAMES[4] = { "None", "Low", "Medium", "High" };

enum { DITHER_NONE, DITHER_FS1, DITHER_FS2, DITHER_BAYER1, DITHER_BAYER2, NUM_DITHERS };
static const char *const DITHER_NAMES[NUM_DITHERS] = { "None", "1-bit", "2-bit", "Bayer 1-bit", "Bayer 2-bit" };

typedef struct {
    u8 color, denoise, sharpen, dither;
    s8 contrast, sat;
} PostOpts;


// JPG quality slider
#define JPG_Q_MIN 50
#define JPG_Q_MAX 100
#define JPG_Q_DEFAULT 92

// Settings
typedef struct {
    int  mode, cam, size, rate, wb;
    int  exposure; 
    int  dist, fineX, calMode;
    bool wide, autoExp, noise, swapLR, png;
    int  stack;
    bool shutter, alignOnShot;
    bool liveAlign;
    u8 saveRam;
    PostOpts post;
    bool raw;
    bool fbSide;
    bool gifHalf;
    u8 gifClear;
    u8 gif60;        // GIF60_, speed of the GIFs past 50fps
    bool irLed;
    bool hfrAlign;   // line HFR camera 2 frames up with camera 1 when saving
    bool liveGif;    // Write GIF while its being recorded
    bool recPack;    // Compress frames in memory
    bool remember;   // Settings saved to file
    u8 jpgQuality;   // JPG_Q_MIN to JPG_Q_MAX
    bool monitor;    // Performance numbers in place of the battery
    bool night;      // Official night mode, sets gain to 4x
    u8 speed, iso;   // Speed/iso
    bool fastLight;  // Follow the light at 58fps
    bool video;      // AVI or GIF
} Settings;

// Menu items
enum { M_MODE, M_CAM, M_SIZE, M_WIDE, M_AE, M_EXP, M_WB, M_RATE, M_NOISE, M_DIST, M_FINEX, 
    M_CAL, M_SWAP, M_FMT, M_SHUTTER, M_SHOTALIGN, M_STACK, M_LIVEALIGN, M_SAVERAM, M_CLEARRAM,
    M_PCOLOR, M_PDENOISE, M_PSHARP, M_PCONTRAST, M_PSAT, M_PDITHER, M_RAW, M_FBVIEW, M_GIFSIZE, M_GIFCLEAR,
    M_IRLED, M_HFRALIGN, M_LIVEGIF, M_REMEMBER, M_RECPACK, M_JPGQ, M_MONITOR, M_NIGHT, M_SPEED, M_ISO, M_GIF60, M_FASTLIGHT, M_RECORD, M_ALIGNTEST, M_COUNT };
static const char  *const MENU_LABELS[M_COUNT] = {
    "Mode", "Camera", "Resolution", "Top screen", "Auto exposure",
    "Exposure", "White balance", "Frame rate", "Noise filter",
    "Distance", "Fine X", "Calibration", "Left Camera", "Photo Format",
    "Shutter Sound", "Align on shot", "Low Light","Live align", "Save to", "Clear RAM",
    "Color", "Denoise", "Sharpen", "Contrast", "Saturation", "Dither", "Save RAW (DNG)", "Front + Back view", "GIF size",
    "Clear after save", "IR LED", "HFR align", "Live GIF", "Remember settings", "Compress frames", "JPG quality", "Status monitor", "Night mode", "Shutter speed", "ISO", "60FPS GIFs", "Auto brightness", "Record as", "Alignment test"
};

// Small helper functions
static inline int wrap(int v, int n) { return ((v % n) + n) % n; }
static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
// Ms since SystemTick value
static inline u32 msSince(u64 t) { return (u32)((svcGetSystemTick() - t) / CPU_TICKS_PER_MSEC); }
// Avalible heap, unused + free
static inline size_t heapFreeBytes(void)
{
    extern u32 __ctru_heap_size;
    struct mallinfo mi = mallinfo();
    size_t untouched = (size_t)__ctru_heap_size > (size_t)mi.arena ? (size_t)__ctru_heap_size - (size_t)mi.arena : 0;
    return untouched + (size_t)mi.fordblks;
}
// 1/2 size 8b img, 2x2 average (used for luma in align)
static inline void halveRow(const u8 *r0, const u8 *r1, int hw, u8 *d)
{
    int x = 0;
    // 2 averages per pair of words
    for (; x + 2 <= hw; x += 2) {
        u32 a, b;
        __builtin_memcpy(&a, r0 + 2 * x, 4);
        __builtin_memcpy(&b, r1 + 2 * x, 4);
        u32 s = addHi16(addLo16(addHi16(addLo16(0x00020002u, a), a), b), b) >> 2;
        d[x] = (u8)s;
        d[x + 1] = (u8)(s >> 16);
    }
    for (; x < hw; x++)
        d[x] = (u8)((r0[2 * x] + r0[2 * x + 1] + r1[2 * x] + r1[2 * x + 1] + 2) >> 2);
}
static inline void halve8(const u8 *src, int sw, int sh, u8 *dst)
{
    int hw = sw / 2, hh = sh / 2;
    for (int y = 0; y < hh; y++) halveRow(src + 2 * y * sw, src + (2 * y + 1) * sw, hw, dst + y * hw);
}
static inline bool isDual(const Settings *s) { return s->mode != MODE_SINGLE; }
static inline bool isStereo(const Settings *s) { return s->mode == MODE_DUAL || s->mode == MODE_ALIGN || s->mode == MODE_3D;}
// Modes that can record videos, the others stay with GIFs
static inline bool videoMode(const Settings *s) { return s->video && (s->mode == MODE_SINGLE || s->mode == MODE_DUAL || s->mode == MODE_3D); }
// File names with _3D hold a stereo pair
static inline bool isStereoName(const char *n) { return strstr(n, "_3D") || strstr(n, "_3d"); }

// Thread priority, 0x3F max, 
static inline s32 prioBelow(int d)
{
    s32 p = 0x30;
    svcGetThreadPriority(&p, CUR_THREAD_HANDLE);
    return p + d > 0x3F ? 0x3F : p + d;
}
static inline void threadEnd(Thread *t)
{
    if (*t) { threadJoin(*t, U64_MAX); threadFree(*t); *t = NULL; }
}
static inline Thread threadOn(ThreadFunc fn, void *arg, size_t stack, s32 prio, int core, bool detached)
{
    Thread t = threadCreate(fn, arg, stack, prio, core, detached);
    return t ? t : threadCreate(fn, arg, stack, prio, -2, detached);
}

// A11 fuckery, as it turns out, A11 doesn't have a divide instruction
// I thought I was tripping but no, A11 on 3DS is ArmV6 and a HW divide wasn't introduced until ArmV7
// So instead, we have these lil guys
// recip31(d) divides, d is then taken by mulDiv(x, m) giving x / d.
// Technically this breaks above 58x58 pixels but we only ever do 5x5 so its fine
static inline u32 recip31(u32 d) { return 0x7FFFFFFFu / d + 1u;}
static inline u32 mulDiv(u32 x, u32 m) { return (u32)(((u64)x * m) >> 31); }

// usada8: acc + |a - b| of all 4 bytes in one instruction
static inline u32 usad8(u32 a, u32 b, u32 acc)
{
#if defined(__arm__) && !defined(__thumb__)
    __asm__("usada8 %0, %1, %2, %0" : "+r"(acc) : "r"(a), "r"(b));
#else
    for (int k = 0; k < 32; k += 8) {
        int d = (int)((a >> k) & 255) - (int)((b >> k) & 255);
        acc += (u32)(d < 0 ? -d : d);
    }
#endif
    return acc;
}
static inline u32 load32(const void *p) { u32 v; __builtin_memcpy(&v, p, 4); return v; }
// uqsub8: a - b per byte, stopping at 0
static inline u32 uqsub8(u32 a, u32 b)
{
#if defined(__arm__) && !defined(__thumb__)
    u32 r;
    __asm__("uqsub8 %0, %1, %2" : "=r"(r) : "r"(a), "r"(b));
    return r;
#else
    u32 r = 0;
    for (int k = 0; k < 32; k += 8) {
        int d = (int)((a >> k) & 255) - (int)((b >> k) & 255);
        r |= (u32)(d > 0 ? d : 0) << k;
    }
    return r;
#endif
}

// Sum of |a - b| over n bytes
static inline u32 sadRow(const u8 *a, const u8 *b, int n)
{
    // Two totals so each usada8 doesn't stall on the one before
    u32 c0 = 0, c1 = 0;
    int x = 0;
    for (; x + 8 <= n; x += 8) {
        c0 = usad8(load32(a + x), load32(b + x), c0);
        c1 = usad8(load32(a + x + 4), load32(b + x + 4), c1);
    }
    if (x + 4 <= n) { c0 = usad8(load32(a + x), load32(b + x), c0); x += 4; }
    for (; x < n; x++) { int d = (int)a[x] - (int)b[x]; c0 += (u32)(d < 0 ? -d : d); }
    return c0 + c1;
}

typedef struct { float a, b, c, d, tx, ty; } Affine;
static const Affine IDENTITY = { 1, 0, 0, 1, 0, 0 };

#endif
