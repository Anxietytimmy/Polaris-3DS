// Take pictures

#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "settings.h"
#include "photo.h"

// Image encoder
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

// Struct for photo config
// Cam mode, resolution, filename
// Save and PNG or JPG
// Image data storage
// Transformation 
// Width
typedef struct {
    int mode, w, h, num;
    bool png;
    u16 *left, *right;
    Affine xf;
    int outW;
    int outX0;
    float feather;
    u8 *rgb;
} PhotoJob;

static PhotoJob job;
static Thread photoThread = NULL;
//  0 = idle, 1 = saving, 2 = saved, 3 = failed
static volatile int photoState = 0;
static int photoShown = -1;
static int nextPhotoNum = 1;

// Check if file already exists
static bool fileExists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

// Find a sutable name
static int findFreeNumber (int start)
{
    static const char *suffix[] = { ".jpg", ".png", "_L.jpg", "_L.png", "_3D.jpg", "_3D.png" };
    char path[64];
    for (int n = start; n < 10000; n++) 
    {
        bool used = false;
        for (int i = 0; i < 6 && !used; i++)
        {
            snprintf(path, sizeof path, PHOTO_DIR "/POL_%04d%s", n, suffix[i]);
            used = fileExists(path);
        }
        if (!used) return n;
    }
    return 9999;
}

// convert 565 data to RGB8
static inline void unpack565(u16 p, float *r, float *g, float *b)
{
    *r = (float)(((p >> 11) & 31) * 255 / 31);
    *g = (float)(((p >> 5) & 63) * 255 / 63);
    *b = (float)((p & 31) * 255 / 31);

}

// Get samples of the camera 
static bool sample565(const u16 *img, int w, int h, float u, float v, float out[3])
{
    if (u < 0.0f || v < 0.0f || u > (float)(w - 1) || v > (float)(h -1))
    return false;
    int x0 = (int)u , y0 = (int)v;
    int x1 = x0 + 1 < w ? x0 + 1 : x0;
    int y1 = y0 + 1 < h ? y0 + 1 : y0;
    float fx = u - x0, fy = v - y0;
    float wt[4] = { (1 - fx) * (1 - fy), fx * (1 - fy), (1 - fx) * fy, fx * fy };
    u16 px[4] = { img[y0 * w + x0], img[y0 * w + x1], img[y1 * w + x0], img[y1 * w + x1] };
    out[0] = out[1] = out[2] = 0.0f;
    for (int i = 0; i < 4; i++)
    {
        float r, g, b;
        unpack565(px[i], &r, &g, &b);
        out[0] += r * wt[i]; 
        out[1] += g * wt[i];
        out[2] += b * wt[i];
    }
    return true;
}

// convert 565 to RGB8
static u8 *to888(const u16 *src, int w, int h)
{
    u8 *rgb = malloc((size_t)w * h * 3);
    if (!rgb) return NULL;
    for (int i = 0; i < w * h; i++) {
        u16 p = src[i];
        u8 r = (p >> 11) & 31, g = (p >> 5) & 63, b = p & 31;
        rgb[i * 3 + 0] = (r << 3) | (r >> 2);
        rgb[i * 3 + 1] = (g << 2) | (g >> 4);
        rgb[i * 3 + 2] = (b << 3) | (b >> 2);
    }
    return rgb;
}

// If dual mode is active, stretch the camera frame
// How can I be sure im here
static u8 *stitch(const PhotoJob *j)
{
    int w = j->w, h = j->h, ow = j->outW;
    u8 *rgb = malloc((size_t)ow * h * 3);
    if (!rgb) return NULL;
    const Affine *m = &j->xf;
    float det = m->a * m->d - m->b * m->c;
    float ia = m->d / det, ib = -m->b / det, ic = -m->c / det, id = m->a / det;
    float fadeStart = (float)w - j->feather;
    float invFeather = 1.0f / j->feather;

    for (int y = 0; y < h; y++)
        for (int x = 0; x < ow; x++) {
            u8 *o = rgb + ((size_t)y * ow + x) * 3;
            float L[3] = { 0, 0, 0 }, R[3];
            if (x < w) unpack565(j->left[y * w + x], &L[0], &L[1], &L[2]);
            if (x < fadeStart) { o[0] = (u8)L[0]; o[1] = (u8)L[1]; o[2] = (u8)L[2]; continue; }

            float dx = x - m->tx, dy = y - m->ty;
            bool has = sample565(j->right, w, h, ia * dx + ib * dy, ic * dx + id * dy, R);
            float a = (x >= w) ? 1.0f : (x - fadeStart) * invFeather;
            if (!has) { R[0] = R[1] = R[2] = 0.0f; if (x < w) a = 0.0f; }
            for (int c = 0; c < 3; c++) {
                float v = L[c] * (1.0f - a) + R[c] * a + 0.5f;
                o[c] = (u8)(v > 255.0f ? 255.0f : v);
            }
        }
    return rgb;
}

