// Man homebrew kind of fucking stinks now but we ball
// Welcome to I have ADHD and can't care, have a 3DS camera app that I can't test
// I need money man, but the only odd one out is the 2DS which I need a camera for so...
// And a N3DS regular but fuck it we ball.

#include <3ds.h>
#include <citro3d.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <math.h>
#include <sys/stat.h>
#include <dirent.h>
#include <strings.h>
#include "vshader_shbin.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_THREAD_LOCALS
#include "stb_image.h"


// Cam maxes out at 640x480.
//Fair warning
//This ones going to be weirder than usual
//Can't be helped
#define MAX_CAM_W 640
#define MAX_CAM_H 480
#define TOP_H 240
// We're dumping camera data to a texture now
#define TEX_W 1024
#define TEX_H 512

#define PI_F 3.14159265f

//You called me, so here I am
// Render targets, RGBA8 to RGB8 for top display
#define DISPLAY_TRANSFER_FLAGS \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) | \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) | \
     GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))


// Transfer RGB565 camera data to a texture
#define TEXTURE_TRANSFER_FLAGS \
    (GX_TRANSFER_FLIP_VERT(1) | GX_TRANSFER_OUT_TILED(1) | GX_TRANSFER_RAW_COPY(0) | \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB565) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) | \
     GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))


// Option tables

// What camera is active. Either Outer L/R or innter cam
typedef struct{ const char *name; u32 select; u32 port; u32 color; } CamOpt;
static const CamOpt CAMS[] = 
{
    { "Outer 1", SELECT_OUT1, PORT_CAM1, 0xFF5050 }, //Red Badge
    { "Outer 2", SELECT_OUT2, PORT_CAM2, 0xFFA000 }, //Amber Badge
    { "Inner", SELECT_IN1, PORT_CAM1, 0x00A0FF }, //Blue
};
#define NUM_CAMS (int)(sizeof(CAMS) / sizeof(CAMS[0]))

//You are a worm through time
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

//The thunder song distorts you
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
};
#define NUM_RATES (int)(sizeof(RATES) / sizeof(RATES[0]))

//Happiness comes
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
enum { MODE_SINGLE, MODE_DUAL, MODE_ALIGN, NUM_MODES };
static const char *MODE_NAMES[NUM_MODES] = { "Single Camera", "Dual", "Alignment Test" };

// Distance from subject
typedef struct { const char *name; float mm; } DistOpt;
static const DistOpt DISTS[] = {
    { "0.3 m", 300.0f }, { "0.5 m", 500.0f }, { "1 m", 1000.0f },
    { "2 m", 2000.0f },  { "5 m", 5000.0f },  { "10 m", 10000.0f },
};

#define NUM_DISTS (int)(sizeof(DISTS) / sizeof(DISTS[0]))

static const char *CAL_NAMES[3] = { "Off", "On", "Inverted" };


//White pears but yellow and red in the eye
// Settings
typedef struct {
    int  mode, cam, size, rate, wb;
    int  exposure; 
    int  dist, fineX, calMode;
    bool wide, autoExp, noise, swapLR, png;
    bool shutter, alignOnShot;
} Settings;

//THrough a mirror, inverted is made right
// Menu items
enum { M_MODE, M_CAM, M_SIZE, M_WIDE, M_AE, M_EXP, M_WB, M_RATE, M_NOISE, M_DIST, M_FINEX, M_CAL, M_SWAP, M_FMT, M_SHUTTER, M_SHOTALIGN, M_COUNT };
static const char *MENU_LABELS[M_COUNT] = {
    "Mode", "Camera", "Resolution", "Top screen", "Auto exposure",
    "Exposure", "White balance", "Frame rate", "Noise filter",
    "Distance", "Fine X", "Calibration", "Left Camera", "Photo Format",
    "Shutter Sound", "Align on shot"
};


static bool canWide = true;
static int wrap(int v, int n) { return ((v % n) + n) % n; }
static bool isDual(const Settings *s) { return s->mode != MODE_SINGLE; }


//Leave your insides by the door
// Camera memmory allocation
// Errors for outer cameras
static Handle errEvent[2];
static Handle camRecv[2] = {0, 0}; // Frame recieved events
static int camRecvIdx[2]; // Buffer which pending frame is written to
static int readyIdx[2];
static bool fresh[2];
static u16 *bufs[2][2]; // Number of buffers
static u32 unitBytes = 0;

static u32 portMask(int p) { return p == 0 ? PORT_CAM1 : PORT_CAM2; }
static int singlePort(const Settings *s) { return CAMS[s->cam].port == PORT_CAM1 ? 0 : 1; }
static u32 activeSelect(const Settings *s) { return isDual(s) ? SELECT_OUT1_OUT2 : CAMS[s->cam].select; }
static u32 activePorts(const Settings *s) { return isDual(s) ? PORT_BOTH : CAMS[s->cam].port; }


//Push the fingers through the surface into the wet
static void applyImageSettings(const Settings *s)
{
    // 3DS is weird, but basically auto exposure enabled makes settings more so a bias, while disabling it just locks to whatever
    u32 sel = activeSelect(s);
    CAMU_SetAutoExposure(sel, s->autoExp);
    CAMU_SetExposure(sel, (s8)s->exposure);
    CAMU_SetWhiteBalance(sel, WBS[s->wb].wb);
    CAMU_SetAutoWhiteBalance(sel, s->wb == 0);
    CAMU_SetNoiseFilter(sel, s->noise);
}

static void cancelReceive(void)
{
    for (int p = 0; p < 2; p++)
        if (camRecv[p]) {svcCloseHandle(camRecv[p]); camRecv[p] = 0; }
}

//You've always been the new you
static void armReceive(const Settings *s, int p, int idx)
{
    const SizeOpt *z = &SIZES[s->size];
    CAMU_SetReceiving(&camRecv[p], bufs[p][idx], portMask(p), (u32)z->w * z->h * 2, (s16)unitBytes);
    camRecvIdx[p] = idx;
}

//You want this to be true
// Call whenever any RES/FPS change occurs to reconfigure cameras
static void restartStream(const Settings *s)
{
    const SizeOpt *z = &SIZES[s->size];
    u32 sel = activeSelect(s), ports = activePorts(s);

    cancelReceive();
    CAMU_StopCapture(PORT_BOTH);
    CAMU_Activate(SELECT_NONE);

    CAMU_SetSize(sel, z->size, CONTEXT_A);
    CAMU_SetOutputFormat(sel, OUTPUT_RGB_565, CONTEXT_A);
    CAMU_SetFrameRate(sel, RATES[s->rate].fr);
    CAMU_SetTrimming(ports, false);
    CAMU_GetMaxBytes(&unitBytes, z->w, z->h);
    CAMU_SetTransferBytes(ports, unitBytes, z->w, z->h);
 
    CAMU_Activate(sel);
    // If using both cameras, then capture both 
    if (isDual(s)) CAMU_SynchronizeVsyncTiming(SELECT_OUT1, SELECT_OUT2);
    applyImageSettings(s);
    CAMU_ClearBuffer(ports);
    CAMU_StartCapture(ports);

    fresh[0] = fresh[1] = false;
    if (isDual(s)) { armReceive(s, 0, 0); armReceive(s, 1, 0); }
    else 
    armReceive(s, singlePort(s), 0);


}

