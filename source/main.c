// Man homebrew kind of fucking stinks now but we ball
// Welcome to I have ADHD and can't care, have a 3DS camera app that I can't test
// I need money man, but the only odd one out is the 2DS which I need a camera for so...
// And a N3DS regular but fuck it we ball.

#include <3ds.h>
#include <citro3d.h>
#include "settings.h"
#include "photo.h"
#include "autoalign.h"
#include "gallery.h"
#include "render.h"
#include "stack.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <math.h>
#include <sys/stat.h>
#include "vshader_shbin.h"

//Fair warning
//This ones going to be weirder than usual
//Can't be helped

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


//You are a worm through time


//The thunder song distorts you

//Happiness comes

//White pears but yellow and red in the eye

//THrough a mirror, inverted is made right

static bool canWide = true;
static bool can3D = true;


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
// Stereo 3D
static C3D_RenderTarget *targetR = NULL; 
static bool stereoOn = false;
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

// Hey man can we just set a flag or smth
// yeah here
// deth
static bool isWideNow(void)
{
    return screenW > 400.0f;
}

// switch the display into 3D <--> 800px
static void setStereo(bool on, bool wide)
{
    if (on && !can3D) on = false;
    if (on) 
    {
        if (stereoOn) return;
        gfxSetWide(false);
        createTarget(false);
        gfxSet3D(true);
        targetR = C3D_RenderTargetCreate(TOP_H, 400, GPU_RB_RGBA8, -1);
        C3D_RenderTargetSetOutput(targetR, GFX_TOP, GFX_RIGHT, DISPLAY_TRANSFER_FLAGS);
        stereoOn = true;
    }   else {
        if (!stereoOn && isWideNow() == (wide && canWide)) return ;
            if (stereoOn) {
                C3D_RenderTargetDelete(targetR);
                targetR = NULL;
                gfxSet3D(false);
                stereoOn = false;
            }
            gfxSetWide(wide && canWide);
            createTarget(wide && canWide);
    }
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
    if (targetR) C3D_RenderTargetDelete(targetR);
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

// Values come from autoalign file
static bool autoOn = false;
// Shift/offset at 640x480
static float autoDx640 = 0.0f;
static float autoDy640 = 0.0f;
static char alignMsg[48] = "";


// Horizontal shift
static float currentShift(const Settings *s)
{
    float base = autoOn ? autoDx640 * camW / 640.0f : parallaxPx(DISTS[s->dist].mm);
    return base + (float)s->fineX;
}

static void doAutoAlign(Settings *s, const u16 *left, const u16 *right)
{
    AlignResult r = runAutoAlign(left, right, (int)camW, (int)camH, focalPx(), baselineMm);
    snprintf(alignMsg, sizeof alignMsg, "%s", r.msg);
    if (!r.ok) return;
    autoDx640 = r.dx * 640.0f / camW;
    autoDy640 = r.dy * 640.0f / camW;
    autoOn = true;
    s->fineX = 0;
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
    } else if (s->mode == MODE_3D) {
        // Properly shift and display image
        float xTL, xBL, xTR, xBR, yTmp;
        applyXf(&rightXf, 0.0f, 0.0f, &xTL, &yTmp);
        applyXf(&rightXf, 0.0f, camH, &xBL, &yTmp);
        applyXf(&rightXf, camW, 0.0f, &xTR, &yTmp);
        applyXf(&rightXf, camW, camH, &xBR, &yTmp);
        float l = fmaxf(xTL, xBL), r = fminf(xTR, xBR);
        if (l > 0.0f) canvasX0 = ceilf(l);
        if (r < camW) canvasX1 = floorf(r);
        if (canvasX1 - canvasX0 < 16.0f) { canvasX0 = 0.0f; canvasX1 = camW;}
    }
    float cw = canvasX1 - canvasX0, ch = camH;
    extPct = (cw - camW) / camW * 100.0f;

    // Allow for displaying in both modes without fuckery
    float px = isWideNow() ? 2.0f : 1.0f;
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
static void renderView(const Settings *s, C3D_RenderTarget * t, int eye)
{
    //get/clear render targets
    C3D_RenderTargetClear(t, C3D_CLEAR_ALL, 0x000000FF, 0);
    C3D_FrameDrawOn(t);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, uLocProjection, &projection);
 
    useTexture(true);
    
    // if 3D is enabled then use both cameras to align.
    if (eye == 1) 
    {
        C3D_TexBind(0, &tex[texSet][1]);
        imageStrip(&rightXf, 0.0f, camW, 1.0f, 1.0f);
    } else {
        // Use the left camera as a reference
        C3D_TexBind(0, &tex[texSet][0]);
        imageStrip(&IDENTITY, 0.0f, camW, 1.0f, 1.0f);
    }

    if (eye >= 0)
    {
        // las voces
        // It gets better
    } else if  (s->mode == MODE_ALIGN) {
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
    float px = isWideNow() ? 2.0f : 1.0f;
    for (int k = 0; k < NUM_CAMS; k++) {
        bool lit = isDual(s) ? (CAMS[k].select != SELECT_IN1) : (k == s->cam);
        u32 c = lit ? CAMS[k].color : 0x283228;
        quad((6 + k * 15) * px, 6.0f, 12.0f * px, 12.0f, c);
    }
}

static void renderFrame(const Settings *s)
{
    // get 3D slider states
    if (s->mode == MODE_3D && stereoOn)
    {
        bool depth = osGet3DSliderState() > 0.0f;
        renderView(s, target, 0);
        renderView(s, targetR, depth ? 1 : 0);
    } else {
        renderView(s, target, -1);
    }
}

// upload gallery data
void renderUploadPicture(const u16 *pic, int w, int h, int eye)
{
    for (int y = 0; y < h; y++)
        memcpy(staging + y * TEX_W, pic + y * w, (size_t)w * 2);
    GSPGPU_FlushDataCache(staging, TEX_W * TEX_H * 2);
    C3D_SyncDisplayTransfer((u32 *)staging, GX_BUFFER_DIM(TEX_W, TEX_H), (u32 *)tex[0][eye ? 1 : 0].data, GX_BUFFER_DIM(TEX_W, TEX_H), TEXTURE_TRANSFER_FLAGS);
}



// Draw image to be viewed
static void drawGallery(C3D_RenderTarget *t, int eye)
{
    C3D_RenderTargetClear(t, C3D_CLEAR_ALL, 0x000000FF, 0);
    C3D_FrameDrawOn(t);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, uLocProjection, &projection);
    int vImgW, vImgH;
    if (!galleryPictureSize(&vImgW, &vImgH)) return;

    float px = isWideNow() ? 2.0f : 1.0f;
    float physW, physH;
    if (vImgW * 240 >= vImgH * 400) { physW = 400.0f; physH = 400.0f * vImgH / vImgW; }
    else  { physH = 240.0f; physW = 240.0f * vImgW / vImgH; }
    float w = physW * px, h = physH;
    float x = (400.0f * px - w) / 2.0f, y = (TOP_H - h) / 2.0f;
    float u1 = (float)vImgW / TEX_W, v1 = texV((float)vImgH);

    useTexture(true);
    C3D_TexBind(0, &tex[0][eye ? 1 : 0]);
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
    galleryOpen();
}





