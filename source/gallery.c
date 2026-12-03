// View photos, shocking ability I know

#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <sys/stat.h>
#include "settings.h"
#include "photo.h"     // PHOTO_DIR
#include "render.h"
#include "gallery.h"
#include "ramstore.h"
#include "framerec.h"
#include "gifsave.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_THREAD_LOCALS
#define STBI_ONLY_GIF
#include "stb_image.h"

#define MAX_PHOTOS 1000

static char **galFiles = NULL;   
static int galCount = 0, galIdx = 0;
static int vImgW = 0, vImgH = 0; 
static int galOrigW = 0, galOrigH = 0, galShrink = 1;
static long galBytes = 0;
static char galErr[40] = "";
static bool galStereo = false;
static bool galGif = false;

// Get filename
static bool isImageName(const char *n)
{
    const char *dot = strrchr(n, '.');
    return dot && (!strcasecmp(dot, ".jpg") || !strcasecmp(dot, ".jpeg") || !strcasecmp(dot, ".png") || !strcasecmp(dot, ".gif"));
}

static bool isGifName(const char *n)
{
    const char *dot = strrchr(n, '.');
    return dot && !strcasecmp(dot, ".gif");
}

static int cmpName(const void *a, const void *b)
{
    return strcmp(*(char * const *)a, *(char * const *)b);
}


// Gif playback
typedef struct { u16 *pic[2]; int delay; volatile bool ready; } AnimSlot;
static struct {
    FILE *f;
    char *vbuf;
    stbi__context ctx;
    stbi__gif *g;
    int w, h;              // GIF size
    int ow, oh, shrink;    // size, per eye
    bool stereo;
    int frames;            // frames decoded 
    AnimSlot slot[2];
    int show;              // slot shown next
    u64 due;               
    Thread thread;
    volatile bool stop;
    bool playing;
} anim;

static void animClose(void)
{
    if (anim.thread) {
        anim.stop = true;
        threadJoin(anim.thread, U64_MAX);
        threadFree(anim.thread);
    }
    if (anim.g) { STBI_FREE(anim.g->out); STBI_FREE(anim.g); }
    if (anim.f) fclose(anim.f);
    free(anim.vbuf);
    for (int s = 0; s < 2; s++) { free(anim.slot[s].pic[0]); free(anim.slot[s].pic[1]); }
    memset(&anim, 0, sizeof anim);
}


static int animDecode(void)
{
    int comp;
    stbi_uc *p = stbi__gif_load_next(&anim.ctx, anim.g, &comp, 4, NULL);
    if (p == (stbi_uc *)&anim.ctx) {
        if (anim.frames <= 1) return -1;
        if (fseek(anim.f, 0, SEEK_SET) != 0) return 0;
        STBI_FREE(anim.g->out);
        memset(anim.g, 0, sizeof *anim.g);
        stbi__start_file(&anim.ctx, anim.f);
        anim.frames = 0;
        p = stbi__gif_load_next(&anim.ctx, anim.g, &comp, 4, NULL);
        if (p == (stbi_uc *)&anim.ctx) return -1;
    }
    if (!p) return 0;
    anim.frames++;
    return 1;
}

// RGBA frame
static void animConvert(u16 *dst, int x0)
{
    const u8 *out = anim.g->out;
    int f = anim.shrink, W = anim.w;
    u32 m = recip31((u32)(f * f));
    for (int y = 0; y < anim.oh; y++)
        for (int x = 0; x < anim.ow; x++) {
            u32 r = 0, g = 0, b = 0;
            for (int j = 0; j < f; j++) {
                const u8 *src = out + ((size_t)(y * f + j) * W + x0 + x * f) * 4;
                for (int i = 0; i < f; i++) { r += src[0]; g += src[1]; b += src[2]; src += 4; }
            }
            if (f > 1) { r = mulDiv(r, m); g = mulDiv(g, m); b = mulDiv(b, m); }
            dst[y * anim.ow + x] = (u16)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        }
}

static int animDelay(void) { return anim.g->delay >= 20 ? anim.g->delay : 100; }   