// oi m8
// this kind of ran like ass on o3ds
// If an error occurs only buffer on one port instead of reconfiguring everything
static void recoverPort(const Settings *s, int p)
{
    if (camRecv[p]) { svcCloseHandle(camRecv[p]); camRecv[p] = 0; }
    fresh[p] = false;
    CAMU_ClearBuffer(portMask(p));
    CAMU_StartCapture(portMask(p));
    armReceive(s, p, readyIdx[p] ^ 1); // dont overwrite currently drawn frame
}

// Calibration data, any bullshit can be adjusted manually
static CAMU_StereoCameraCalibrationData cal;
static bool calOk = false;
static float baselineMm = 35.0f; // Base distance between outer cameras
static float aovDeg = 65.0f; // Diagonal FOV
static float calFocalPx = 0.0f; // Focal length in pixels 

static void loadCalibration(void)
{
    memset(&cal, 0, sizeof cal);
    calOk = R_SUCCEEDED(CAMU_GetStereoCameraCalibrationData(&cal)) && cal.imageWidth > 0;
    if (!calOk) return;
    if (cal.distanceCameras > 20.0f && cal.distanceCameras < 60.0f) baselineMm = cal.distanceCameras;
    if (cal.angleOfViewLeft > 30.0f && cal.angleOfViewLeft < 90.0f) aovDeg = cal.angleOfViewLeft;
    // Calculate focal lenghts
    if (cal.distanceToChart > 50.0f && fabsf(cal.translationX) > 1.0f) calFocalPx = fabsf(cal.translationX) * cal.distanceToChart / baselineMm;
}

// Wait fuck we have a GPU. fahhhhh
static DVLB_s *vshDvlb;
static shaderProgram_s program;
static int uLocProjection;
static C3D_Mtx projection;
static C3D_RenderTarget *target = NULL;
static C3D_Tex tex[2][2]; //2x buffer [set][eye]
static int texSet = 0; // Set in use by frame
static u16 *staging; //camera frame
static float screenW = 400.0f;


// Create render targets, also check for 800px
static void createTarget(bool wide)
{
    if (target) C3D_RenderTargetDelete(target);
    screenW = wide ? 800.0f : 400.0f;
    target = C3D_RenderTargetCreate(TOP_H, (int)screenW, GPU_RB_RGBA8, -1);
    C3D_RenderTargetSetOutput(target, GFX_TOP, GFX_LEFT, DISPLAY_TRANSFER_FLAGS);
    // Flip 90 degrees because 3ds screens are weird
    Mtx_OrthoTilt(&projection, 0.0f, screenW, (float)TOP_H, 0.0f, 0.0f, 1.0f, true);
}

static void gpuInit(bool wide)
{
    // Init buffers
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE);

    // load and bind shader
    vshDvlb = DVLB_ParseFile((u32 *)vshader_shbin, vshader_shbin_size);
    shaderProgramInit(&program);
    shaderProgramSetVsh(&program, &vshDvlb->DVLE[0]);
    C3D_BindProgram(&program);
    // Give shader projection values
    uLocProjection = shaderInstanceGetUniformLocation(program.vertexShader, "projection");

    // Get and set attributes (position texcoord color)
    C3D_AttrInfo *ai = C3D_GetAttrInfo();
    AttrInfo_Init(ai);
    AttrInfo_AddLoader(ai, 0, GPU_FLOAT, 4);
    AttrInfo_AddLoader(ai, 1, GPU_FLOAT, 2);
    AttrInfo_AddLoader(ai, 2, GPU_FLOAT, 4);

    // Disable depth/culling
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_CullFace(GPU_CULL_NONE);
    // Alpha blend dual mode textures
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);


    // Create and configure textures
    for (int i = 0; i < 2; i++)
        for(int e = 0; e < 2; e++)
        {
            C3D_TexInit(&tex[i][e], TEX_W, TEX_H, GPU_RGB565);
            C3D_TexSetFilter(&tex[i][e], GPU_LINEAR, GPU_LINEAR);  
            C3D_TexSetWrap(&tex[i][e], GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
        }

    staging = linearAlloc(TEX_W * TEX_H * 2);
    memset(staging, 0, TEX_W * TEX_H * 2);
    GSPGPU_FlushDataCache(staging, TEX_W * TEX_H * 2);
 
    createTarget(wide);
}

static void gpuExit(void)
{
    linearFree(staging);
    for (int i = 0; i < 2; i++)
        for(int e = 0; e < 2; e++)
            C3D_TexDelete(&tex[i][e]);
    C3D_RenderTargetDelete(target);
    shaderProgramFree(&program);
    DVLB_Free(vshDvlb);
    C3D_Fini();
}



//We stand around you while you dream

// Geomentry
// To blend both of the images together.
// The canvas contains the left camera data while the right gets transformed onto it.
// The distance is configurable for now although I might just lock it to a given value.
// Where x^1 = a*x + b*y + tx, y^1 = c*x + d*y + ty
typedef struct { float a, b, c, d, tx, ty; } Affine;
static const Affine IDENTITY = { 1, 0, 0, 1, 0, 0 };
static Affine rightXf = { 1, 0, 0, 1, 0, 0 };

static float camW = 640.0f, camH = 480.0f;
static float canvasX0 = 0.0f, canvasX1 = 640.0f;   // Horizontal extension
static float originX, originY, kx, ky;             // Texture -> display
static float dispW, dispH;
static float extPct = 0.0f;     // Extra width

static void applyXf(const Affine *m, float x, float y, float *ox, float *oy)
{
    *ox = m->a * x + m->b * y + m->tx;
    *oy = m->c * x + m->d * y + m->ty;
}

// Focal length in pixels at the current resolution
static float focalPx(void)
{
    if (calOk && calFocalPx > 0.0f)
        return calFocalPx * camW / (float)cal.imageWidth;
    // Fallback to measureing against diagonal image.
    float diag = sqrtf(camW * camW + camH * camH);
    return (diag * 0.5f) / tanf(aovDeg * 0.5f * PI_F / 180.0f);
}

// Given pixel shift between the cameras at a given distance
static float parallaxPx(float distMm)
{
    return focalPx() * baselineMm / distMm;
}

// Holy shiet we can calibrate into the future.
// The idea is to automatically calibrate the offsets of the camera to "extend" the fov. 
// Because the 3DS has dementia, its faster to downsample and grayscale frames to get it right.
// Also this is a button press because doing it per frame is absolutely demented on O3DS
// Configs
#define AA_MAX_W 256
#define AA_MAX_H 192
static u8 aaL[AA_MAX_W * AA_MAX_H], aaR[AA_MAX_W * AA_MAX_H];
static bool autoOn = false;
// Shift/offset at 640x480
static float autoDx640 = 0.0f;
static float autoDy640 = 0.0f;
static char alignMsg[48] = "";

