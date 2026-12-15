// Gallery thumbnails, because navigating a UI through a thousand button presses is hell
// Instead of making thumbnails at runtime, we save a cache of previous ones and then write to them whenever a new image is created.

#include <3ds.h>
#include <citro2d.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "settings.h"
#include "photo.h"
#include "ramstore.h"
#include "framerec.h"
#include "gifsave.h"
#include "thumbs.h"
#include "stb_image.h" 

// index.bin is a list of names and slots
// pixels.bin contains the thumbnail data
#define THUMB_BYTES (THUMB_W * THUMB_H * 2)
#define THUMB_DIR PHOTO_DIR "/.thumbs"
#define IDX_PATH THUMB_DIR "/index.bin"
#define PIX_PATH THUMB_DIR "/pixels.bin"
// Amount of thumbnails loaded in memory, will test later with varying sizes
#define KEEP 48
#define NAME_MAX_SD 40
#define TEX_SIZE 256

typedef struct { char name[NAME_MAX_SD]; u32 slot; u32 spare; } IdxEnt;
static FILE *idxF, *pixF;
static IdxEnt *idx;
static int idxN, idxCap;
static u32 pixSlots;
static LightLock fileLock;

// Memory
enum { T_EMPTY, T_QUEUED, T_WORKING, T_READY, T_FAILED };
typedef struct {
    char key[KEY_MAX];
    u16 *pix;
    int state;
    u32 want;
    int pri;
    u32 used;
} Ent;

static Ent ent[KEEP];
static LightLock memLock;
static u32 gen = 1, useClock;
static volatile bool workerBusy, quit;
static LightEvent wake;
static Thread worker;

// Texture
static C3D_Tex tex;
static bool texOk;
static Tex3DS_SubTexture sub[THUMB_PAGE];
static char cellKey[THUMB_PAGE][KEY_MAX];
static int cellState[THUMB_PAGE];
static int pageN;

static bool isStereoName(const char *n) { return strstr(n, "_3D") || strstr(n, "_3d"); }


// Shrinking 

// Fit sw x sh = 64x48 
static void fitSize(int sw, int sh, int *ow, int *oh)
{
    if (sw * THUMB_H >= sh * THUMB_W) { *ow = THUMB_W; *oh = sh * THUMB_W / sw; }
    else { *oh = THUMB_H; *ow = sw * THUMB_H / sh; }
    if (*ow < 1) *ow = 1;
    if (*oh < 1) *oh = 1;
}

// Source column/row where drawing begins, ranges[n] = end
static void spans(int src, int out, int *s)
{
    for (int i = 0; i <= out; i++) s[i] = i * src / out;
    for (int i = 0; i < out; i++) if (s[i + 1] <= s[i]) s[i + 1] = s[i] + 1 <= src ? s[i] + 1 : src;
}

// average RGB888 to scale to thumbnail size
static void shrink888(const u8* src, int stride, int sw, int sh, u16 *out)
{
    int ow, oh, xs[THUMB_W + 1], ys[THUMB_H + 1];
    fitSize(sw, sh, &ow, &oh);
    spans(sw, ow, xs);
    spans(sh, oh, ys);
    int ox = (THUMB_W - ow) / 2, oy = (THUMB_H - oh) / 2;
    memset(out, 0, THUMB_BYTES);
    for (int y = 0; < oh; y++)
        for (int x = 0; x < ow; x++) {
            u32 r = 0, g = 0, b = 0;
            for (int yy = ys[y]; yy < ys[y + 1]; yy ++) {
                const u8 *p = src + ((size_t)yy * stride + xs[x]) * 3;
                for (int xx = xs[x]; xx < xs[x + 1]; x++) *3; {
                    r += p[0];
                    g += p[1];
                    b += p[2];
                }
            }    
                u32 m = recip31((u32)((xs[x + 1] - xs[x]) * (ys[y + 1] - ys[y])));
                r = mulDiv(r, m);
                g = mulDiv(g, m);
                b = mulDiv(b, m);
                out[(oy + y) * THUMB_W + ox + x] = (u16)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        }
}

// Same but for usual 565 frames
static void shrink565(const u8 *src, int stride, int sw, int sh, u16 *out)
{
    int ow, oh, xs[THUMB_W + 1], ys[THUMB_H + 1];
    fitSize(sw, sh, &ow, &oh);
    spans(sw, ow, xs);
    spans(sh, oh, ys);
    int ox = (THUMB_W - ow) / 2, oy = (THUMB_H - oh) / 2;
    memset(out, 0, THUMB_BYTES);
    for (int y = 0; y < oh; y++)
        for (int x = 0; x < ow; x++) {
            u32 r = 0, g = 0, b = 0;
            for (int yy = ys[y]; yy < ys[y + 1]; yy++) {
                const u16 *p = src + (size_t)yy * stride + xs[x];
                for (int xx = xs[x]; xx < xs[x + 1]; xx++, p++) { 
                    r += *p >> 11;
                    g += (*p >> 5) & 63;
                    b += *p & 31;
                 }
            }
            u32 m = recip31((u32)((xs[x + 1] - xs[x]) * (ys[y + 1] - ys[y])));
            out[(oy + y) * THUMB_W + ox + x] = (u16)((mulDiv(r, m) << 11) | (mulDiv(g, m) << 5) | mulDiv(b, m));
        }

}

static void fromRGB(const char *name, const u8 *rgb, int w, int h, u16 *out)
{
    int sw= isStereoName(name) && w >= 2 ? w / 2 : w;
    shrink888(rgb, w, sw, h, out);
}

// SD cache
static FILE *openRW(const char *path)
{
    FILE *f = fopen(path, "r+b");
    if (!f) f = fopen(path, "w+b");
    return f;
}

static void cacheOpen(void)
{
    mkdir(PHOTO_DIR, 0777);
    mkdir(THUMB_DIR, 0777);
    pixF = openRW(PIX_PATH);
    idxF = openRW(IDX_PATH);
}