static void animThreadFn(void *arg)
{
    (void)arg;
    int k = 0;
    while (!anim.stop) {
        AnimSlot *sl = &anim.slot[k];
        if (sl->ready) { svcSleepThread(2000000LL); continue; }  
        if (animDecode() <= 0) break;
        animConvert(sl->pic[0], 0);
        if (anim.stereo) animConvert(sl->pic[1], anim.w / 2);
        sl->delay = animDelay();
        __sync_synchronize();    
        sl->ready = true;
        k ^= 1;
    }
}

// Open gif and show the first frame
static bool animOpen(const char *path, bool stereo, bool play)
{
    animClose();
    anim.f = fopen(path, "rb");
    if (!anim.f) return false;
    anim.vbuf = malloc(64 * 1024);
    if (anim.vbuf) setvbuf(anim.f, anim.vbuf, _IOFBF, 64 * 1024);
    anim.g = (stbi__gif *)STBI_MALLOC(sizeof(stbi__gif));
    if (!anim.g) return false;
    memset(anim.g, 0, sizeof *anim.g);
    stbi__start_file(&anim.ctx, anim.f);
    if (animDecode() != 1) return false;

    anim.w = anim.g->w; anim.h = anim.g->h;
    anim.stereo = stereo && anim.w >= 2;
    int ew = anim.stereo ? anim.w / 2 : anim.w, f = 1;
    while ((ew / f) > TEX_W || (anim.h / f) > TEX_H) f++;
    anim.shrink = f; anim.ow = ew / f; anim.oh = anim.h / f;
    size_t bytes = (size_t)anim.ow * anim.oh * 2;
    for (int s = 0; s < 2; s++)
        for (int e = 0; e < (anim.stereo ? 2 : 1); e++)
            if (!(anim.slot[s].pic[e] = malloc(bytes))) return false;

    // Display 1st frame
    AnimSlot *sl = &anim.slot[0];
    animConvert(sl->pic[0], 0);
    if (anim.stereo) { animConvert(sl->pic[1], anim.w / 2); renderUploadPicture(sl->pic[1], anim.ow, anim.oh, 1); }
    renderUploadPicture(sl->pic[0], anim.ow, anim.oh, 0);
    anim.due = osGetTime() + (u64)animDelay();
    if (!play) return true;

    // Decode next frames
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (prio < 0x3F) prio++;
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    if (n3ds) anim.thread = threadCreate(animThreadFn, NULL, 64 * 1024, prio, 2, false);
    if (!anim.thread) anim.thread = threadCreate(animThreadFn, NULL, 64 * 1024, prio, -2, false);
    anim.playing = anim.thread != NULL;
    return true;
}

void galleryTick(void)
{
    if (!anim.playing) return;
    AnimSlot *sl = &anim.slot[anim.show];
    if (!sl->ready) return;
    u64 now = osGetTime();
    if (now < anim.due) return;
    __sync_synchronize();
    if (anim.stereo) renderUploadPicture(sl->pic[1], anim.ow, anim.oh, 1);
    renderUploadPicture(sl->pic[0], anim.ow, anim.oh, 0);
    anim.due = (now - anim.due > 100 ? now : anim.due) + (u64)sl->delay;
    sl->ready = false;
    anim.show ^= 1;
}

void galleryClose(void) { animClose(); }

// Free slots
void galleryFree(void)
{
    animClose();
    for (int i = 0; i < galCount; i++) free(galFiles[i]);
    free(galFiles);
    galFiles = NULL;
    galCount = 0;
}

#define RAM_PREFIX "ram:"
static bool isRam(const char *n) { return !strncmp(n, RAM_PREFIX, 4); }

#define REC_PREFIX "rec:"
static bool isRec(const char *n) { return !strncmp(n, REC_PREFIX, 4); }