// (r*2 + g + b in 565 -> 156)
static void downsampleLuma(const u16 *src, int w, int ds, int sw, int sh, u8 *dst)
{
    for (int y = 0; y < sh; y++)
        for (int x = 0; x < sw; x++) {
            u32 sum = 0;
            for (int j = 0; j < ds; j++) {
                const u16 *row = src + (y * ds + j) * w + x * ds;
                for (int i = 0; i < ds; i++) {
                    u16 p = row[i];
                    sum += ((p >> 11) & 31) * 2 + ((p >> 5) & 63) + (p & 31);
                }
            }
            dst[y * sw + x] = (u8)(sum / (u32)(ds * ds));
        }
}

// fit 4 sub pixels into one
static float subPixel(u32 cm, u32 c0, u32 cp)
{
    float denom = (float)cm - 2.0f * (float)c0 + (float)cp;
    return denom > 0.0f ? 0.5f * ((float)cm - (float)cp) / denom : 0.0f;
}

// m8 this is pure dementia
static void runAutoAlign(Settings *s, const u16 *left, const u16 *right)
{
    u64 t0 = svcGetSystemTick();
    int w = (int)camW, h = (int)camH;
    int ds = w / 160; if (ds < 1) ds = 1;
    while (w / ds > AA_MAX_W || h / ds > AA_MAX_H) ds++;
    int sw = w / ds, sh = h / ds;

    // Invalidate GPU caches as the CPU cares about them now
    GSPGPU_InvalidateDataCache(left,  (u32)w * h * 2);
    GSPGPU_InvalidateDataCache(right, (u32)w * h * 2);
    downsampleLuma(left,  w, ds, sw, sh, aaL);
    downsampleLuma(right, w, ds, sw, sh, aaR);

    // Search in a 130 pixel range.
    enum { MAX_NDX = 64, MAX_NDY = 17 };
    int minDx = -4;
    int maxDx = (130 * w / 640) / ds + 2;
    if (maxDx - minDx + 1 > MAX_NDX) maxDx = minDx + MAX_NDX - 1;
    int dyR = 8 / ds; if (dyR < 2) dyR = 2;
    if (2 * dyR + 1 > MAX_NDY) dyR = (MAX_NDY - 1) / 2;

    // Boundaries at right half of left image
    int x0 = sw / 2;  if (x0 < maxDx) x0 = maxDx;
    int x1 = sw + minDx;
    int y0 = dyR, y1 = sh - dyR;
    int npix = (x1 - x0) * (y1 - y0);
    if (npix <= 0) { snprintf(alignMsg, sizeof alignMsg, " Auto align: image too small"); return; }

    // If there isn't enough detail, fockin say so
    u32 sum = 0; u64 sum2 = 0;
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) { u32 v = aaL[y * sw + x]; sum += v; sum2 += v * v; }
    float mean = (float)sum / npix;
    float var  = (float)sum2 / npix - mean * mean;
    if (var < 16.0f) { snprintf(alignMsg, sizeof alignMsg, " Auto align: not enough detail"); return; }

    // Sum of differences for given values
    static u32 cost[MAX_NDY][MAX_NDX];
    u32 best = 0xFFFFFFFFu; int bdx = 0, bdy = 0;
    u64 total = 0; int count = 0;
    for (int dy = -dyR; dy <= dyR; dy++)
        for (int dx = minDx; dx <= maxDx; dx++) {
            u32 c = 0;
            for (int y = y0; y < y1; y++) {
                const u8 *lr = aaL + y * sw;
                const u8 *rr = aaR + (y - dy) * sw - dx;   // right pixel that lands on (x, y)
                for (int x = x0; x < x1; x++) {
                    int d = (int)lr[x] - (int)rr[x];
                    c += (u32)(d < 0 ? -d : d);
                }
            }
            cost[dy + dyR][dx - minDx] = c;
            total += c; count++;
            if (c < best) { best = c; bdx = dx; bdy = dy; }
        }

    u32 ms = (u32)((svcGetSystemTick() - t0) / CPU_TICKS_PER_MSEC);

    // Given the average shift, find the best match
    if ((float)best > 0.85f * (float)total / count) {
        snprintf(alignMsg, sizeof alignMsg, " Auto align: no clear match");
        return;
    }
    if (bdx == minDx) {
        snprintf(alignMsg, sizeof alignMsg, " Auto: no match (swap Left camera?)");
        return;
    }
    if (bdx == maxDx) {
        snprintf(alignMsg, sizeof alignMsg, " Auto align: subject too close");
        return;
    }

    float fx = (float)bdx, fy = (float)bdy;
    u32 *row = cost[bdy + dyR];
    fx += subPixel(row[bdx - minDx - 1], row[bdx - minDx], row[bdx - minDx + 1]);
    if (bdy > -dyR && bdy < dyR)
        fy += subPixel(cost[bdy + dyR - 1][bdx - minDx], row[bdx - minDx], cost[bdy + dyR + 1][bdx - minDx]);

    float dxFull = fx * ds, dyFull = fy * ds;
    autoDx640 = dxFull * 640.0f / camW;
    autoDy640 = dyFull * 640.0f / camW;
    autoOn = true;
    s->fineX = 0;  

    
    if (dxFull > 0.5f)
        snprintf(alignMsg, sizeof alignMsg, " Auto: %.1fpx dy%+.1f ~%.2fm (%lums)",
                 dxFull, dyFull, focalPx() * baselineMm / dxFull / 1000.0f, (unsigned long)ms);
    else
        snprintf(alignMsg, sizeof alignMsg, " Auto: %.1fpx dy%+.1f far (%lums)",
                 dxFull, dyFull, (unsigned long)ms);
}

// Horizontal shift
static float currentShift(const Settings *s)
{
    float base = autoOn ? autoDx640 * camW / 640.0f : parallaxPx(DISTS[s->dist].mm);
    return base + (float)s->fineX;
}



static void computeRightTransform(const Settings *s)
{
    float sc = 1.0f, rot = 0.0f, ty = 0.0f;
    if (calOk && s->calMode != 0) {
        float sign = (s->calMode == 2) ? -1.0f : 1.0f;
        float ratio = camW / (float)cal.imageWidth;        // calibration set at imagewidth
        if (cal.scale > 0.8f && cal.scale < 1.25f)
            sc = (sign > 0) ? cal.scale : 1.0f / cal.scale;
        rot = sign * cal.rotationZ * PI_F / 180.0f;
        ty = sign * cal.translationY * ratio;
    }
    // The horizontal placement instead gets set from the distance.
    // Auto alignment replaces calibration when used.
    if (autoOn) ty = autoDy640 * camW / 640.0f;
    float tx = currentShift(s);

 
    float cs = sc * cosf(rot), sn = sc * sinf(rot);
    float cx = camW * 0.5f, cy = camH * 0.5f;
    rightXf.a = cs;  rightXf.b = -sn;
    rightXf.c = sn;  rightXf.d = cs;
    // rotate/scale about the image centre, then shift
    rightXf.tx = cx - (cs * cx - sn * cy) + tx;
    rightXf.ty = cy - (sn * cx + cs * cy) + ty;
}