// Between anyone who reads this dumpster fire and me for a sec
// Theres plenty of times where I wanted to give up, and I don't mean just now.
// Plenty of things have happened to make me want to give up 
// I have had feelings of suicide down to not many things keeping me going 
// except one thing, getting better
// don't give up. You're going through hell, why stop in it? - Adam

// Use calibration data to properly display a 3D image
static u8 *sideBySide(const PhotoJob *j)
{
    int w = j->w, h = j->h, x0 = j->outX0, ew = j->outW - j->outX0;
    if (ew <= 0) return NULL;
    u8 *rgb = malloc((size_t)ew * 2 * h * 3);
    if (!rgb) return NULL;
    const Affine *m = &j->xf;
    float det = m->a * m->d - m->b * m->c;
    float ia = m->d / det, ib = -m->b / det, ic = -m->c / det, id = m->a / det;

    for (int y = 0; y < h; y++)
        for (int x = 0; x < ew; x++) {
            u8 *oL = rgb + ((size_t)y * ew * 2 + x) * 3;
            u8 *oR = oL + (size_t)ew * 3;
            float L[3], R[3];
            unpack565(j->left[y * w + x0 + x], &L[0], &L[1], &L[2]);
            float dx = (x0 + x) - m->tx, dy = y - m->ty;
            if (!sample565(j->right, w, h, ia * dx + ib * dy, ic * dx + id * dy, R)) R[0] = R[1] = R[2] = 0.0f;
            for (int c = 0; c < 3; c++) {
                oL[c] = (u8)(L[c] + 0.5f);
                float v = R[c] + 0.5f;
                oR[c] = (u8)(v > 255.0f ? 255.0f : v);
            }
        }
    return rgb;

}

// I mean I have no idea what this does but if I squint I think it says save image?
// oh mah gaw
static bool writeImage(const char *path, int w, int h, const u8 *rgb, bool png)
{
    if (!rgb) return false;
    return png ? stbi_write_png(path, w, h, 3, rgb, w * 3) != 0
               : stbi_write_jpg(path, w, h, 3, rgb, 92) != 0;   // quality 92
}

// photo thread
static void photoWorker(void *arg)
{
    (void)arg;
    PhotoJob *j = &job;
    const char *ext = j->png ? "png" : "jpg";
    char path[64];
    bool ok;
    u8 *rgb;

    // I came out of a bender holy FUCK AM I FUCKIN JOHN ELSE IF 
    if (j->rgb) {
        // On low light stacks, save directly since most of our work is done already.
        snprintf(path, sizeof path, PHOTO_DIR "/POL_%04d.%s", j->num, ext);
        ok = writeImage(path, j->w, j->h, j->rgb, j->png);
        free(j->rgb);
        j->rgb = NULL;
    } else if (j->mode == MODE_3D) {
        rgb = sideBySide(j);
        snprintf(path, sizeof path, PHOTO_DIR "/POL_%04d_3D.%s", j->num, ext);
        ok = writeImage(path, 2 * (j->outW - j->outX0), j->h, rgb, j->png);
        free(rgb);
    } else if (j->mode == MODE_DUAL) {
        rgb = stitch(j);
        snprintf(path, sizeof path, PHOTO_DIR "/POL_%04d.%s", j->num, ext);
        ok = writeImage(path, j->outW, j->h, rgb, j->png);
        free(rgb);
    } else if (j->mode == MODE_ALIGN) {
        rgb = to888(j->left, j->w, j->h);
        snprintf(path, sizeof path, PHOTO_DIR "/POL_%04d_L.%s", j->num, ext);
        ok = writeImage(path, j->w, j->h, rgb, j->png);
        free(rgb);
        rgb = to888(j->right, j->w, j->h);
        snprintf(path, sizeof path, PHOTO_DIR "/POL_%04d_R.%s", j->num, ext);
        ok = writeImage(path, j->w, j->h, rgb, j->png) && ok;
        free(rgb);
    } else {
        rgb = to888(j->left, j->w, j->h);
        snprintf(path, sizeof path, PHOTO_DIR "/POL_%04d.%s", j->num, ext);
        ok = writeImage(path, j->w, j->h, rgb, j->png);
        free(rgb);
    }
    free(j->left);
    free(j->right);
    j->left = j->right = NULL;
    photoState = ok ? 2 : 3;

}