static void galleryScan(void)
{
    galleryFree();
    galFiles = malloc(MAX_PHOTOS * sizeof(char *));
    if (!galFiles) return;
    DIR *d = opendir(PHOTO_DIR);
    if (d) {
        struct dirent *e;
        while (galCount < MAX_PHOTOS && (e = readdir(d)) != NULL)
            if (isImageName(e->d_name)) galFiles[galCount++] = strdup(e->d_name);
        closedir(d);
        if (galCount > 1) qsort(galFiles, galCount, sizeof(char *), cmpName);
    }
    for (int i = 0; i < ramStoreCount() && galCount < MAX_PHOTOS; i++) {
        char n[40];
        snprintf(n, sizeof n, RAM_PREFIX "%s", ramStoreGet(i)->name);
        galFiles[galCount++] = strdup(n);
    }
    for (int i = 0; i < recCount() && galCount < MAX_PHOTOS; i++) {
        char n[16];
        snprintf(n, sizeof n, REC_PREFIX "%04d", i);
        galFiles[galCount++] = strdup(n);
    }

}

// Converts picture data to textures
// rgb = scrW width, uploads W x H region at column X0
static void uploadPicture(const u8 *rgb, int scrW, int x0, int w, int h, int eye)
{
    int f = 1;
    while ((w / f) > TEX_W || (h / f) > TEX_H) f++;
    int ow = w / f, oh = h / f;
    u16 *pic = malloc((size_t)ow * oh * 2);
    if (!pic) { snprintf(galErr, sizeof galErr, "Out of memory"); return; }

    u32 m = recip31((u32)(f * f));
    for (int y = 0; y < oh; y++)
        for (int x = 0; x < ow; x++) {
            u32 r = 0, g = 0, b = 0;
            for (int j = 0; j < f; j++) {
                const u8 *src = rgb + ((size_t)(y * f + j) * scrW + x0 + x * f) * 3;
                for (int i = 0; i < f; i++) { r += src[0]; g += src[1]; b += src[2]; src += 3; }
            }
            r = mulDiv(r, m);
            g = mulDiv(g, m);
            b = mulDiv(b, m);
            pic[y * ow + x] = (u16)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        }
    renderUploadPicture(pic, ow, oh, eye);   // main.c does the GPU part
    free(pic);
    vImgW = ow; 
    vImgH = oh; 
    galShrink = f;
}

void galleryInfoText(char *out, size_t n)
{
    size_t len = 0;
    out[0] = '\0';
    #define ADD(...) do { if (len < n) len += snprintf(out + len, n - len, __VA_ARGS__); } while (0)
    if (galCount == 0) {
        ADD("No photos in %s yet.\n", PHOTO_DIR);
    } else {
        ADD("Photo %d / %d\n", galIdx + 1, galCount);
        if (isRec(galFiles[galIdx]))      ADD("Recorded frame %d / %d  (in RAM)\n", atoi(galFiles[galIdx] + 4) + 1, recCount());
        else if (isRam(galFiles[galIdx])) ADD("%.30s  (in RAM)\n", galFiles[galIdx] + 4);
        else ADD("%.38s\n", galFiles[galIdx]);
        if (galErr[0]) {
            ADD("%s\n", galErr);
        } else {
            if (galStereo) ADD("%d x %d x2 (3D)   %ld KB\n", galOrigW / 2, galOrigH, (galBytes + 1023) / 1024);
            else ADD("%d x %d   %ld KB\n", galOrigW, galOrigH, (galBytes + 1023) / 1024);
            if (galShrink > 1) ADD("Shown at 1/%d size\n", galShrink);
            if (galGif) ADD("%s\n", anim.playing ? "GIF" : "GIF (paused while a GIF saves)");
            if (isRec(galFiles[galIdx])) ADD("Y: save all %d frames to SD\nA: save as animated GIF\n", recCount());

        }
    }
    #undef ADD
}