//You can almost hear our words but you forget
// Comp layouts
static void computeLayout(const Settings *s)
{
    const SizeOpt *z = &SIZES[s->size];
    camW = z->w;
    camH = z->h;
    computeRightTransform(s);
 
    canvasX0 = 0.0f;
    canvasX1 = camW;
    if (s->mode == MODE_DUAL) {
        // Set the Right edge of the right image to minimize gaps
        float xTop, xBot, yTmp;
        applyXf(&rightXf, camW, 0.0f, &xTop, &yTmp);
        applyXf(&rightXf, camW, camH, &xBot, &yTmp);
        float rightEdge = fminf(xTop, xBot);
        if (rightEdge > canvasX1) canvasX1 = rightEdge;
    }
    float cw = canvasX1 - canvasX0, ch = camH;
    extPct = (cw - camW) / camW * 100.0f;

    // Allow for displaying in both modes without fuckery
    float px = s->wide ? 2.0f : 1.0f;
    float physW, physH;
    if (cw * 240.0f >= ch * 400.0f) { physW = 400.0f; physH = 400.0f * ch / cw; }
    else { physH = 240.0f; physW = 240.0f * cw / ch; }
 
    ky = physH / ch;
    kx = ky * px;
    dispW = physW * px;
    dispH = physH;
    originX = (400.0f * px - dispW) / 2.0f;
    originY = (TOP_H - dispH) / 2.0f;

}

//This happens more and more now
// Copy cam frame into texture
static void uploadFrame(const u16 *cam, C3D_Tex *dst)
{
    #define GPU_RESTRIDE 1
    int w = (int)camW, h = (int)camH;
    #if GPU_RESTRIDE
        // copy textures with the GPU instead of having the CPU poorly pretend it can
        u32 rowUnits = (u32)(w * 2) / 16;
        u32 gapUnits = (u32)((TEX_W - w) * 2) / 16;
        C3D_SyncTextureCopy((u32 *)cam, GX_BUFFER_DIM(rowUnits, 0), (u32 *)staging, GX_BUFFER_DIM(rowUnits, gapUnits), (u32)w * h * 2, GX_TRANSFER_RAW_COPY(1));
    #else
        GSPGPU_InvalidateDataCache(cam, (u32)w * h * 2); // Camera DMA

        for (int y = 0; y < h; y++)
            memcpy(staging + y * TEX_W, cam + y * w, w * 2);
        GSPGPU_FlushDataCache(staging, TEX_W * h * 2);
    #endif

        C3D_SyncDisplayTransfer((u32 *)staging, GX_BUFFER_DIM(TEX_W, TEX_H), (u32 *)dst->data, GX_BUFFER_DIM(TEX_W, TEX_H), TEXTURE_TRANSFER_FLAGS);

}

static float texV(float py) { return py / TEX_H; }


//You gave us the permission in your regulations
static void vtx(float x, float y, float u, float v, u32 rgb, float alpha)
{
    C3D_ImmSendAttrib(x, y, 0.5f, 1.0f);
    C3D_ImmSendAttrib(u, v, 0.0f, 0.0f);
    C3D_ImmSendAttrib(((rgb >> 16) & 0xFF) / 255.0f, ((rgb >> 8) & 0xFF) / 255.0f, (rgb & 0xFF) / 255.0f, alpha);
}


//We wait in the stains
// m8 its a fockin rectangle now
static void quad(float x, float y, float w, float h, u32 rgb)
{
    C3D_ImmDrawBegin(GPU_TRIANGLE_STRIP);
    vtx(x, y, 0, 0, rgb, 1.0f);
    vtx(x, y + h, 0, 0, rgb, 1.0f);
    vtx(x + w, y, 0, 0, rgb, 1.0f);
    vtx(x + w, y + h, 0, 0, rgb, 1.0f);
    C3D_ImmDrawEnd();
}

// Follow you into the dark
// Follow you into the dark dark dark dark

// Draw a vertial strip of the camera image based on its location
static void imageStrip(const Affine *m, float ua, float ub, float aL, float aR)
{
    const float pu[4] = { ua, ua, ub, ub };
    const float pv[4] = { 0.0f, camH, 0.0f, camH };
    const float pa[4] = { aL, aL, aR, aR };
 
    C3D_ImmDrawBegin(GPU_TRIANGLE_STRIP);
    for (int i = 0; i < 4; i++) {
        float cx, cy;
        applyXf(m, pu[i], pv[i], &cx, &cy);
        float sx = originX + (cx - canvasX0) * kx;
        float sy = originY + cy * ky;
        vtx(sx, sy, pu[i] / TEX_W, texV(pv[i]), 0xFFFFFF, pa[i]);
    }
    C3D_ImmDrawEnd();
}


static void useTexture(bool textured)
{
    C3D_TexEnv *env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    if (textured) {
        // Color comes from the camera data while alpha from vertex
        C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, 0, 0);
        C3D_TexEnvFunc(env, C3D_RGB, GPU_REPLACE);
        C3D_TexEnvSrc(env, C3D_Alpha, GPU_PRIMARY_COLOR, 0, 0);
        C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
    } else {
        C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, 0, 0);
        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    }
}



//The Word that describes this is redacted
static void renderFrame(const Settings *s)
{
    //get/clear render targets
    C3D_RenderTargetClear(target, C3D_CLEAR_ALL, 0x000000FF, 0);
    C3D_FrameDrawOn(target);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, uLocProjection, &projection);
 
    useTexture(true);
 
    // Use the left camera as a reference
    C3D_TexBind(0, &tex[texSet][0]);
    imageStrip(&IDENTITY, 0.0f, camW, 1.0f, 1.0f);
 
    if (s->mode == MODE_ALIGN) {
        // Offset R image by 50%, depends on calibration if seems are there or not
        C3D_TexBind(0, &tex[texSet][1]);
        imageStrip(&rightXf, 0.0f, camW, 0.5f, 0.5f);
    }
    else if (s->mode == MODE_DUAL) {
        // Here the right image instead extends the left camera's
        // We find where the edge of the left camera is, and then overlay the corresponding data in the blanks to extend it
        float seamU = (camW - rightXf.tx - rightXf.b * camH * 0.5f) / rightXf.a;
        float feather = 24.0f * camW / 640.0f;
        if (seamU < camW) {
            if (seamU < 0.0f) seamU = 0.0f;
            float fadeStart = seamU - feather < 0.0f ? 0.0f : seamU - feather;
            C3D_TexBind(0, &tex[texSet][1]);
            if (seamU > fadeStart) imageStrip(&rightXf, fadeStart, seamU, 0.0f, 1.0f);
            imageStrip(&rightXf, seamU, camW, 1.0f, 1.0f);
        }
    }
 
    useTexture(false);
 
    // Anything outside our region gets masked
    float right = originX + dispW;
    if (originY > 0.0f) {
        quad(0, 0, screenW, originY, 0x000000);
        quad(0, originY + dispH, screenW, TOP_H - originY - dispH, 0x000000);
    }
    if (originX > 0.0f) quad(0, 0, originX, TOP_H, 0x000000);
    if (right < screenW) quad(right, 0, screenW - right, TOP_H, 0x000000);
 
    // Set camera indicator when both cameras are set.
    float px = s->wide ? 2.0f : 1.0f;
    for (int k = 0; k < NUM_CAMS; k++) {
        bool lit = isDual(s) ? (CAMS[k].select != SELECT_IN1) : (k == s->cam);
        u32 c = lit ? CAMS[k].color : 0x283228;
        quad((6 + k * 15) * px, 6.0f, 12.0f * px, 12.0f, c);
    }
}

