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

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_THREAD_LOCALS
#include "stb_image.h"

#define MAX_PHOTOS 1000

static char **galFiles = NULL;   
static int galCount = 0, galIdx = 0;
static int vImgW = 0, vImgH = 0; 
static int galOrigW = 0, galOrigH = 0, galShrink = 1;
static long galBytes = 0;
static char galErr[40] = "";
static bool galStereo = false;

// Get filename
static bool isImageName(const char *n)
{
    const char *dot = strrchr(n, '.');
    return dot && (!strcasecmp(dot, ".jpg") || !strcasecmp(dot, ".jpeg") || !strcasecmp(dot, ".png"));
}


static int cmpName(const void *a, const void *b)
{
    return strcmp(*(char * const *)a, *(char * const *)b);
}

// Free slots
void galleryFree(void)
{
    for (int i = 0; i < galCount; i++) free(galFiles[i]);
    free(galFiles);
    galFiles = NULL;
    galCount = 0;
}

static void galleryScan(void)
{
    galleryFree();
    DIR *d = opendir(PHOTO_DIR);
    if (!d) return;
    galFiles = malloc(MAX_PHOTOS * sizeof(char *));
    struct dirent *e;
    while (galFiles && galCount < MAX_PHOTOS && (e = readdir(d)) != NULL)
        if (isImageName(e->d_name)) galFiles[galCount++] = strdup(e->d_name);
    closedir(d);
    if (galCount > 1) qsort(galFiles, galCount, sizeof(char *), cmpName);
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

void galleryRedrawInfo(void)
{
    consoleClear();
    printf("\x1b[1;1H Polaris-3DS  -  \x1b[33mGallery\x1b[0m\n\n");
    if (galCount == 0) {
        printf(" No photos in %s yet.\n", PHOTO_DIR);
    } else {
        printf(" Photo %d / %d\n", galIdx + 1, galCount);
        printf(" %.38s\n\n", galFiles[galIdx]);
        if (galErr[0]) {
            printf(" \x1b[31m%s\x1b[0m\n", galErr);
        } else {
            if (galStereo) printf(" %d x %d x2 (3D)   %ld KB\n", galOrigW / 2, galOrigH, (galBytes + 1023) / 1024);
            else           printf(" %d x %d   %ld KB\n", galOrigW, galOrigH, (galBytes + 1023) / 1024);
             if (galShrink > 1) printf(" (shown at 1/%d size)\n", galShrink);
        }
    }
    printf("\x1b[24;1H D-Pad L/R or L/R: browse\n");
    printf(" X: 400/800px\n");
    printf(" B: back to camera   START: quit\n");
}

static void galleryLoad(int idx)
{
    galErr[0] = '\0';
    vImgW = vImgH = 0;
    galStereo = false;
    if (galCount == 0) return;
    char path[96];
    snprintf(path, sizeof path, PHOTO_DIR "/%s", galFiles[idx]);

    struct stat st;
    galBytes = (stat(path, &st) == 0) ? (long)st.st_size : 0;

    printf("\x1b[8;1H Loading...                    ");
    int w, h, comp;
    u8 *rgb = stbi_load(path, &w, &h, &comp, 3);   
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
    galleryRedrawInfo();
    galleryLoad(galIdx);
    galleryRedrawInfo();
}

// Step to the next (+1) or previous (-1) photo, wrapping around
void galleryStep(int dir)
{
    if (galCount == 0) return;
    galIdx = wrap(galIdx + dir, galCount);
    galleryRedrawInfo();
    galleryLoad(galIdx);
    galleryRedrawInfo();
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