static void galleryLoad(int idx)
{
    animClose();
    galErr[0] = '\0';
    vImgW = vImgH = 0;
    galStereo = false;
    galGif = false;
    if (galCount == 0) return;
    int w, h, comp;
    u8 *rgb;
    if (isRec(galFiles[idx])) {
        // Raw RGB565
        int i = atoi(galFiles[idx] + 4);
        const RecSetup *su = recSetup();
        const u16 *L = recLeft(i), *R = recRight(i);
        if (!L) { snprintf(galErr, sizeof galErr, "No longer in RAM"); return; }
        if (su->w > TEX_W || su->h > TEX_H) { snprintf(galErr, sizeof galErr, "Frame too big to show"); return; }
        galOrigW = su->w; galOrigH = su->h;
        galBytes = (long)su->w * su->h * 2 * (R ? 2 : 1);
        galShrink = 1;
        galStereo = su->mode == MODE_3D && R;
        if (galStereo) { renderUploadPicture(R, su->w, su->h, 1); galOrigW = su->w * 2; }
        renderUploadPicture(L, su->w, su->h, 0);
        vImgW = su->w; vImgH = su->h;
        return;
    }
    if (isGifName(galFiles[idx])) {
        char path[96];
        snprintf(path, sizeof path, PHOTO_DIR "/%s", galFiles[idx]);
        struct stat st;
        galBytes = (stat(path, &st) == 0) ? (long)st.st_size : 0;
        bool stereo = strstr(galFiles[idx], "_3D") || strstr(galFiles[idx], "_3d");
        // Saving a GIF needs the free RAM, so only show the first frame meanwhile
        if (!animOpen(path, stereo, !gifBusy())) {
            animClose();
            const char *why = stbi_failure_reason();
            snprintf(galErr, sizeof galErr, "Can't open: %.26s", why ? why : "file");
            return;
        }
        galGif = true;
        galOrigW = anim.w; galOrigH = anim.h;
        galStereo = anim.stereo;
        galShrink = anim.shrink;
        vImgW = anim.ow; vImgH = anim.oh;
        return;
    }
    if (isRam(galFiles[idx])) {
        // Decode straight from the copy in memory
        const RamPhoto *rp = ramStoreFind(galFiles[idx] + 4);
        if (!rp) { snprintf(galErr, sizeof galErr, "No longer in RAM"); return; }
        galBytes = (long)rp->size;
        rgb = stbi_load_from_memory(rp->data, (int)rp->size, &w, &h, &comp, 3);
    } else {
        char path[96];
        snprintf(path, sizeof path, PHOTO_DIR "/%s", galFiles[idx]);
        struct stat st;
        galBytes = (stat(path, &st) == 0) ? (long)st.st_size : 0;
        rgb = stbi_load(path, &w, &h, &comp, 3);
    }
    if (!rgb) {
        snprintf(galErr, sizeof galErr, "Can't open: %.26s", stbi_failure_reason());
        return;
    }
    galOrigW = w; galOrigH = h;

    // Upload 3D data if the image is actually 3D, insane concept I know
    galStereo = (strstr(galFiles[idx], "_3D") || strstr(galFiles[idx], "_3d")) && w >= 2;
    if (galStereo) {
        uploadPicture(rgb, w, w / 2, w / 2, h, 1);
        uploadPicture(rgb, w, 0, w / 2, h, 0);
    }   else {
        uploadPicture(rgb, w, 0, w, h, 0);
    }
    stbi_image_free(rgb);
}



// List the photos and show the newest one (the cameras must already be off)
void galleryOpen(void)
{
    galleryScan();
    galIdx = galCount > 0 ? galCount - 1 : 0;
    galleryLoad(galIdx);
}

// Step to the next (+1) or previous (-1) photo, wrapping around
void galleryStep(int dir)
{
    if (galCount == 0) return;
    galIdx = wrap(galIdx + dir, galCount);
    galleryLoad(galIdx);
}

// Size of the picture currently in the texture; false if there isn't one
bool galleryPictureSize(int *w, int *h)
{
    *w = vImgW; *h = vImgH;
    return vImgW > 0 && vImgH > 0;
}

// 3D if true
bool galleryIsStereo(void)
{
    return galStereo && vImgW > 0;
}

bool galleryOnRecording(void)
{
    return galCount > 0 && isRec(galFiles[galIdx]);
}