// Photo
// Wait fuck what do you mean the photo app should be a photo app what the fuck?
// Supports all our modes, single is the usual
// Dual stitches the camera frames together, and align saves the two seperately
#define PHOTO_DIR "sdmc:/Polaris"

typedef struct {
    int mode, w, h, num;
    bool png;
    u16 *left, *right; // Stores camera frames
    Affine xf; // right image to full frame transform
    int outW; // width
    float feather;
} PhotoJob;

static PhotoJob job;
static Thread photoThread = NULL;
static volatile int photoState = 0; // Where 0 is idle, 1 is saving, 2 saved and 3 failed
static int photoShown = -1; // Printed on bottom screen
static int nextPhotoNum = 1;

// Check if files exist instead of blindly overwriting them
static bool fileExists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

// Find a free number for naming
static int findFreeNumber(int start)
{
    static const char *suffix[] = { ".jpg", ".png", "_L.jpg", "_L.png" };
    char path[64];
    for (int n = start; n < 10000; n++) {
        bool used = false;
        for (int i = 0; i < 4 && !used; i++) {
            snprintf(path, sizeof path, PHOTO_DIR "/POL_%04d%s", n, suffix[i]);
            used = fileExists(path);
        }
        if (!used) return n;
    }
    return 9999;
}

static inline void unpack565(u16 p, float *r, float *g, float *b)
{
    *r = (float)(((p >> 11) & 31) * 255 / 31);
    *g = (float)(((p >> 5) & 63) * 255 / 63);
    *b = (float)((p & 31) * 255 / 31);
}

// Samples of camera frame data
static bool sample565(const u16 *img, int w, int h, float u, float v, float out[3])
{
    if (u < 0.0f || v < 0.0f || u > (float)(w - 1) || v > (float)(h - 1)) return false;
    int x0 = (int)u, y0 = (int)v;
    int x1 = x0 + 1 < w ? x0 + 1 : x0;
    int y1 = y0 + 1 < h ? y0 + 1 : y0;
    float fx = u - x0, fy = v - y0;
    float wt[4] = { (1 - fx) * (1 - fy), fx * (1 - fy), (1 - fx) * fy, fx * fy };
    u16 px[4] = { img[y0 * w + x0], img[y0 * w + x1], img[y1 * w + x0], img[y1 * w + x1] };
    out[0] = out[1] = out[2] = 0.0f;
    for (int i = 0; i < 4; i++) {
        float r, g, b;
        unpack565(px[i], &r, &g, &b);
        out[0] += r * wt[i]; out[1] += g * wt[i]; out[2] += b * wt[i];
    }
    return true;
}

// Convert RGB565 -> RGB8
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

// When using dual mode, stitch the camera frames to form a complete image
static u8 *stitch(const PhotoJob *j)
{
    int w = j->w, h = j->h, ow = j->outW;
    u8 *rgb = malloc((size_t)ow * h * 3);
    if (!rgb) return NULL;
    const Affine *m = &j->xf;
    float det = m->a * m->d - m->b * m->c;
    float ia = m->d / det, ib = -m->b / det, ic = -m->c / det, id = m->a / det;
    float fadeStart = (float)w - j->feather;

    for (int y = 0; y < h; y++)
        for (int x = 0; x < ow; x++) {
            u8 *o = rgb + ((size_t)y * ow + x) * 3;
            float L[3] = { 0, 0, 0 }, R[3];
            if (x < w) unpack565(j->left[y * w + x], &L[0], &L[1], &L[2]);
            if (x < fadeStart) { o[0] = (u8)L[0]; o[1] = (u8)L[1]; o[2] = (u8)L[2]; continue; }

            float dx = x - m->tx, dy = y - m->ty;
            bool has = sample565(j->right, w, h, ia * dx + ib * dy, ic * dx + id * dy, R);
            float a = (x >= w) ? 1.0f : (x - fadeStart) / j->feather;
            if (!has) { R[0] = R[1] = R[2] = 0.0f; if (x < w) a = 0.0f; }
            for (int c = 0; c < 3; c++) {
                float v = L[c] * (1.0f - a) + R[c] * a + 0.5f;
                o[c] = (u8)(v > 255.0f ? 255.0f : v);
            }
        }
    return rgb;
}

// Gee I sure wonder
static bool writeImage(const char *path, int w, int h, const u8 *rgb, bool png)
{
    if (!rgb) return false;
    return png ? stbi_write_png(path, w, h, 3, rgb, w * 3) != 0
               : stbi_write_jpg(path, w, h, 3, rgb, 92) != 0;   // quality 92
}