//Repeat the word
//The name of the sound
// Menu shit
static void valueText(const Settings *s, int item, char *out, size_t n)
{
    switch (item) 
    {
    case M_MODE: snprintf(out, n, "%s%s", MODE_NAMES[s->mode], s->mode == MODE_3D && !can3D ? " (2DS)" : ""); break;
    case M_CAM:  snprintf(out, n, "%s", isDual(s) ? "Outer 1 + 2" : CAMS[s->cam].name); break;
    case M_SIZE:  snprintf(out, n, "%s", SIZES[s->size].name); break;
    case M_WIDE:  snprintf(out, n, "%s", s->mode == MODE_3D ? "400px (3D)" : s->wide ? "800px (wide)" : "400px");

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
    case M_STACK: snprintf(out, n, "%s%s", STACKS[s->stack].name, !s->stack ? "" : s->mode == MODE_DUAL ? " (2 cams)" : s->mode == MODE_SINGLE ? "" : " (n/a)"); break;


    }
}

static void printDualInfo(const Settings *s)
{
    char line[48];
    snprintf(line, sizeof line, " Base %.0fmm f %.0fpx shift %.0fpx +%.1f%%", baselineMm, focalPx(), currentShift(s), s->mode == MODE_DUAL ? extPct : 0.0f);
    printf("\x1b[22;1H%-39s", line);
    printf("\x1b[23;1H%-39s", alignMsg);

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
    printf(" A:align L/R:photo B:gallery SEL:cal\n");
    printDualInfo(s);
    photoRedrawStatus(); 

}