void waitPhotoThread(void)
{
    if (photoThread) {
        threadJoin(photoThread, U64_MAX);
        threadFree(photoThread);
        photoThread = NULL;
    }
}

static void launchWorker(void)
{
    // Runs on Core2 on N3DS in theory, on O3DS I'll probably move parts of the camera to Core1
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (prio < 0x3F) prio++;
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    if (n3ds) photoThread = threadCreate(photoWorker, NULL, 64 * 1024, prio, 2, false);
    if (!photoThread) photoThread = threadCreate(photoWorker, NULL, 64 * 1024, prio, -2, false);
    if (!photoThread) photoWorker(NULL);  

}

// Give frames to worker 
void startPhoto(const Settings *s, const u16 *left, const u16 *right, int w, int h, const Affine *xf, int outX0, int outW)
{
    if (photoState == 1) return;   // still saving the previous photo
    waitPhotoThread();

    size_t bytes = (size_t)w * h * 2;
    job.mode = s->mode; job.w = w; job.h = h; job.png = s->png;
    job.xf = *xf; job.outW = outW; job.outX0 = outX0; job.feather = 24.0f * w / 640.0f;
    job.left  = malloc(bytes);
    job.right = right ? malloc(bytes) : NULL;
    if (!job.left || (right && !job.right)) {
        free(job.left); free(job.right);
        job.left = job.right = NULL;
        photoState = 3;
        return;
    }
    // Camera already wrote a previous frame so invalidate
    GSPGPU_InvalidateDataCache(left, bytes);
    memcpy(job.left, left, bytes);
    if (right) { GSPGPU_InvalidateDataCache(right, bytes); memcpy(job.right, right, bytes); }

    mkdir(PHOTO_DIR, 0777);   // If the directory exists, it doesn't matter
    nextPhotoNum = findFreeNumber(nextPhotoNum);
    job.num = nextPhotoNum++;

    if (s->shutter) CAMU_PlayShutterSound(SHUTTER_SOUND_TYPE_NORMAL);
    photoState = 1;

    launchWorker();
}

// indicate if saving actually worked
void printPhotoStatus(void)
{
    int st = photoState;
    if (st == photoShown) return;
    photoShown = st;
    char msg[48] = "";
    if (st == 1) snprintf(msg, sizeof msg, " Photo: saving...");
    else if (st == 2) snprintf(msg, sizeof msg, " Photo: saved POL_%04d", job.num);
    else if (st == 3) snprintf(msg, sizeof msg, " Photo: save failed");
    printf("\x1b[30;1H%-39s", msg);
}

bool photoBusy(void)
{
    return photoState == 1;
}

void photoRedrawStatus(void)
{
    photoShown = -1;   // printPhotoStatus() will print it again
}

// Save already finished image
void startPhotoRGB(const Settings *s, u8 *rgb, int w, int h)
{
    if (photoState == 1) { free(rgb); return; }   
    waitPhotoThread();
    job.mode = MODE_SINGLE; job.w = w; job.h = h; job.png = s->png;
    job.left = job.right = NULL;
    job.rgb = rgb;
    mkdir(PHOTO_DIR, 0777);
    nextPhotoNum = findFreeNumber(nextPhotoNum);
    job.num = nextPhotoNum++;
    photoState = 1;
    launchWorker();
}