// Photo thread
static void photoWorker(void *arg)
{
    (void)arg;
    PhotoJob *j = &job;
    const char *ext = j->png ? "png" : "jpg";
    char path[64];
    bool ok;
    u8 *rgb;

    if (j->mode == MODE_DUAL) {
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

static void waitPhotoThread(void)
{
    if (photoThread) {
        threadJoin(photoThread, U64_MAX);
        threadFree(photoThread);
        photoThread = NULL;
    }
}

// Give frames to worker 
static void startPhoto(const Settings *s, const u16 *left, const u16 *right)
{
    if (photoState == 1) return;   // still saving the previous photo
    waitPhotoThread();

    int w = (int)camW, h = (int)camH;
    size_t bytes = (size_t)w * h * 2;
    job.mode = s->mode; job.w = w; job.h = h; job.png = s->png;
    job.xf = rightXf; job.outW = (int)canvasX1; job.feather = 24.0f * camW / 640.0f;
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

    // Runs on Core2 on N3DS in theory, on O3DS I'll probably move parts of the camera to Core1
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    if (prio < 0x3F) prio++;
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    if (n3ds) photoThread = threadCreate(photoWorker, NULL, 64 * 1024, prio, 2, false);
    if (!photoThread) photoThread = threadCreate(photoWorker, NULL, 64 * 1024, prio, -2, false);
    if (!photoThread) photoWorker(NULL);   // last resort: save right here
}

// indicators if saving actually worked.
static void printPhotoStatus(void)
{
    int st = photoState;
    if (st == photoShown) return;
    photoShown = st;
    char msg[48] = "";
    if (st == 1)      snprintf(msg, sizeof msg, " Photo: saving...");
    else if (st == 2) snprintf(msg, sizeof msg, " Photo: saved POL_%04d", job.num);
    else if (st == 3) snprintf(msg, sizeof msg, " Photo: save failed");
    printf("\x1b[29;1H%-39s", msg);
}

// Gallery
// Good fuck I really should make this seperate files
#define MAX_PHOTOS 1000

static char **galFiles = NULL;   
static int galCount = 0, galIdx = 0;
static int vImgW = 0, vImgH = 0; 
static int galOrigW = 0, galOrigH = 0, galShrink = 1;
static long galBytes = 0;
static char galErr[40] = "";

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
static void galleryFree(void)
{
    for (int i = 0; i < galCount; i++) free(galFiles[i]);
    free(galFiles);
    galFiles = NULL;
    galCount = 0;
}

// Look at what is actually in gallery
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
static void uploadPicture(const u8 *rgb, int w, int h)
{
    int f = 1;
    while ((w / f) > TEX_W || (h / f) > TEX_H) f++;
    int ow = w / f, oh = h / f;

    for (int y = 0; y < oh; y++)
        for (int x = 0; x < ow; x++) {
            u32 r = 0, g = 0, b = 0;
            for (int j = 0; j < f; j++) {
                const u8 *src = rgb + ((size_t)(y * f + j) * w + x * f) * 3;
                for (int i = 0; i < f; i++) { r += src[0]; g += src[1]; b += src[2]; src += 3; }
            }
            u32 n = (u32)(f * f);
            r /= n; g /= n; b /= n;
            staging[y * TEX_W + x] = (u16)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        }
    GSPGPU_FlushDataCache(staging, TEX_W * TEX_H * 2);
    C3D_SyncDisplayTransfer((u32 *)staging, GX_BUFFER_DIM(TEX_W, TEX_H), (u32 *)tex[0][0].data, GX_BUFFER_DIM(TEX_W, TEX_H), TEXTURE_TRANSFER_FLAGS);
    vImgW = ow; 
    vImgH = oh; 
    galShrink = f;
}

static void drawGalleryInfo(void)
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
            printf(" %d x %d   %ld KB\n", galOrigW, galOrigH, (galBytes + 1023) / 1024);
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
    uploadPicture(rgb, w, h);
    stbi_image_free(rgb);
}

// Draw image to be viewed
static void drawGallery(const Settings *s)
{
    C3D_RenderTargetClear(target, C3D_CLEAR_ALL, 0x000000FF, 0);
    C3D_FrameDrawOn(target);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, uLocProjection, &projection);
    if (vImgW <= 0 || vImgH <= 0) return;

    float px = s->wide ? 2.0f : 1.0f;
    float physW, physH;
    if (vImgW * 240 >= vImgH * 400) { physW = 400.0f; physH = 400.0f * vImgH / vImgW; }
    else  { physH = 240.0f; physW = 240.0f * vImgW / vImgH; }
    float w = physW * px, h = physH;
    float x = (400.0f * px - w) / 2.0f, y = (TOP_H - h) / 2.0f;
    float u1 = (float)vImgW / TEX_W, v1 = texV((float)vImgH);

    useTexture(true);
    C3D_TexBind(0, &tex[0][0]);
    C3D_ImmDrawBegin(GPU_TRIANGLE_STRIP);
    vtx(x, y, 0.0f, 0.0f, 0xFFFFFF, 1.0f);
    vtx(x, y + h, 0.0f, v1, 0xFFFFFF, 1.0f);
    vtx(x + w, y, u1, 0.0f, 0xFFFFFF, 1.0f);
    vtx(x + w, y + h, u1, v1, 0xFFFFFF, 1.0f);
    C3D_ImmDrawEnd();
}


static void enterGallery(void)
{
    // Wait in case a picture is still being saved as we are entering.
    waitPhotoThread();   
    cancelReceive();
    CAMU_StopCapture(PORT_BOTH);
    CAMU_Activate(SELECT_NONE);
    galleryScan();
    galIdx = galCount > 0 ? galCount - 1 : 0;
    drawGalleryInfo();
    galleryLoad(galIdx);
    drawGalleryInfo();
}





//Repeat the word
//The name of the sound
// Menu shit
static void valueText(const Settings *s, int item, char *out, size_t n)
{
    switch (item) 
    {
    case M_MODE: snprintf(out, n, "%s", MODE_NAMES[s->mode]); break;
    case M_CAM:  snprintf(out, n, "%s", isDual(s) ? "Outer 1 + 2" : CAMS[s->cam].name); break;
    case M_SIZE:  snprintf(out, n, "%s", SIZES[s->size].name); break;
    case M_WIDE:  snprintf(out, n, "%s", s->wide ? "800px (wide)" : "400px");

    if (!canWide) snprintf(out, n, "400px (Unavailable on 2DS)");
    break;

    case M_AE:  snprintf(out, n, "%s", s->autoExp ? "On" : "Off"); break;
    case M_EXP:  snprintf(out, n, "%+d", s->exposure); break;
    case M_WB:  snprintf(out, n, "%s", WBS[s->wb].name); break;
    case M_RATE:  snprintf(out, n, "%s", RATES[s->rate].name); break;
    case M_NOISE:  snprintf(out, n, "%s", s->noise ? "On" : "Off"); break;
    case M_DIST:  snprintf(out, n, "%s", autoOn ? "Auto (A)" : DISTS[s->dist].name); break;
    case M_FINEX: snprintf(out, n, "%+d px", s->fineX); break;
    case M_CAL:   snprintf(out, n, "%s", calOk ? CAL_NAMES[s->calMode] : "No data"); break;
    case M_SWAP:  snprintf(out, n, "%s", s->swapLR ? "Outer 2" : "Outer 1"); break;
    case M_FMT:   snprintf(out, n, "%s", s->png ? "PNG (lossless, slow)" : "JPG"); break;
    case M_SHUTTER:   snprintf(out, n, "%s", s->shutter ? "On" : "Off"); break;
    case M_SHOTALIGN: snprintf(out, n, "%s", s->alignOnShot ? "On (Dual mode)" : "Off"); break;

    }
}

static void printDualInfo(const Settings *s)
{
   char line[48];
    snprintf(line, sizeof line, " Base %.0fmm f %.0fpx shift %.0fpx +%.1f%%", baselineMm, focalPx(), currentShift(s), s->mode == MODE_DUAL ? extPct : 0.0f);
    printf("\x1b[21;1H%-39s", line);
    printf("\x1b[22;1H%-39s", alignMsg);

}

// display calibration data
static void drawCalibration(void)
{
    consoleClear();
    printf("\x1b[1;1H Stereo calibration (raw)\n\n");
    if (!calOk) { printf(" Not available on this console.\n"); }
    else {
        printf(" validRotXY     %u\n",   cal.isValidRotationXY);
        printf(" scale          %.5f\n", cal.scale);
        printf(" rotationZ      %.4f\n", cal.rotationZ);
        printf(" translationX   %.3f\n", cal.translationX);
        printf(" translationY   %.3f\n", cal.translationY);
        printf(" rotationX      %.4f\n", cal.rotationX);
        printf(" rotationY      %.4f\n", cal.rotationY);
        printf(" angleOfViewR   %.3f\n", cal.angleOfViewRight);
        printf(" angleOfViewL   %.3f\n", cal.angleOfViewLeft);
        printf(" distToChart    %.3f\n", cal.distanceToChart);
        printf(" distCameras    %.3f\n", cal.distanceCameras);
        printf(" image size     %d x %d\n", cal.imageWidth, cal.imageHeight);
    }
    printf("\n SELECT: back to menu\n");
}