//After the song, time for applause
// True if streams need a restart
static bool changeSetting(Settings *s, int item, int dir)
{
    switch (item) {
    case M_MODE:  s->mode = wrap(s->mode + dir, NUM_MODES);
    if (s->mode == MODE_3D && !can3D) s->mode = wrap(s->mode + dir, NUM_MODES);
    setStereo(s->mode == MODE_3D, s->wide);
    computeLayout(s);
    return true;
    case M_CAM:   s->cam  = wrap(s->cam + dir, NUM_CAMS);
    s->mode = MODE_SINGLE;   
    setStereo(false, s->wide);
    computeLayout(s);
    return true;
    case M_SIZE:  s->size = wrap(s->size + dir, NUM_SIZES);
    computeLayout(s);
    return true;
    case M_RATE:  s->rate = wrap(s->rate + dir, NUM_RATES);
    return true;
    case M_WIDE:
        if (!canWide || stereoOn) return false;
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
    case M_STACK: s->stack = wrap(s->stack + dir, NUM_STACKS); return false;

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
 
    printf("\x1b[24;1H Display: %2d fps  CPU/frame: %5.2f ms \n", fps, cpuMs);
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
    can3D = (model != CFG_MODEL_2DS && model != CFG_MODEL_N2DSXL);

     Settings s = { .mode = MODE_SINGLE, .cam = 0, .size = 0, .rate = 0, .wb = 0, .exposure = 0,
                .dist = 2, .fineX = 0, .calMode = 1,
                .wide = canWide, .autoExp = true, .noise = true, .swapLR = true, .png = false,
                .shutter = false, .alignOnShot = true, .stack = 0 };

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
    bool stacking = false;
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
            if (stacking) {
                stackAbort();
                stacking = false;
                applyImageSettings(&s);
            }
            gallery = !gallery;
            if (gallery) {
                showCal = false; alignPending = false; photoPending = false;
                enterGallery();
            } else {
                // Restart cameras
                setStereo(s.mode == MODE_3D, s.wide);
                computeLayout(&s);
                restartStream(&s);   
                drawMenu(&s, menuSel);
            }
        }
        if (gallery) {
            int step = 0;
            if (kDown & (KEY_DRIGHT | KEY_R)) step = +1;
            if (kDown & (KEY_DLEFT  | KEY_L)) step = -1;
            if (step) galleryStep(step);
            if (kDown & KEY_X) changeSetting(&s, M_WIDE, +1);   
            setStereo(galleryIsStereo(), s.wide);
            C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
            drawGallery(target, 0);
            if (stereoOn) drawGallery(targetR, osGet3DSliderState() > 0.0f ? 1 : 0);
            C3D_FrameEnd(0);
            continue;
        }

 
        bool redraw = false, restart = false;
        if (kDown & KEY_SELECT) { showCal = !showCal; redraw = true; }
        if (!showCal && !stacking){
        if (kDown & KEY_DUP)    { menuSel = wrap(menuSel - 1, M_COUNT); redraw = true; }
        if (kDown & KEY_DDOWN)  { menuSel = wrap(menuSel + 1, M_COUNT); redraw = true; }
        if (kDown & KEY_DLEFT)  { restart |= changeSetting(&s, menuSel, -1); redraw = true; }
        if (kDown & KEY_DRIGHT) { restart |= changeSetting(&s, menuSel, +1); redraw = true; }
        if (kDown & KEY_Y)      { restart |= changeSetting(&s, M_CAM, +1);   redraw = true; }
        if (kDown & KEY_X)      { restart |= changeSetting(&s, M_WIDE, +1);  redraw = true; }
        if (kDown & KEY_A)  {if (isDual(&s)) { alignPending = true; snprintf(alignMsg, sizeof alignMsg, " Auto align: measuring..."); }
            else snprintf(alignMsg, sizeof alignMsg, " Auto align requires Dual mode");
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
                if (stacking) { stackAbort(); stacking = false; applyImageSettings(&s); }      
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
            doAutoAlign(&s, bufs[l][readyIdx[l]], bufs[l ^ 1][readyIdx[l ^ 1]]);
            alignPending = false;
            computeLayout(&s);
            if (!showCal) drawMenu(&s, menuSel);
        }

        // Pending photos to save
        if (photoPending) {
            photoPending = false;
            if (STACKS[s.stack].frames > 0 && (s.mode == MODE_SINGLE || s.mode == MODE_DUAL)) {
                // low light
                if (!stacking && !photoBusy()) {
                    if (stackBegin((int)camW, (int)camH, STACKS[s.stack].frames)) {
                        stacking = true;
                        // lock exposure and WB 
                        CAMU_SetAutoExposure(activeSelect(&s), false);
                        CAMU_SetAutoWhiteBalance(activeSelect(&s), false);
                        if (s.shutter) CAMU_PlayShutterSound(SHUTTER_SOUND_TYPE_MOVIE);
                    } else {
                        snprintf(alignMsg, sizeof alignMsg, " Low light: out of memory");
                        printf("\x1b[23;1H%-39s", alignMsg);
                    }
                }
            } else if (isDual(&s)) {
                int l = s.swapLR ? 1 : 0;
                    if ((s.mode == MODE_DUAL || s.mode == MODE_3D) && s.alignOnShot && !photoBusy()) {
                        doAutoAlign(&s, bufs[l][readyIdx[l]], bufs[l ^ 1][readyIdx[l ^ 1]]);
                        computeLayout(&s);
                    if (!showCal) drawMenu(&s, menuSel);
                }
                startPhoto(&s, bufs[l][readyIdx[l]], bufs[l ^ 1][readyIdx[l ^ 1]], (int)camW, (int)camH, &rightXf,(int)canvasX0, (int)canvasX1);
            } else {
                startPhoto(&s, bufs[p][readyIdx[p]], NULL, (int)camW, (int)camH, &rightXf, (int)canvasX0, (int)canvasX1);
            }
        }

        if (stacking) {
            bool done;
            if (isDual(&s)) {
                int l = s.swapLR ? 1 : 0;
                done = stackAdd(bufs[l][readyIdx[l]]);
                if (!done) done = stackAdd(bufs[l ^ 1][readyIdx[l ^ 1]]);
            } else {
                done = stackAdd(bufs[p][readyIdx[p]]);
            }
            if (done) {
                int added = stackCount(), skippedN = stackSkipped();
                int w, h;
                float gain = 1.0f;
                u8 *rgb = stackFinish(&w, &h, STACKS[s.stack].boost, &gain);
                stacking = false;
                applyImageSettings(&s);   
                if (s.shutter) CAMU_PlayShutterSound(SHUTTER_SOUND_TYPE_MOVIE_END);
                if (rgb) startPhotoRGB(&s, rgb, w, h);
                snprintf(alignMsg, sizeof alignMsg, " Low light: %d stacked %d skip x%.1f", added, skippedN, gain);
            } else {
                snprintf(alignMsg, sizeof alignMsg, " Stacking %d/%d (skipped %d)...", stackCount(), STACKS[s.stack].frames, stackSkipped());
            }
            printf("\x1b[23;1H%-39s", alignMsg);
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

    stackAbort();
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