//It resonates in your house
// Draw the actual menu
static void drawMenu(const Settings *s, int sel)
{
    consoleClear();
    printf("\x1b[1;1H Polaris-3DS  -  \x1b[33m%s\x1b[0m\n\n", MODE_NAMES[s->mode]);
    for (int i = 0; i < M_COUNT; i++) {
        char v[40];
        valueText(s, i, v, sizeof v);
        printf("%s %-14s %s\x1b[0m\n", i == sel ? "\x1b[36m>" : " ", MENU_LABELS[i], v);
    }
    printf(" D-Pad: menu  Y: camera  X: 400/800px\n");
    printf(" A:align L/R:photo B:gallery SEL:cal ST:quit\n");
    printDualInfo(s);
    photoShown = -1; 

}

//After the song, time for applause
// True if streams need a restart
static bool changeSetting(Settings *s, int item, int dir)
{
    switch (item) {
    case M_MODE:  s->mode = wrap(s->mode + dir, NUM_MODES);
    computeLayout(s);
    return true;
    case M_CAM:   s->cam  = wrap(s->cam + dir, NUM_CAMS);
    s->mode = MODE_SINGLE;   
    computeLayout(s);
    return true;
    case M_SIZE:  s->size = wrap(s->size + dir, NUM_SIZES);
    computeLayout(s);
    return true;
    case M_RATE:  s->rate = wrap(s->rate + dir, NUM_RATES);
    return true;
    case M_WIDE:
        if (!canWide) return false;
        s->wide = !s->wide;
        gfxSetWide(s->wide);
        createTarget(s->wide);   // Make sure render targets fit the given mode
        computeLayout(s);
        return false;
    // Do not restart in dual mode

    case M_DIST:  if (autoOn) autoOn = false;   // Settings a distance disables auto
                  else s->dist = wrap(s->dist + dir, NUM_DISTS);
                  computeLayout(s); return false;
    case M_FINEX: s->fineX += dir * 2;
                  if (s->fineX < -100) s->fineX = -100;
                  if (s->fineX >  100) s->fineX =  100;
                  computeLayout(s); return false;
    case M_CAL:   s->calMode = wrap(s->calMode + dir, 3); computeLayout(s); return false;
    case M_SWAP:  s->swapLR = !s->swapLR; return false;
    case M_FMT:   s->png = !s->png; return false;
    case M_SHUTTER:   s->shutter = !s->shutter; return false;
    case M_SHOTALIGN: s->alignOnShot = !s->alignOnShot; return false;

    case M_AE:    s->autoExp = !s->autoExp; break;
    case M_EXP:   s->exposure += dir;
                  if (s->exposure < -5) s->exposure = -5;
                  if (s->exposure >  5) s->exposure =  5;
                  break;
    case M_WB:    s->wb = wrap(s->wb + dir, NUM_WBS); break;
    case M_NOISE: s->noise = !s->noise; break;
    }
    applyImageSettings(s);
    return false;
}


//We build you until nothing remains
//The egg cracks and the truth will emerge out of you
// Performance monitor
static void printStats(int fps, double cpuBusy, double cpuMs, double gpuBusy, double gpuMs, float cmdBuf)
{
    // Used/allocated SYSTEM
    s64 appUsed = osGetMemRegionUsed(MEMREGION_APPLICATION);
    s64 appSize = osGetMemRegionSize(MEMREGION_APPLICATION);
    // Linear
    unsigned long linFree  = (unsigned long)linearSpaceFree();
    // Vram
    unsigned long vramFree = (unsigned long)vramSpaceFree(); 
    struct mallinfo mi = mallinfo();
 
    printf("\x1b[23;1H Display: %2d fps  CPU/frame: %5.2f ms \n", fps, cpuMs);
    printf(" CPU (app core): %5.1f%%               \n", cpuBusy < 0 ? 0 : cpuBusy);
    printf(" GPU: %5.1f%%  %5.2f ms  cmdbuf %3.0f%%  \n", gpuBusy, gpuMs, cmdBuf * 100.0f);
    printf(" VRAM: %4lu / 6144 KB used           \n", (6144UL * 1024 - vramFree) / 1024);
    printf(" RAM:  %5lld / %5lld KB used         \n",
           (long long)(appUsed / 1024), (long long)(appSize / 1024));
    printf(" Linear free: %5lu KB  malloc: %4lu KB\n",
           linFree / 1024, (unsigned long)mi.uordblks / 1024);
}


//You are home
//You remind us of home
// main

int main(void)
{
    // Run with 804+L2 on N3DS
    osSetSpeedupEnable(true);
    gfxInit(GSP_BGR8_OES, GSP_RGB565_OES, false);
    consoleInit(GFX_BOTTOM, NULL);

    // Check if we are on 2DS to disable 800px
    // 800px only really works on every other model because of the way the displays work
    // Why N2DSXL has 800px is anyones guess, but my theory is that nintendo reused N3DSXL displays
    // 2DS uses one large display which only has 400 pixels, so unless you can ask physics to very nicely fuck off, it wont happen
    cfguInit();
    u8 model = 0;
    CFGU_GetSystemModel(&model);
    cfguExit();
    canWide = (model != CFG_MODEL_2DS);

     Settings s = { .mode = MODE_SINGLE, .cam = 0, .size = 0, .rate = 0, .wb = 0, .exposure = 0,
                .dist = 2, .fineX = 0, .calMode = 1,
                .wide = canWide, .autoExp = true, .noise = true, .swapLR = true, .png = false,
                .shutter = false, .alignOnShot = true };

    gfxSetWide(s.wide);
    gpuInit(s.wide);

    if (R_FAILED(camInit())) {
        printf("camInit failed. Press START.\n");
        while (aptMainLoop()) {
            hidScanInput();
            if (hidKeysDown() & KEY_START) break;
            gspWaitForVBlank();
        }
        gpuExit();
        gfxExit();
        return 0;
    }

    loadCalibration();
 
    for (int p = 0; p < 2; p++)
        for (int b = 0; b < 2; b++)
            bufs[p][b] = linearAlloc(MAX_CAM_W * MAX_CAM_H * 2);
    CAMU_GetBufferErrorInterruptEvent(&errEvent[0], PORT_CAM1);
    CAMU_GetBufferErrorInterruptEvent(&errEvent[1], PORT_CAM2);

    computeLayout(&s);
    restartStream(&s);
 
    int menuSel = 0;
    bool showCal = false;
    bool alignPending = false;
    bool photoPending = false;
    bool gallery = false;
    drawMenu(&s, menuSel);
 
    int frames = 0, timeouts = 0;
    u64 lastFps = osGetTime();
    u64 lastTick = svcGetSystemTick();
    u64 idleTicks = 0, workTicks = 0;
    double gpuMsTotal = 0.0;


    while (aptMainLoop()) {
        //
        hidScanInput();
        u32 kDown = hidKeysDown();
        if (kDown & KEY_START) break;

        if (kDown & KEY_B) {
            gallery = !gallery;
            if (gallery) {
                showCal = false; alignPending = false; photoPending = false;
                enterGallery();
            } else {
                // Restart cameras
                restartStream(&s);   
                drawMenu(&s, menuSel);
            }
        }
        if (gallery) {
            int step = 0;
            if (kDown & (KEY_DRIGHT | KEY_R)) step = +1;
            if (kDown & (KEY_DLEFT  | KEY_L)) step = -1;
            if (step && galCount > 0) {
                galIdx = wrap(galIdx + step, galCount);
                drawGalleryInfo();
                galleryLoad(galIdx);
                drawGalleryInfo();
            }
            if (kDown & KEY_X) changeSetting(&s, M_WIDE, +1);   
            C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
            drawGallery(&s);
            C3D_FrameEnd(0);
            continue;
        }

 
        bool redraw = false, restart = false;
        if (kDown & KEY_SELECT) { showCal = !showCal; redraw = true; }
        if (!showCal){
        if (kDown & KEY_DUP)    { menuSel = wrap(menuSel - 1, M_COUNT); redraw = true; }
        if (kDown & KEY_DDOWN)  { menuSel = wrap(menuSel + 1, M_COUNT); redraw = true; }
        if (kDown & KEY_DLEFT)  { restart |= changeSetting(&s, menuSel, -1); redraw = true; }
        if (kDown & KEY_DRIGHT) { restart |= changeSetting(&s, menuSel, +1); redraw = true; }
        if (kDown & KEY_Y)      { restart |= changeSetting(&s, M_CAM, +1);   redraw = true; }
        if (kDown & KEY_X)      { restart |= changeSetting(&s, M_WIDE, +1);  redraw = true; }
        if (kDown & KEY_A)  {if (isDual(&s)) { alignPending = true; snprintf(alignMsg, sizeof alignMsg, " Auto align: measuring..."); }
            else snprintf(alignMsg, sizeof alignMsg, " Auto align needs a Dual mode");
            redraw = true;
        }
        if (kDown & (KEY_L | KEY_R)) photoPending = true;
        }
        if (restart) restartStream(&s);
        if (redraw)  { if (showCal) drawCalibration(); else drawMenu(&s, menuSel); }


        // wait for a frame or a buffer error on whichever ports are running
        Handle wait[4];
        int kind[4], port[4], n = 0;   // 0 if error, 1 otherwise
        if (isDual(&s)) {
            for (int p = 0; p < 2; p++) { wait[n] = errEvent[p]; kind[n] = 0; port[n] = p; n++; }
            for (int p = 0; p < 2; p++) { wait[n] = camRecv[p]; kind[n] = 1; port[n] = p; n++; }
        } else {
            int p = singlePort(&s);
            wait[n] = errEvent[p]; kind[n] = 0; port[n] = p; n++;
            wait[n] = camRecv[p]; kind[n] = 1; port[n] = p; n++;
        }
        s32 which = -1;
        u64 w0 = svcGetSystemTick();
        Result r = svcWaitSynchronizationN(&which, wait, n, false, 300000000ULL);
        idleTicks += svcGetSystemTick() - w0;



        // timeouts only restart if nothing responds at all
        // Reject out of range values
        if (r != 0 || which < 0 || which >= n) {                      
            if (++timeouts > 3) {          
                restartStream(&s);
                timeouts = 0;
            }
            continue;
        }
        timeouts = 0;
 
        // buffer errors force a restart/recalibration
        if (kind[which] == 0) {                
            svcClearEvent(errEvent[port[which]]);
            recoverPort(&s, port[which]);

            continue;
        }
   
        // Once a frame gets here, load into another buffer
        int p = port[which];
        svcCloseHandle(camRecv[p]);
        camRecv[p] = 0;
        readyIdx[p] = camRecvIdx[p];
        fresh[p] = true;
        armReceive(&s, p, readyIdx[p] ^ 1);
 
        // Wait for another frame in dual mode
        if (isDual(&s) ? !(fresh[0] && fresh[1]) : !fresh[p]) continue;
        fresh[0] = fresh[1] = false;

        // auto align on new frames
        if (alignPending && isDual(&s)) {
            int l = s.swapLR ? 1 : 0;
            runAutoAlign(&s, bufs[l][readyIdx[l]], bufs[l ^ 1][readyIdx[l ^ 1]]);
            alignPending = false;
            computeLayout(&s);
            if (!showCal) drawMenu(&s, menuSel);
        }

        // Pending photos to save
        if (photoPending) {
            photoPending = false;
            if (isDual(&s)) {
                int l = s.swapLR ? 1 : 0;
                    if (s.mode == MODE_DUAL && s.alignOnShot && photoState != 1) {
                        runAutoAlign(&s, bufs[l][readyIdx[l]], bufs[l ^ 1][readyIdx[l ^ 1]]);
                        computeLayout(&s);
                    if (!showCal) drawMenu(&s, menuSel);
                }
                startPhoto(&s, bufs[l][readyIdx[l]], bufs[l ^ 1][readyIdx[l ^ 1]]);
            } else {
                startPhoto(&s, bufs[p][readyIdx[p]], NULL);
            }
        }
        printPhotoStatus();



 
        u64 t0 = svcGetSystemTick();
        texSet ^= 1;   // write whatever texture is not in use
        if (isDual(&s)) {
            int l = s.swapLR ? 1 : 0;   // Set which camera is Left
            uploadFrame(bufs[l][readyIdx[l]],         &tex[texSet][0]);
            uploadFrame(bufs[l ^ 1][readyIdx[l ^ 1]], &tex[texSet][1]);
        } else {
            uploadFrame(bufs[p][readyIdx[p]], &tex[texSet][0]);
        }
 
        u64 f0 = svcGetSystemTick();
        C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
        u64 f1 = svcGetSystemTick();
        renderFrame(&s);
        C3D_FrameEnd(0);
        u64 t1 = svcGetSystemTick();
 
        idleTicks += f1 - f0;
        workTicks += (t1 - t0) - (f1 - f0);
        gpuMsTotal += C3D_GetDrawingTime();


        //Fps counter
        frames++;
        u64 now = osGetTime();
        if (now - lastFps >= 1000) {
            u64 tick = svcGetSystemTick();
            double elapsedTicks = (double)(tick - lastTick);
            double elapsedMs = (double)(now - lastFps);
            int fps = (int)(frames * 1000 / (now - lastFps));
            printStats(fps,
                       100.0 * (1.0 - (double)idleTicks / elapsedTicks),
                       frames ? (double)workTicks / CPU_TICKS_PER_MSEC / frames : 0.0,
                       100.0 * gpuMsTotal / elapsedMs,
                       frames ? gpuMsTotal / frames : 0.0,
                       C3D_GetCmdBufUsage());
            frames = 0;
            lastFps = now;
            lastTick = tick;
            idleTicks = workTicks = 0;
            gpuMsTotal = 0.0;

        }
    }

    waitPhotoThread();
    galleryFree();
    cancelReceive();
    CAMU_StopCapture(PORT_BOTH);
    CAMU_Activate(SELECT_NONE);
    svcCloseHandle(errEvent[0]);
    svcCloseHandle(errEvent[1]);
    camExit();
    for (int p = 0; p < 2; p++)
        for (int b = 0; b < 2; b++)
            linearFree(bufs[p][b]);
    gpuExit();
    gfxExit();
    return 0;
}