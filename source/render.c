// What the fuck is a mesh shader I just got home
// anyways, this handles rendering, shocker I know

#include <3ds.h>
#include <citro3d.h>
#include <citro2d.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "settings.h"
#include "layout.h"
#include "render.h"
#include "vshader_shbin.h"
#include "previewfx.h"
#include "framerec.h"
#include "monfont.h"
#include "campump.h"

static bool canWide = true;
static bool can3D = true;

// Render targets, RGBA8 to RGB8 for top display
#define DISPLAY_TRANSFER_FLAGS \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) | \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) | \
     GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

 #define BOTTOM_TRANSFER_FLAGS \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) | \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) | \
     GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))


// Transfer RGB565 camera data to a texture
#define TEXTURE_TRANSFER_FLAGS \
    (GX_TRANSFER_FLIP_VERT(1) | GX_TRANSFER_OUT_TILED(1) | GX_TRANSFER_RAW_COPY(0) | \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB565) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) | \
     GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

// Rendering parameters   
static DVLB_s *vshDvlb;
static shaderProgram_s program;
static int uLocProjection;
static C3D_Mtx projection;
static C3D_RenderTarget *target = NULL;
// Stereo 3D
static C3D_RenderTarget *targetR = NULL; 
static bool stereoOn = false;
// Wait for textures to be done as to not overwrite currently drawn frames
static C3D_Tex tex[2]; // [eye]
static C3D_Tex vtex[2];         // same for the cameras, in VRAM
static bool camVram = false, camTried = false;
static bool stageDirty = false;
static const u16 *staged = NULL;   // cam frame that is tiled in camStaging right now
static u32 camSize[2];          // picture in the camera texture, w << 16 | h
static void gpuDrain(void);
static void camTexFree(void);
static void fxFree(void);
static bool statusReady(void);
static u16 *staging; //camera frame
static float screenW = 400.0f;
static u32 *cmdStart = NULL;
// Bottom screen
static C3D_RenderTarget *bottom = NULL;
static bool uiDrawn = false;

// Live sharpen and dither
// Made when needed, eats about 1MB of VRAM (We peak at 4.2MB/6, so its "fine")
#define FX_TW 256
#define FX_TH 1024         
static int fxH = FX_TH;
#define NUM_FX 3
#define FX_A 0
static C3D_Tex fxTex[NUM_FX];
static C3D_RenderTarget *fxTarget[NUM_FX] = { NULL, NULL, NULL };
static bool fxTried[NUM_FX] = { false, false, false };
#define THR_SIZE 64            // both threshold textures
static C3D_Tex thrTex[2];      // [0] Bayer (4x4 repeated), [1] blue noise
static bool thrOk[2] = { false, false };
static bool thrTried = false;

// Status text on the top screen
#define ST_TW 32
#define ST_TH 1024
#define ST_H 30
static C3D_Tex stTex;
static C3D_RenderTarget *stTarget = NULL;
static bool stTried = false, stDirty = false, stShown = false;
static C2D_TextBuf stBuf = NULL;
static char stLine[2][64];

// Status monitor
#define MON_TW 256
#define MON_TH 64
#define MON_PAD 3
#define MON_LINE 9
static C3D_Tex monTex;
static C3D_Tex icTex;
static int icState = 0;   // 1 = ready, -1 = no memory
static int monState = 0;       // 1 = ready, -1 = no memory
static bool monDirty = false;
static int monW = 0, monH = 0;
static char monText[320];

// Flush a much smaller area per ui refresh
static u8 *c2dLo, *c2dHi;
static int c2dOk = -1;  


// Create render targets, also check for 800px
static void createTarget(bool wide)
{
    if (target) C3D_RenderTargetDelete(target);
    screenW = wide ? 800.0f : 400.0f;
    target = C3D_RenderTargetCreate(TOP_H, (int)screenW, GPU_RB_RGBA8, -1);
    C3D_RenderTargetSetOutput(target, GFX_TOP, GFX_LEFT, DISPLAY_TRANSFER_FLAGS);
    // Flip 90 degrees because 3ds screens are weird
    Mtx_OrthoTilt(&projection, 0.0f, screenW, (float)TOP_H, 0.0f, 0.0f, 1.0f, true);
    stDirty = true;
}

// Hey man can we just set a flag or smth
// yeah here
// deth
bool renderIsWide(void)
{
    return screenW > 400.0f;
}

// switch the display into 3D <--> 800px
void renderSetStereo(bool on, bool wide)
{
    if (on && !can3D) on = false;
    if (on) 
    {
        if (stereoOn) return;
        // free screens to make sure they fit before anything
        camTexFree();  
        fxFree();
        gfxSetWide(false);
        createTarget(false);
        gfxSet3D(true);
        targetR = C3D_RenderTargetCreate(TOP_H, 400, GPU_RB_RGBA8, -1);
        C3D_RenderTargetSetOutput(targetR, GFX_TOP, GFX_RIGHT, DISPLAY_TRANSFER_FLAGS);
        stereoOn = true;
    }   else {
        if (!stereoOn && renderIsWide() == (wide && canWide)) return ;
        camTexFree();
        fxFree();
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

// 2D swaps shader/GPU settings whenever the bottom screen is drawn, so we need to restore states on redraws
static void restoreState(void)
{
    C3D_BindProgram(&program);
    // Get and set attributes (position texcoord color)
    C3D_AttrInfo *ai = C3D_GetAttrInfo();
    AttrInfo_Init(ai);
    AttrInfo_AddLoader(ai, 0, GPU_FLOAT, 4);
    AttrInfo_AddLoader(ai, 1, GPU_FLOAT, 2);
    AttrInfo_AddLoader(ai, 2, GPU_FLOAT, 4);
    AttrInfo_AddLoader(ai, 3, GPU_FLOAT, 2);   // texcoord for texture unit 1

    // Disable depth/culling
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_CullFace(GPU_CULL_NONE);
    // Alpha blend dual mode textures
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);
    // Only use texture stages that we need
    for (int i = 1; i < 6; i++) C3D_TexEnvInit(C3D_GetTexEnv(i));
    C3D_ProcTexBind(1, NULL);
}

// VRAM camera buffer, halves required data
static u16 *camStaging = NULL;
#define CAM_STAGING_BYTES ((u32)TEX_W * MAX_CAM_H * 2)

// Allocate an extra MB only if we run out of VRAM. If not then that memory block just gets used for gallery
static u16 *stagingGet(void)
{
    if (!staging) {
        staging = linearAlloc(TEX_W * TEX_H * 2);
        if (!staging) return NULL;
        memset(staging, 0, TEX_W * TEX_H * 2);
        GSPGPU_FlushDataCache(staging, TEX_W * TEX_H * 2);
    }
    return staging;
}

void renderGalleryDone(void)
{
    if (camStaging && staging) { linearFree(staging); staging = NULL; }
}

// Last vblank
static Thread vbThread = NULL;
static volatile bool vbQuit = false;
static volatile u32 vbTick[2];
static u64 endTick = 0;
static void vbMain(void *arg)
{
    (void)arg;
    while (!vbQuit) {
        gspWaitForEvent(GSPGPU_EVENT_VBlank0, true);
        vbTick[0] = (u32)svcGetSystemTick();
        gspWaitForEvent(GSPGPU_EVENT_VBlank1, true);
        vbTick[1] = (u32)svcGetSystemTick();
    }
}

static void vbStop(void)
{
    if (!vbThread) return;
    vbQuit = true;
    threadJoin(vbThread, U64_MAX);
    threadFree(vbThread);
    vbThread = NULL;
}

void renderInit(bool wide, bool allowWide, bool allow3D)
{
    canWide = allowWide;
    can3D = allow3D;
    gfxSetWide(wide && canWide);
    // Init buffers
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE);

    // load and bind shader
    vshDvlb = DVLB_ParseFile((u32 *)vshader_shbin, vshader_shbin_size);
    shaderProgramInit(&program);
    shaderProgramSetVsh(&program, &vshDvlb->DVLE[0]);
    C3D_BindProgram(&program);
    // Give shader projection values
    uLocProjection = shaderInstanceGetUniformLocation(program.vertexShader, "projection");

    // Restore states
    restoreState();

    // Create and configure textures
    for(int e = 0; e < 2; e++)
    {
        C3D_TexInit(&tex[e], TEX_W, TEX_H, GPU_RGB565);
        C3D_TexSetFilter(&tex[e], GPU_LINEAR, GPU_LINEAR);  
        C3D_TexSetWrap(&tex[e], GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    }

    createTarget(wide && canWide);
    // Ensure space behind is enough for 800px/3D
    void *hold = renderIsWide() || !(canWide || can3D) ? NULL : vramAllocAt(TOP_H * 400 * 4, (u32)target->frameBuf.colorBuf < OS_VRAM_VADDR + OS_VRAM_SIZE / 2 ? VRAM_ALLOC_A : VRAM_ALLOC_B);

    // Bottom screen 2D
    void *lo = linearAlloc(0x80);
    C2D_Init(C2D_DEFAULT_MAX_OBJECTS);
    void *hi = linearAlloc(0x80);
    c2dLo = lo; c2dHi = hi;
    if (lo) linearFree(lo);
    if (hi) linearFree(hi);
    bottom = C3D_RenderTargetCreate(240, 320, GPU_RB_RGBA8, GPU_RB_DEPTH16);
    C3D_RenderTargetSetOutput(bottom, GFX_BOTTOM, GFX_LEFT, BOTTOM_TRANSFER_FLAGS);

    if (hold) vramFree(hold);

    // Ensure camera VRAM area is only made if enough space is avalible, if not, fall back to linear
    // Make sure stats go first
    statusReady();
    u32 later = NUM_FX * FX_TW * FX_TH * 4 + 128 * 1024;
    if (allow3D && !targetR) later += TOP_H * 400 * 4;
    if (allowWide && !(wide && canWide)) later += TOP_H * 400 * 4;
    if (vramSpaceFree() >= CAM_STAGING_BYTES + later) {
        camStaging = vramAlloc(CAM_STAGING_BYTES);
        // Simulate linear 0ing behavior
        if (camStaging)
            C3D_SyncMemoryFill((u32 *)camStaging, 0, (u32 *)((u8 *)camStaging + CAM_STAGING_BYTES), GX_FILL_TRIGGER | GX_FILL_16BIT_DEPTH, NULL, 0, NULL, 0);
    }
    // If we run out of VRAM, use 1MB of linear
    if (!camStaging) stagingGet();
}


void renderExit(void)
{
    vbStop();
    camTexFree();
    if (stTarget) { C3D_RenderTargetDelete(stTarget);
    C3D_TexDelete(&stTex); stTarget = NULL; }
    if (stBuf) { C2D_TextBufDelete(stBuf); stBuf = NULL;}
    if (monState > 0) { C3D_TexDelete(&monTex); monState = 0; }
    if (icState > 0) { C3D_TexDelete(&icTex); icState = 0; }
    for (int i = 0; i < NUM_FX; i++)
        if (fxTarget[i]) { C3D_RenderTargetDelete(fxTarget[i]); C3D_TexDelete(&fxTex[i]); fxTarget[i] = NULL; }
    for (int i = 0; i < 2; i++) if (thrOk[i]) { C3D_TexDelete(&thrTex[i]); thrOk[i] = false; }
    if (staging) { linearFree(staging); staging = NULL; }
    if (camStaging) { vramFree(camStaging); camStaging = NULL; }
    for(int e = 0; e < 2; e++)
        C3D_TexDelete(&tex[e]);
    if (bottom) C3D_RenderTargetDelete(bottom);
    C2D_Fini();
    if (targetR) C3D_RenderTargetDelete(targetR);
    C3D_RenderTargetDelete(target);
    shaderProgramFree(&program);
    DVLB_Free(vshDvlb);
    C3D_Fini();
}

// Convert rows to textures if they are in use by the camera or pictures
static void stageToTex(const u16 *stage, int h, C3D_Tex *t)
{
    int rows = (h + 7) & ~7;
    if (rows > TEX_H) rows = TEX_H;
    u16 *out = (u16 *)t->data + (size_t)(TEX_H - rows) * TEX_W;
    C3D_SyncDisplayTransfer((u32 *)stage, GX_BUFFER_DIM(TEX_W, rows), (u32 *)out, GX_BUFFER_DIM(TEX_W, rows), TEXTURE_TRANSFER_FLAGS);
}

// copy textures with the GPU instead of having the CPU poorly pretend it can
static void gpuToTex(const u16 *src, int stride, int h, u16 *stage, C3D_Tex *t)
{
    u32 rowUnits = (u32)(stride * 2) / 16;
    u32 gapUnits = (u32)((TEX_W - stride) * 2) / 16;
    C3D_SyncTextureCopy((u32 *)src, GX_BUFFER_DIM(rowUnits, 0), (u32 *)stage, GX_BUFFER_DIM(rowUnits, gapUnits), (u32)stride * h * 2, GX_TRANSFER_RAW_COPY(1));
    stageToTex(stage, h, t);
}
// Put camera pictures in VRAM if there's room
static C3D_Tex *camTex(int eye) { return camVram ? &vtex[eye] : &tex[eye]; }

// Black outside of the picture, bilinear filtering reads a bit past its edge
static void camTexClear(C3D_Tex *t)
{
    if (camVram) C3D_SyncMemoryFill((u32 *)t->data, 0, (u32 *)((u8 *)t->data + t->size), GX_FILL_TRIGGER | GX_FILL_16BIT_DEPTH, NULL, 0, NULL, 0);
    else { memset(t->data, 0, t->size); C3D_TexFlush(t); }
}

// Copy cam frame into texture
// eye: 0 = left / single camera, 1 = right camera.
void renderUploadFrame(const u16 *cam, int eye)
{
    const u32 w = (u32)view.camW, h = (u32)view.camH;
    eye = eye ? 1 : 0;
    C3D_Tex *t = camTex(eye);
    if (camSize[eye] != (w << 16 | h)) {
        camSize[eye] = w << 16 | h;
        camTexClear(t);
        stageDirty = true;
    }
    if (camStaging && w % 32 == 0 && h % 8 == 0 && w >= 64 && w <= TEX_W && h <= MAX_CAM_H) {
        // Tile in VRAM, then only copy its size
        u16 *out = (u16 *)t->data + (size_t)(TEX_H - h) * TEX_W;
        C3D_SyncDisplayTransfer((u32 *)cam, GX_BUFFER_DIM(w, h), (u32 *)camStaging, GX_BUFFER_DIM(w, h), TEXTURE_TRANSFER_FLAGS);
        staged = cam;
        // A row of tiles is w * 8 * 2 bytes, in units of 16
        C3D_SyncTextureCopy((u32 *)camStaging, GX_BUFFER_DIM(w, 0), (u32 *)out, GX_BUFFER_DIM(w, TEX_W - w), w * h * 2, GX_TRANSFER_RAW_COPY(1));
        stageDirty = true;
        return;
    }
    if (camStaging && stageDirty) {
        C3D_SyncMemoryFill((u32 *)camStaging, 0, (u32 *)((u8 *)camStaging + CAM_STAGING_BYTES), GX_FILL_TRIGGER | GX_FILL_16BIT_DEPTH, NULL, 0, NULL, 0);
        stageDirty = false;
    }
    staged = NULL;
    u16 *stage = camStaging ? camStaging : staging;
    if (stage) gpuToTex(cam, (int)w, (int)h, stage, t);
}

static void camTexFree(void)
{
    camTried = false;
    if (!camVram) return;
    gpuDrain();
    camVram = false;
    for (int e = 0; e < 2; e++) { C3D_TexDelete(&vtex[e]); camSize[e] = 0; }
}

static void fxFree(void)
{
    for (int i = 0; i < NUM_FX; i++) {
        if (fxTarget[i]) { C3D_RenderTargetDelete(fxTarget[i]); C3D_TexDelete(&fxTex[i]); fxTarget[i] = NULL; }
        fxTried[i] = false;
    }
}

// 800px may run out of memory, but if not render outside of frames
void renderCamTextures(const Settings *s)
{
    const bool wide = renderIsWide();
    if (wide && (s->post.denoise > 0 || s->post.sharpen > 0 || previewDitherDraws(&s->post) > 0)) { camTexFree(); return; }
    if (camTried || !camStaging) return;
    camTried = true;
    if (wide) fxFree();
    if (!C3D_TexInitVRAM(&vtex[0], TEX_W, TEX_H, GPU_RGB565)) return;
    if (!C3D_TexInitVRAM(&vtex[1], TEX_W, TEX_H, GPU_RGB565)) { C3D_TexDelete(&vtex[0]); return; }
    for (int e = 0; e < 2; e++) {
        C3D_TexSetFilter(&vtex[e], GPU_LINEAR, GPU_LINEAR);
        C3D_TexSetWrap(&vtex[e], GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
        camSize[e] = 0;
    }
    camVram = true;
}

static float texV(float py) { return py / TEX_H; }

// Vertex with a second texcoord for texture unit 1
static void vtx2(float x, float y, float u, float v, float u1, float v1, u32 rgb, float alpha)
{
    C3D_ImmSendAttrib(x, y, 0.5f, 1.0f);
    C3D_ImmSendAttrib(u, v, 0.0f, 0.0f);
    C3D_ImmSendAttrib(((rgb >> 16) & 0xFF) / 255.0f, ((rgb >> 8) & 0xFF) / 255.0f, (rgb & 0xFF) / 255.0f, alpha);
    C3D_ImmSendAttrib(u1, v1, 0.0f, 0.0f);
}

static void vtx(float x, float y, float u, float v, u32 rgb, float alpha)
{
    vtx2(x, y, u, v, 0.0f, 0.0f, rgb, alpha);
}


// Rectangle with texcoords 0..(u1, v1)
static void rect(float x, float y, float w, float h, float u1, float v1, u32 rgb, float alpha)
{
    C3D_ImmDrawBegin(GPU_TRIANGLE_STRIP);
    vtx(x, y, 0.0f, 0.0f, rgb, alpha);
    vtx(x, y + h, 0.0f, v1, rgb, alpha);
    vtx(x + w, y, u1, 0.0f, rgb, alpha);
    vtx(x + w, y + h, u1, v1, rgb, alpha);
    C3D_ImmDrawEnd();
}

// m8 its a fockin rectangle now
static void quad(float x, float y, float w, float h, u32 rgb) { rect(x, y, w, h, 0.0f, 0.0f, rgb, 1.0f); }

// I'm loosing my fucking mind good god
// Draw a vertial strip of the camera image based on its location
static void imageStrip(const Affine *m, float ua, float ub, float aL, float aR)
{
    const float pu[4] = { ua, ua, ub, ub };
    const float pv[4] = { 0.0f, view.camH, 0.0f, view.camH };
    const float pa[4] = { aL, aL, aR, aR };
 
    C3D_ImmDrawBegin(GPU_TRIANGLE_STRIP);
    for (int i = 0; i < 4; i++) {
        float cx, cy;
        applyXf(m, pu[i], pv[i], &cx, &cy);
        float sx = view.originX + (cx - view.canvasX0) * view.kx;
        float sy = view.originY + cy * view.ky;
        vtx(sx, sy, pu[i] / TEX_W, texV(pv[i]), 0xFFFFFF, pa[i]);
    }
    C3D_ImmDrawEnd();
}

static PostOpts livePost;
static bool liveDither = false;   // live filter is the first of the two dither passes
static bool liveRaw = false;      // camera pictures unfiltered, sharpening comes first

// Previewfx vals
static const GPU_TEVSRC PF_SRCS[5] = { GPU_PREVIOUS, GPU_TEXTURE0, GPU_CONSTANT, GPU_PRIMARY_COLOR, GPU_TEXTURE1 };
static const GPU_COMBINEFUNC PF_FUNCS[8] = { GPU_REPLACE, GPU_MODULATE, GPU_ADD, GPU_ADD_SIGNED, GPU_INTERPOLATE, GPU_SUBTRACT, GPU_DOT3_RGB, GPU_MULTIPLY_ADD };
static const u8 PF_OPS_RGB[6] = { GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_ALPHA, GPU_TEVOP_RGB_SRC_R, GPU_TEVOP_RGB_SRC_G, GPU_TEVOP_RGB_SRC_B, GPU_TEVOP_RGB_ONE_MINUS_SRC_COLOR };
static const u8 PF_OPS_A[6] = { GPU_TEVOP_A_SRC_ALPHA, GPU_TEVOP_A_SRC_ALPHA, GPU_TEVOP_A_SRC_R, GPU_TEVOP_A_SRC_G, GPU_TEVOP_A_SRC_B, GPU_TEVOP_A_ONE_MINUS_SRC_ALPHA };

// Load stages into texture combiner
static void loadStages(const PfStage *st, int n)
{
    for (int i = 0; i < n; i++) {
        const PfStage *e = &st[i];
        C3D_TexEnv *env = C3D_GetTexEnv(i);
        C3D_TexEnvSrc(env, C3D_RGB, PF_SRCS[e->rgbSrc[0]], PF_SRCS[e->rgbSrc[1]], PF_SRCS[e->rgbSrc[2]]);
        C3D_TexEnvOpRgb(env, PF_OPS_RGB[e->rgbOp[0]], PF_OPS_RGB[e->rgbOp[1]], PF_OPS_RGB[e->rgbOp[2]]);
        C3D_TexEnvFunc(env, C3D_RGB, PF_FUNCS[e->rgbFunc]);
        C3D_TexEnvSrc(env, C3D_Alpha, PF_SRCS[e->aSrc[0]], PF_SRCS[e->aSrc[1]], PF_SRCS[e->aSrc[2]]);
        C3D_TexEnvOpAlpha(env, PF_OPS_A[e->aOp[0]], PF_OPS_A[e->aOp[1]], PF_OPS_A[e->aOp[2]]);
        C3D_TexEnvFunc(env, C3D_Alpha, PF_FUNCS[e->aFunc]);
        C3D_TexEnvScale(env, C3D_RGB, e->scale == 4 ? GPU_TEVSCALE_4 : e->scale == 2 ? GPU_TEVSCALE_2 : GPU_TEVSCALE_1);
        C3D_TexEnvColor(env, ((u32)e->ca << 24) | ((u32)e->cb << 16) | ((u32)e->cg << 8) | e->cr);
    }
}

static void previewStages(const PostOpts *p)
{
    PfStage st[PF_MAX_STAGES];
    loadStages(st, previewProgram(p, liveDither, st));
}

// Only new stages for combiner
static void runStages(const PfStage *st, int n)
{
    for (int i = 0; i < PF_MAX_STAGES; i++) C3D_TexEnvInit(C3D_GetTexEnv(i));
    loadStages(st, n);
}



static void useTexture(bool textured)
{
    // unused stages just send the previous one
    for (int i = 0; i < PF_MAX_STAGES; i++)
    C3D_TexEnvInit(C3D_GetTexEnv(i));
    if (textured && liveRaw) {
        // Camera color, alpha from vertex
        C3D_TexEnv *env = C3D_GetTexEnv(0);
        C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, 0, 0);
        C3D_TexEnvSrc(env, C3D_Alpha, GPU_PRIMARY_COLOR, 0, 0);
        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    } else if (textured) {
        // Color comes from the camera data while alpha from vertex
        previewStages(&livePost);
    } else {
        // Quads for displaying excluded
        C3D_TexEnv *env = C3D_GetTexEnv(0);
        C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, 0, 0);
        C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    }

}

// Whole camera frame into a display rectangle 
static void texRect(int eye, float x, float y, float w, float h)
{
    C3D_TexBind(0, camTex(eye));
    rect(x, y, w, h, view.camW / TEX_W, texV(view.camH), 0xFFFFFF, 1.0f);
}

// Cam indicators 
#define IC_TW 256
#define IC_TH 32
#define IC_TOP 2          // Screen row of the first texture row
#define IC_ROWS 16
#define IC_IND_X 160      // Indicators start here, battery at 0
static u32 icKey = 0;
static int icBattX, icBattW;   // Screen pixels
static int icOff;              // Screen x to texture x

// Tile bits
static const u8 SWZ[8] = { 0, 1, 4, 5, 16, 17, 20, 21 };

// Rectangle in whole screen pixels, 
static void ink(float x, float y, float w, float h, u32 rgb, u32 a)
{
    int x0 = (int)x + icOff, x1 = (int)(x + w) + icOff, y0 = (int)y - IC_TOP, y1 = (int)(y + h) - IC_TOP;
    if (x0 < 0) x0 = 0;
    if (x1 > IC_TW) x1 = IC_TW;
    if (y0 < 0) y0 = 0;
    if (y1 > IC_TH) y1 = IC_TH;
    for (int r = y0; r < y1; r++) {
        int ty = IC_TH - 1 - r;   
        u32 *row = (u32 *)icTex.data + (ty >> 3) * (IC_TW * 8) + (SWZ[ty & 7] << 1);
        for (int c = x0; c < x1; c++) row[(c >> 3) * 64 + SWZ[c & 7]] = rgb << 8 | a;
    }
}
static void inkQuad(float x, float y, float w, float h, u32 rgb) { ink(x, y, w, h, rgb, 255); }

#define IND_SIZE 10
#define IND_STEP 12
static void drawIndicators(const Settings *s, float px)
{
    const u32 left = s->swapLR ? SELECT_OUT2 : SELECT_OUT1, right = s->swapLR ? SELECT_OUT1 : SELECT_OUT2;
    const struct { u32 select, color; } IND[3] = { { left, 0x50D050 }, { SELECT_IN1, 0x00A0FF }, { right, 0xFF5050 } };
    for (int k = 0; k < 3; k++) {
        u32 cam = IND[k].select;
        bool lit = s->mode == MODE_FB ? (cam == SELECT_IN1 || cam == SELECT_OUT2)
        : isDual(s) ? (cam != SELECT_IN1) : (cam == CAMS[s->cam].select);
        inkQuad((6 + k * IND_STEP) * px, 6.0f, IND_SIZE * px, IND_SIZE, lit ? IND[k].color : 0x283228);
    }
}


// Battery icons
static int battPct = -1;
bool renderCanWide(void) { return canWide; }
void renderSetBattery(int pct) { battPct = pct > 100 ? 100 : pct; }

static const char *const GLYPH[11][5] = {
    { "###", "#.#", "#.#", "#.#", "###" },   // 0
    { "..#", ".##", "..#", "..#", "..#" },   // 1
    { "###", "..#", "###", "#..", "###" },   // 2
    { "###", "..#", "###", "..#", "###" },   // 3
    { "#.#", "#.#", "###", "..#", "..#" },   // 4
    { "###", "#..", "###", "..#", "###" },   // 5
    { "###", "#..", "###", "#.#", "###" },   // 6
    { "###", "..#", "..#", "..#", "..#" },   // 7
    { "###", "#.#", "###", "#.#", "###" },   // 8
    { "###", "#.#", "###", "..#", "###" },   // 9
    { "#.#", "..#", ".#.", "#..", "#.#" },   // %
};
static const char *const BATT_TXT[3] = {
    " _____  ",
    "|     !=",
    "|_____!= ",
};
// Use slashes per PX value
#define BATT_SLASHES 7
#define SLASH_STEP 3
#define SLASH_ROWS 7
#define SLASH_X0 3
// Corner slashes
#define BOX_X0 2
#define BOX_X1 25
#define CH_W 4
static const char *const CH_UNDER[CH_W] = { "....", "....", "....", "####" };
static const char *const CH_PIPE[CH_W]  = { ".#..", ".#..", ".#..", ".#.." };
static const char *const CH_PIPER[CH_W] = { "..#.", "..#.", "..#.", "..#." };   
static const char *const CH_SLASH[SLASH_ROWS] = { "...#", "...#", "..#.", "..#.", ".#..", ".#..", "#..." };
static const char *const CH_EQ[CH_W]    = { ".##.", "....", ".##.", "...." };
#define DIGIT_W 5
static const float DIGIT_AT[6] = { 0, 2, 3, 5, 6, 8 };

// Rows from x (400px)
static void artRows(const char *const *rows, int n, float x, float y, float px, u32 rgb, float cell)
{
    for (int r = 0; r < n; r++)
        for (int c = 0; rows[r][c]; ) {
            if (rows[r][c] != '#') { c++; continue; }
            int c0 = c;
            while (rows[r][c] == '#') c++;
            inkQuad((x + c0 * cell) * px, y + r * cell, (c - c0) * cell * px, cell, rgb);
        }
}

static void drawDigit(const char *const *rows, float x, float y, float px, u32 rgb)
{
    for (int r = 0; r < 5; r++)
        for (int c = 0; c < 3; c++)
            if (rows[r][c] == '#') inkQuad((x + DIGIT_AT[c]) * px, y + DIGIT_AT[r], (DIGIT_AT[c + 1] - DIGIT_AT[c]) * px, DIGIT_AT[r + 1] - DIGIT_AT[r], rgb);
}

// One slash, text x x0, 1 px in 800
// sx0 is screen resolution
static void drawSlash(float iconX, int sx0, float sy, float px, u32 rgb)
{
    for (int r = 0; r < SLASH_ROWS; r++) {
        if (px > 1.5f) {
            int sx = sx0 + SLASH_ROWS - 1 - r;
            if (sx < 2 * BOX_X0 || sx > 2 * BOX_X1 + 1) continue;
            inkQuad(iconX * px + sx, sy + r, 1.0f, 1.0f, rgb);
        } else {
            int ax = sx0 + (int)(strchr(CH_SLASH[r], '#') - CH_SLASH[r]);
            if (ax < BOX_X0 || ax > BOX_X1) continue;
            inkQuad((iconX + ax) * px, sy + r, px, 1.0f, rgb);
        }
    }
}

static const char *const *charGlyph(char ch)
{
    switch (ch) {
    case '_': return CH_UNDER;
    case '|': return CH_PIPE;
    case '!': return CH_PIPER;
    case '=': return CH_EQ;
    default:  return NULL;
    }
}

static void drawBattery(float px)
{
    if (battPct < 0) return;
    // 3 rows of 4px from y
    bool wide = px > 1.5f;
    const float y = 4.0f, right = 400.0f - 6.0f;
    const int cols = (int)strlen(BATT_TXT[1]);
    const float iconW = cols * CH_W, glyphW = DIGIT_W, gap = wide ? 1.5f : 2.0f;
    // R->L, then digits
    int g[4], n = 0, v = battPct;
    g[n++] = 10;
    do { g[n++] = v % 10; v /= 10; } while (v && n < 4);
    float iconX = right - iconW;
    float textR = iconX - 2.0f;
    float left = textR - n * glyphW - (n - 1) * gap;
    // Background so a bright image doesn't flashbang it
    icBattX = (int)((left - 2.0f) * px);
    icBattW = (int)((right + 2.0f) * px) - icBattX;
    icOff = -icBattX;
    ink(icBattX, y - 2.0f, icBattW, 3 * CH_W + 4.0f, 0x000000, 115);   // 45%
    for (int k = 0; k < n; k++) drawDigit(GLYPH[g[k]], textR - (k + 1) * glyphW - k * gap, y + CH_W, px, 0xF2F2F2);
    // Show charge slashes
    // When using 800px, slashes are 1px wide
    int count = wide ? 2 * BATT_SLASHES : BATT_SLASHES, sx0 = wide ? 2 * SLASH_X0 : SLASH_X0;
    int lit = (battPct * count + 50) / 100;
    if (battPct > 0 && lit < 1) lit = 1;
    u32 fill = battPct <= 10 ? 0xFF5050 : battPct <= 20 ? 0xFFA000 : 0x50D050;
    for (int r = 0; r < 3; r++)
        for (int c = 0; BATT_TXT[r][c]; c++) {
            const char *const *gl = charGlyph(BATT_TXT[r][c]);
            if (gl) artRows(gl, CH_W, iconX + c * CH_W, y + r * CH_W, px, 0xF2F2F2, 1.0f);
        }
    // Half slashes for gap filling
    // Fill 800px space 
    int extra = wide ? 2 : 1;
    int k0 = lit > 0 ? -extra : 0, k1 = lit >= count ? count + extra : lit;
    for (int k = k0; k < k1; k++) drawSlash(iconX, sx0 + k * SLASH_STEP, y + CH_W, px, fill);
}


// Only call while the GPU is idle
static void iconsUpdate(const Settings *s, float px)
{
    if (icState < 0) return;
    u32 key = 1u << 31 | (px > 1.5f) << 30 | (u32)(battPct + 1) << 16 | (u32)s->mode << 8 | (u32)s->cam << 4 | s->swapLR;
    if (key == icKey) return;
    if (!icState) {
        if (!C3D_TexInit(&icTex, IC_TW, IC_TH, GPU_RGBA8)) { icState = -1; return; }
        C3D_TexSetFilter(&icTex, GPU_NEAREST, GPU_NEAREST);
        C3D_TexSetWrap(&icTex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
        icState = 1;
    }
    icKey = key;
    memset(icTex.data, 0, IC_TW * IC_TH * 4);
    icBattW = 0;
    drawBattery(px);
    icOff = IC_IND_X - (int)(6 * px);
    drawIndicators(s, px);
    C3D_TexFlush(&icTex);
}

static void iconPart(float x, float w, float h, int u)
{
    float u0 = (float)u / IC_TW, u1 = (u + w) / IC_TW, v1 = h / IC_TH;
    C3D_ImmDrawBegin(GPU_TRIANGLE_STRIP);
    vtx(x, IC_TOP, u0, 0.0f, 0xFFFFFF, 1.0f);
    vtx(x, IC_TOP + h, u0, v1, 0xFFFFFF, 1.0f);
    vtx(x + w, IC_TOP, u1, 0.0f, 0xFFFFFF, 1.0f);
    vtx(x + w, IC_TOP + h, u1, v1, 0xFFFFFF, 1.0f);
    C3D_ImmDrawEnd();
}

static void drawIcons(float px, bool battery)
{
    if (icState <= 0) return;
    C3D_TexBind(0, &icTex);
    C3D_TexEnv *env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, 0, 0);
    C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    iconPart(6 * px, (2 * IND_STEP + IND_SIZE) * px, IC_ROWS, IC_IND_X);
    if (battery && icBattW) iconPart(icBattX, icBattW, IC_ROWS, 0);
    useTexture(false);
}

// Status monitor
void renderSetMonitor(const char *text)
{
    if (!text) text = "";
    if (!strncmp(monText, text, sizeof monText - 1)) return;
    if (!monText[0]) monW = 0;
    snprintf(monText, sizeof monText, "%s", text);
    monDirty = true;
}

// Only when GPU idles, text into texture manually. 
static void monitorDraw(void)
{
    monDirty = false;
    if (!monText[0] || monState < 0) return;
    if (!monState) {
        if (!C3D_TexInit(&monTex, MON_TW, MON_TH, GPU_LA4)) { monState = -1; return; }
        C3D_TexSetFilter(&monTex, GPU_NEAREST, GPU_NEAREST);
        C3D_TexSetWrap(&monTex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
        monState = 1;
    }
    u8 *dst = (u8 *)monTex.data;
    memset(dst, 0x09, MON_TW * MON_TH);   // black, 60%
    int x = MON_PAD, y = MON_PAD;
    for (const char *p = monText; *p; p++) {
        if (*p == '\n') { x = MON_PAD; y += MON_LINE; continue; }
        const MonGlyph *g = NULL;
        for (int i = 0; i < MON_GLYPHS && !g; i++) if (MON_FONT[i].c == *p) g = &MON_FONT[i];
        if (!g || x + g->w + MON_PAD > MON_TW || y + MF_ROWS > MON_TH) continue;
        for (int r = 0; r < MF_ROWS; r++) {
            int ty = MON_TH - 1 - (y + r);   // textures start at the bottom
            u8 *row = dst + (ty >> 3) * (MON_TW * 8) + (SWZ[ty & 7] << 1);
            for (int b = g->row[r], tx = x; b; b >>= 1, tx++)
                if (b & 1) row[(tx >> 3) * 64 + SWZ[tx & 7]] = 0xFF;
        }
        x += g->w + 1;
        // Only growns, prevents random twiches with random changes
        if (x - 1 + MON_PAD > monW) monW = x - 1 + MON_PAD;
    }
    monH = y + 7 + MON_PAD;
    if (monH > MON_TH) monH = MON_TH;
    C3D_TexFlush(&monTex);
}

// Upper right, false if there's nothing to show
static bool drawMonitor(float px)
{
    if (!monText[0] || monState <= 0) return false;
    C3D_TexBind(0, &monTex);
    C3D_TexEnv *env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, 0, 0);
    C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    rect((396.0f - monW) * px, 2.0f, monW * px, monH, (float)monW / MON_TW, (float)monH / MON_TH, 0xFFFFFF, 1.0f);
    useTexture(false);
    return true;
}

// Front + Back side by side { x, y, w, h }
static void fbSideRects(float r[2][4])
{
    float px = renderIsWide() ? 2.0f : 1.0f;
    const float gap = 4.0f;
    float pw = (400.0f - gap) * 0.5f;
    float ph = pw * view.camH / view.camW;
    if (ph > TOP_H) { ph = TOP_H; pw = ph * view.camW / view.camH; }
    float x0 = (400.0f - 2.0f * pw - gap) * 0.5f, y0 = (TOP_H - ph) * 0.5f;
    r[0][0] = x0 * px; r[0][1] = y0; r[0][2] = pw * px; r[0][3] = ph;
    r[1][0] = (x0 + pw + gap) * px; r[1][1] = y0; r[1][2] = pw * px; r[1][3] = ph;
}

// Front + Back inset
static void fbInsetRect(float *ix, float *iy, float *iw, float *ih)
{
    float px = renderIsWide() ? 2.0f : 1.0f;
    *iw = view.dispW * 0.32f;
    // Correct for 800px
    *ih = (*iw / px) * view.camH / view.camW;
    if (*ih > view.dispH * 0.45f) { *ih = view.dispH * 0.45f; *iw = *ih * view.camW / view.camH * px; }
    *ix = view.originX + view.dispW - *iw - 6.0f * px;
    *iy = view.originY + view.dispH - *ih - 6.0f;
}

static int hfrCam = 0;
void renderSetHfrCam(int cam) { hfrCam = cam; }


// Markers go afterwards
static void drawCameraImages(const Settings *s, int eye)
{
    useTexture(true);

    // Front + Back cameras, either display in side by side or a smaller area.
    if (eye < 0 && s->mode == MODE_FB && s->fbSide) {
        float r[2][4];
        fbSideRects(r);
        texRect(0, r[0][0], r[0][1], r[0][2], r[0][3]);
        texRect(1, r[1][0], r[1][1], r[1][2], r[1][3]);
        return;
    }

    // if 3D is enabled then use both cameras to align.
    if (eye == 1 || (eye < 0 && s->mode == MODE_HFR && hfrCam)) 
    {
        C3D_TexBind(0, camTex(1));
        imageStrip(&view.rightXf, 0.0f, view.camW, 1.0f, 1.0f);
    } else {
        // Use the left camera as a reference
        C3D_TexBind(0, camTex(0));
        imageStrip(&IDENTITY, 0.0f, view.camW, 1.0f, 1.0f);
    }

    if (eye >= 0)
    {
        // las voces
        // It gets better
    } else if  (s->mode == MODE_ALIGN) {
        // Offset R image by 50%, depends on calibration if seems are there or not
        C3D_TexBind(0, camTex(1));
        imageStrip(&view.rightXf, 0.0f, view.camW, 0.5f, 0.5f);
    }
    else if (s->mode == MODE_DUAL) {
        // Here the right image instead extends the left camera's
        // We find where the edge of the left camera is, and then overlay the corresponding data in the blanks to extend it
        float seamU = (view.camW - view.rightXf.tx - view.rightXf.b * view.camH * 0.5f) / view.rightXf.a;
        float feather = 24.0f * view.camW / 640.0f;
        if (seamU < view.camW) {
            if (seamU < 0.0f) seamU = 0.0f;
            float fadeStart = seamU - feather < 0.0f ? 0.0f : seamU - feather;
            C3D_TexBind(0, camTex(1));
            if (seamU > fadeStart) imageStrip(&view.rightXf, fadeStart, seamU, 0.0f, 1.0f);
            imageStrip(&view.rightXf, seamU, view.camW, 1.0f, 1.0f);
        }
    }

    // Front + Back camera mode
    // The image from the front camera gets an inset into the bottom right corner of the frame with the outer as the background
    if (eye < 0 && s->mode == MODE_FB) {
        float ix, iy, iw, ih;
        fbInsetRect(&ix, &iy, &iw, &ih);
        texRect(1, ix, iy, iw, ih);
    }
}

// Threshold texture, CPU swizzled
static bool thrInit(C3D_Tex *t, int size, bool noise)
{
    if (!C3D_TexInit(t, size, size, GPU_RGBA8)) return false;
    u8 *lin = malloc((size_t)size * size * 4);
    if (!lin) { C3D_TexDelete(t); return false; }
    previewThresholds(lin, size, noise);
    u8 *dst = (u8 *)t->data;
    for (int y = 0; y < size; y++)
        for (int x = 0; x < size; x++) {
            u32 tile = (u32)((y >> 3) * (size >> 3) + (x >> 3));
            u32 m = (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3);
            const u8 *src = lin + ((size_t)y * size + x) * 4;
            u8 *d = dst + ((tile << 6) + m) * 4;
            d[0] = src[3]; d[1] = src[2]; d[2] = src[1]; d[3] = src[0];   // GPU RGBA8 is stored A, B, G, R
        }
    free(lin);
    C3D_TexFlush(t);
    C3D_TexSetFilter(t, GPU_NEAREST, GPU_NEAREST);
    C3D_TexSetWrap(t, GPU_REPEAT, GPU_REPEAT);
    return true;
}

static bool fxReady(int i)
{
    if (fxTried[i]) return fxTarget[i] != NULL;
    fxTried[i] = true;
    // All three have the same size, renderSetStereo drops them when it changes
    fxH = renderIsWide() ? FX_TH : FX_TH / 2;
    if (!C3D_TexInitVRAM(&fxTex[i], FX_TW, (u16)fxH, GPU_RGBA8)) return false;
    fxTarget[i] = C3D_RenderTargetCreateFromTex(&fxTex[i], GPU_TEXFACE_2D, 0, -1);
    if (!fxTarget[i]) { C3D_TexDelete(&fxTex[i]); return false; }
    C3D_TexSetFilter(&fxTex[i], GPU_NEAREST, GPU_NEAREST);
    C3D_TexSetWrap(&fxTex[i], GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    return true;
}

static bool thrReady(void)
{
    if (!thrTried) {
        thrTried = true;
        thrOk[0] = thrInit(&thrTex[0], THR_SIZE, false);
        thrOk[1] = thrInit(&thrTex[1], THR_SIZE, true);
    }
    return thrOk[0] && thrOk[1];
}

// Draw into an offscreen image with the screen's projection
static void drawOnFx(int i)
{
    C3D_FrameDrawOn(fxTarget[i]);
    C3D_SetViewport(0, 0, TOP_H, (u32)screenW);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, uLocProjection, &projection);
}

static void drawOnScreen(C3D_RenderTarget *t)
{
    C3D_FrameDrawOn(t);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, uLocProjection, &projection);
}

// Texcoords from the framebuffer position: tc = ((fx + ox) * sx, (fy + oy) * sy)
typedef struct { float ox, oy, sx, sy; } TcMap;
static TcMap fxMap(float ox, float oy) { TcMap m = { ox, oy, 1.0f / FX_TW, 1.0f / fxH }; return m; }
static const TcMap THR_MAP = { 0.0f, 0.0f, 1.0f / THR_SIZE, 1.0f / THR_SIZE };

// Quad over { x, y, w, h}, where (x , y) are FB Pixels (240 - y, screenW - x)
static void fbQuad(const float r[4], TcMap m0, TcMap m1)
{
    float x = r[0], y = r[1], w = r[2], h = r[3];
    if (x < 0.0f) { w += x; x = 0.0f; }
    if (y < 0.0f) { h += y; y = 0.0f; }
    if (x + w > screenW) w = screenW - x;
    if (y + h > TOP_H) h = TOP_H - y;
    if (w <= 0.0f || h <= 0.0f) return;
    float fx0 = TOP_H - y, fx1 = TOP_H - y - h, fy0 = screenW - x, fy1 = screenW - x - w;
    #define TC(m, fx, fy) ((fx) + (m).ox) * (m).sx, ((fy) + (m).oy) * (m).sy
    C3D_ImmDrawBegin(GPU_TRIANGLE_STRIP);
    vtx2(x, y, TC(m0, fx0, fy0), TC(m1, fx0, fy0), 0xFFFFFF, 1.0f);
    vtx2(x, y + h, TC(m0, fx1, fy0), TC(m1, fx1, fy0), 0xFFFFFF, 1.0f);
    vtx2(x + w, y, TC(m0, fx0, fy1), TC(m1, fx0, fy1), 0xFFFFFF, 1.0f);
    vtx2(x + w, y + h, TC(m0, fx1, fy1), TC(m1, fx1, fy1), 0xFFFFFF, 1.0f);
    C3D_ImmDrawEnd();
    #undef TC
}

static void blendNormal(void)
{
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);
}

// The offscreen image that is neither a nor b
static int fxOther(int a, int b)
{
    for (int i = 0; i < NUM_FX; i++) if (i != a && i != b) return i;
    return FX_A;
}

// Read src with bilinear filtering on both texture units
static void bindLinear(int src)
{
    static C3D_Tex lin;   
    lin = fxTex[src];
    C3D_TexSetFilter(&lin, GPU_LINEAR, GPU_LINEAR);
    C3D_TexBind(0, &lin);
    C3D_TexBind(1, &lin);
}

// 1D average of 3/5 pixels along FB (x or y), from bilinear reads
// if 3, 2/3 of (-1, 0) + 1/3 of (+1), if 5, 4/5 of (-2, -1, 0, +1) + 1/5 of (+2)
static void boxPass(int src, int dst, int rad, bool vert, float r[][4], int nr)
{
    PfStage st[PF_MAX_STAGES];
    #define OFF(d) (vert ? fxMap(0.0f, d) : fxMap(d, 0.0f))
    drawOnFx(dst);
    bindLinear(src);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    if (rad == 1) {
        runStages(st, previewLerpProgram(170, st));
        for (int i = 0; i < nr; i++) fbQuad(r[i], OFF(-0.5f), OFF(1.0f));
    } else {
        runStages(st, previewLerpProgram(128, st));
        for (int i = 0; i < nr; i++) fbQuad(r[i], OFF(-1.5f), OFF(0.5f));
        // + 1/5 of last pixel, rest of present data
        runStages(st, previewLerpProgram(255, st));
        C3D_BlendingColor(0xCC000000);
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE_MINUS_CONSTANT_ALPHA, GPU_CONSTANT_ALPHA, GPU_ONE, GPU_ZERO);
        for (int i = 0; i < nr; i++) fbQuad(r[i], OFF(2.0f), OFF(2.0f));
    }
    #undef OFF
    blendNormal();
}

// Denoise src, returns image
static int denoisePasses(int src, float r[][4], int nr)
{
    int t1 = fxOther(src, -1), t2 = fxOther(src, t1);
    int rad = previewDenoiseRadius(&livePost);
    boxPass(src, t1, rad, false, r, nr);
    boxPass(t1, t2, rad, true, r, nr);
    // Average or picture
    PfStage st[PF_MAX_STAGES];
    drawOnFx(t1);
    C3D_TexBind(0, &fxTex[src]);
    C3D_TexBind(1, &fxTex[t2]);
    runStages(st, previewDenoiseProgram(&livePost, st));
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    for (int i = 0; i < nr; i++) fbQuad(r[i], fxMap(0.0f, 0.0f), fxMap(0.0f, 0.0f));
    blendNormal();
    return t1;
}

//unsharp mask at screen pixel size, returns the image now holding the result
static int sharpenPasses(int src, float r[][4], int nr)
{
    PfStage st[PF_MAX_STAGES];
    int blur = fxOther(src, -1), out = fxOther(src, blur);

    drawOnFx(blur);
    bindLinear(src);
    runStages(st, previewLerpProgram(128, st));
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    for (int i = 0; i < nr; i++) fbQuad(r[i], fxMap(-0.5f, -0.5f), fxMap(0.5f, 0.5f));
    // second half averaged in with 127 / 255 and 128 / 255, =  1
    C3D_BlendingColor(0x80000000);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE_MINUS_CONSTANT_ALPHA, GPU_CONSTANT_ALPHA, GPU_ONE, GPU_ZERO);
    for (int i = 0; i < nr; i++) fbQuad(r[i], fxMap(-0.5f, 0.5f), fxMap(0.5f, -0.5f));

    // Sharpen: copy, add the brightening half, subtract the darkening half
    drawOnFx(out);
    C3D_TexBind(0, &fxTex[src]);
    C3D_TexBind(1, &fxTex[blur]);
    for (int half = 0; half < 2; half++) {
        runStages(st, previewSharpenProgram(&livePost, half == 1, st));
        if (half) C3D_AlphaBlend(GPU_BLEND_REVERSE_SUBTRACT, GPU_BLEND_ADD, GPU_ONE, GPU_ONE, GPU_ZERO, GPU_ONE);
        else C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
        for (int i = 0; i < nr; i++) fbQuad(r[i], fxMap(0.0f, 0.0f), fxMap(0.0f, 0.0f));
    }
    blendNormal();
    return out;

}

// src -> current target with the colour filters
static void tonePass(int src, float r[][4], int nr)
{
    C3D_TexBind(0, &fxTex[src]);
    useTexture(true);
    for (int i = 0; i < nr; i++) fbQuad(r[i], fxMap(0.0f, 0.0f), fxMap(0.0f, 0.0f));
}

// src onto the screen, one additive draw per level step
static void ditherPass(int src, float r[][4], int nr)
{
    bool noise = previewDitherNoise(&livePost);
    C3D_TexBind(0, &fxTex[src]);
    C3D_TexBind(1, &thrTex[noise ? 1 : 0]);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ONE, GPU_ONE, GPU_ZERO);
    int draws = previewDitherDraws(&livePost);
    for (int k = 0; k < draws; k++) {
        PfStage st[PF_MAX_STAGES];
        runStages(st, previewDitherProgram(&livePost, k, st));
        for (int i = 0; i < nr; i++) fbQuad(r[i], fxMap(0.0f, 0.0f), THR_MAP);
    }
    blendNormal();
}

void renderSetStatus(const char *line1, const char *line2)
{
    const char *l[2] = { line1 ? line1 : "", line2 ? line2 : "" };
    for (int i = 0; i < 2; i++)
        if (strncmp(stLine[i], l[i], sizeof stLine[i] - 1)) { snprintf(stLine[i], sizeof stLine[i], "%s", l[i]); stDirty = true; }
}

static bool statusReady(void)
{
    if (stTried) return stTarget != NULL;
    stTried = true;
    stBuf = C2D_TextBufNew(256);
    if (!stBuf || !C3D_TexInitVRAM(&stTex, ST_TW, ST_TH, GPU_RGBA8)) return false;
    stTarget = C3D_RenderTargetCreateFromTex(&stTex, GPU_TEXFACE_2D, 0, -1);
    if (!stTarget) { C3D_TexDelete(&stTex); return false; }
    C3D_TexSetFilter(&stTex, GPU_NEAREST, GPU_NEAREST);
    C3D_TexSetWrap(&stTex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    return true;
}

// Text box
static void statusDraw(void)
{
    stDirty = false;
    stShown = stLine[0][0] || stLine[1][0];
    float px = renderIsWide() ? 2.0f : 1.0f;
    C2D_TextBufClear(stBuf);
    C2D_Prepare();
    C2D_SceneBegin(stTarget);
    C2D_SceneSize(ST_H, (u32)screenW, true);
    C3D_SetViewport(0, 0, ST_H, (u32)screenW);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_ALL);   
    // Clear in draw order, transparent
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    C2D_DrawRectSolid(0.0f, 0.0f, 0.5f, screenW, ST_H, 0);
    C2D_Flush();
    if (stShown) {
        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA, GPU_ONE, GPU_ONE_MINUS_SRC_ALPHA);
        C2D_Text t[2];
        float sc = 0.45f, w[2] = { 0, 0 }, maxW = 0.0f;
        int n = 0;
        for (int i = 0; i < 2; i++) {
            if (!stLine[i][0]) continue;
            C2D_TextParse(&t[n], stBuf, stLine[i]);
            C2D_TextOptimize(&t[n]);
            float h;
            C2D_TextGetDimensions(&t[n], sc, sc, &w[n], &h);
            if (w[n] > 388.0f) w[n] = 388.0f;
            if (w[n] > maxW) maxW = w[n];
            n++;
        }
        float top = n == 2 ? 1.0f : 15.0f;
        C2D_DrawRectSolid(4.0f * px, top, 0.5f, (maxW + 8.0f) * px, ST_H - 1.0f - top, C2D_Color32(0, 0, 0, 0xA8));
        for (int i = 0; i < n; i++) {
            float full;
            C2D_TextGetDimensions(&t[i], sc, sc, &full, NULL);
            float s = full > 388.0f ? sc * 388.0f / full : sc;   // squeeze lines that don't fit
            u32 col = (n == 2 && i == 1) ? C2D_Color32(0xC8, 0xC8, 0xCC, 0xFF) : C2D_Color32(0xF2, 0xF2, 0xF2, 0xFF);
            C2D_DrawText(&t[i], C2D_WithColor, 8.0f * px, (n == 2 ? 1.0f + 13.0f * i : 15.0f), 0.5f, s * px, s, col);
        }
        C2D_Flush();
    }
    uiDrawn = true;   
}

// Paste the strip over the bottom of the picture
static void drawStatus(void)
{
    if (!stShown || !stTarget) return;
    C3D_TexBind(0, &stTex);
    C3D_TexEnv *env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, 0, 0);
    C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ONE_MINUS_SRC_ALPHA, GPU_ZERO, GPU_ONE);
    float r[4] = { 0.0f, (float)(TOP_H - ST_H), screenW, (float)ST_H };
    TcMap m = { 0.0f, 0.0f, 1.0f / ST_TW, 1.0f / ST_TH };
    fbQuad(r, m, m);
    blendNormal();
    useTexture(false);
}


//The Word that describes this is redacted
static void renderView(const Settings *s, C3D_RenderTarget *t, int eye)
{
    //get/clear render targets
    C3D_RenderTargetClear(t, C3D_CLEAR_ALL, 0x000000FF, 0);
    livePost = s->post;
    float px = renderIsWide() ? 2.0f : 1.0f;
    bool fbSide = eye < 0 && s->mode == MODE_FB && s->fbSide;
    bool filters = livePost.denoise > 0 || livePost.sharpen > 0;
    if (filters) for (int i = 0; i < NUM_FX; i++) filters = fxReady(i) && filters;
    bool dither = previewDitherDraws(&livePost) > 0 && fxReady(FX_A) && thrReady();

    if (filters || dither) {
        // Where picture data is
        float r[2][4];
        int nr = 2;
        if (fbSide) fbSideRects(r);
        else { r[0][0] = view.originX; r[0][1] = view.originY; r[0][2] = view.dispW; r[0][3] = view.dispH; nr = 1; }

        // Camera pictures into FX_A: raw when denoising or sharpening
        drawOnFx(FX_A);
        liveRaw = filters;
        liveDither = dither;
        useTexture(false);
        quad(0, 0, screenW, TOP_H, 0x000000);   // clear in draw order, both eyes share the images
        drawCameraImages(s, eye);
        liveRaw = false;

        int cur = FX_A;   
        if (filters) {
            if (livePost.denoise > 0) cur = denoisePasses(cur, r, nr);
            if (livePost.sharpen > 0) cur = sharpenPasses(cur, r, nr);
            // back into FX_A for dithering or straight into display otherwise
            if (dither) { int toned = fxOther(cur, -1); drawOnFx(toned); tonePass(cur, r, nr); cur = toned; }
            else { drawOnScreen(t); tonePass(cur, r, nr); }
        }
        if (dither) {
            drawOnScreen(t);
            ditherPass(cur, r, nr);
        }
        liveDither = false;
    } else {
        drawOnScreen(t);
        drawCameraImages(s, eye);
    }
    useTexture(false);

    if (fbSide) { drawIcons(px, !drawMonitor(px)); drawStatus(); return; }
 
    // Anything outside our region gets masked
    float right = view.originX + view.dispW;
    if (view.originY > 0.0f) {
        quad(0, 0, screenW, view.originY, 0x000000);
        quad(0, view.originY + view.dispH, screenW, TOP_H - view.originY - view.dispH, 0x000000);
    }
    if (view.originX > 0.0f) quad(0, 0, view.originX, TOP_H, 0x000000);
    if (right < screenW) quad(right, 0, screenW - right, TOP_H, 0x000000);

    // White frame around the Front + Back inset
    if (eye < 0 && s->mode == MODE_FB) {
        float ix, iy, iw, ih, b = 1.5f;
        fbInsetRect(&ix, &iy, &iw, &ih);
        quad(ix - b * px, iy - b, iw + 2.0f * b * px, b, 0xFFFFFF);
        quad(ix - b * px, iy + ih, iw + 2.0f * b * px, b, 0xFFFFFF);
        quad(ix - b * px, iy, b * px, ih, 0xFFFFFF);
        quad(ix + iw, iy, b * px, ih, 0xFFFFFF);
    }

    // Set camera indicator when both cameras are set.
    drawIcons(px, !drawMonitor(px));
    drawStatus();
}

void renderFrame(const Settings *s)
{
    if (stDirty && statusReady()) statusDraw();
    if (monDirty) monitorDraw();
    iconsUpdate(s, renderIsWide() ? 2.0f : 1.0f);
    restoreState();
    // get 3D slider states
    if (s->mode == MODE_3D && stereoOn)
    {
        renderView(s, target, 0);
        if (osGet3DSliderState() > 0.0f)
            renderView(s, targetR, 1);
    } else {
        renderView(s, target, -1);
    }
}

// Upload pictures from linear memory.
void renderUploadPictureLinear(const u16 *pic, int stride, int h, int eye)
{
    u16 *staging = stagingGet();
    if (!staging) return;
    if (h > TEX_H) h = TEX_H;
    GSPGPU_FlushDataCache(pic, (u32)stride * h * 2);
    camSize[eye ? 1 : 0] = 0;
    gpuToTex(pic, stride, h, staging, &tex[eye ? 1 : 0]);
}


// Wait until the GPU is done with everything queued, only outside of a frame
// SyndDisplayTransfer should do this, but it doesn't, instead returning when an older transfer has already left
static void gpuDrain(void)
{
    C3D_RenderTargetSetOutput(bottom, GFX_BOTTOM, GFX_LEFT, BOTTOM_TRANSFER_FLAGS);
}

// upload gallery data
void renderUploadPicture(const u16 *pic, int w, int h, int eye)
{
    u16 *staging = stagingGet();
    if (!staging) return;
    if (h > TEX_H) h = TEX_H;
    // Stage both eyes, 1st frame may still be on its way to texture
    gpuDrain();
    for (int y = 0; y < h; y++)
        memcpy(staging + y * TEX_W, pic + y * w, (size_t)w * 2);
    // Only upload rows the picture uses, saves around 1MB
    int rows = (h + 7) & ~7;
    if (rows > TEX_H) rows = TEX_H;
    GSPGPU_FlushDataCache(staging, (u32)TEX_W * rows * 2);
    camSize[eye ? 1 : 0] = 0;
    stageToTex(staging, h, &tex[eye ? 1 : 0]);
}


// Draw image to be viewed
static void drawGallery(C3D_RenderTarget *t, int eye, int vImgW, int vImgH)
{
    C3D_RenderTargetClear(t, C3D_CLEAR_ALL, 0x000000FF, 0);
    C3D_FrameDrawOn(t);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, uLocProjection, &projection);
    float px = renderIsWide() ? 2.0f : 1.0f;
    if (vImgW <= 0 || vImgH <= 0) { useTexture(false); drawMonitor(px); return; }

    float physW, physH;
    if (vImgW * 240 >= vImgH * 400) { physW = 400.0f; physH = 400.0f * vImgH / vImgW; }
    else  { physH = 240.0f; physW = 240.0f * vImgW / vImgH; }
    float w = physW * px, h = physH;
    float x = (400.0f * px - w) / 2.0f, y = (TOP_H - h) / 2.0f;
    float u1 = (float)vImgW / TEX_W, v1 = texV((float)vImgH);

    memset(&livePost, 0, sizeof livePost);
    liveDither = false;
    useTexture(true);
    C3D_TexBind(0, &tex[eye ? 1 : 0]);
    rect(x, y, w, h, u1, v1, 0xFFFFFF, 1.0f);
    useTexture(false);
    drawMonitor(px);
}

void renderBeginFrame(void)
{
    C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
    cmdStart = gpuCmdBuf;
    recFrameBegun();
}

void renderBeginFrameNow(void)
{
    C3D_FrameBegin(0);
    cmdStart = gpuCmdBuf;
    recFrameBegun();
}

// Wait for vblank only if the last frame hasn't been shown, C3D looses 16ms just waiting because of course it does
void renderBeginFrameReady(void)
{
    if (!vbThread) {
        s32 prio = 0x30;
        svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
        vbTick[0] = vbTick[1] = (u32)svcGetSystemTick();
        vbQuit = false;
        vbThread = threadCreate(vbMain, NULL, 4 * 1024, prio - 5, 0, false);
        if (!vbThread) { renderBeginFrame(); return; }
    }
    C3D_FrameBegin(0);   
    u32 shown = (u32)(endTick + (u64)((C3D_GetDrawingTime() + 0.3f) * CPU_TICKS_PER_MSEC));
    if ((s32)(vbTick[0] - shown) < 0 || (s32)(vbTick[1] - shown) < 0) C3D_FrameSync();
    cmdStart = gpuCmdBuf;
    recFrameBegun();
}

// Draw bottom screen
void renderBeginUi(void)
{
    C2D_Prepare();
    C2D_TargetClear(bottom, C2D_Color32(0, 0, 0, 0xFF));
    C2D_SceneBegin(bottom);
    uiDrawn = true;
}


// Check 2D VBuff is inside renderInit area
static bool c2dBracketOk(void)
{
    if (c2dOk < 0) {
        c2dOk = 0;
        C3D_BufInfo *bi = C3D_GetBufInfo();
        if (bi && bi->bufCount >= 1 && c2dLo && c2dHi && c2dHi > c2dLo && (size_t)(c2dHi - c2dLo) <= 2u * 1024 * 1024) {
            u32 v = bi->base_paddr + bi->buffers[0].offset, lo = osConvertVirtToPhys(c2dLo), hi = osConvertVirtToPhys(c2dHi);
            if (lo && hi && v >= lo && v < hi) c2dOk = 1;
        }
    }
    return c2dOk == 1;
}

// C2D wont tell how many buffers a frame used, so instead get its context
typedef struct {
    float pos[3], texcoord[2], ptcoord[2];
    u32 color;
} C2dVertex;
typedef struct {
    DVLB_s *shader;
    shaderProgram_s program;
    C3D_AttrInfo attrInfo;
    C3D_BufInfo bufInfo;
    C3D_ProcTex ptBlend, ptCircle;
    C3D_ProcTexLut ptBlendLut, ptCircleLut;
    u32 sceneW, sceneH;
    C2dVertex *vtxBuf;
    u16 *idxBuf;
    size_t vtxBufSize, vtxBufPos;
    size_t idxBufSize, idxBufPos;
} C2dContext;
extern C2dContext __C2Di_Context __attribute__((weak));

// Only flush text rendered, false if the frame changes
static bool c2dFlushUsed(void)
{
    const C2dContext *c = &__C2Di_Context;
    if (!c || !c2dLo || c2dHi <= c2dLo) return false;
    const u8 *v = (const u8 *)c->vtxBuf, *i = (const u8 *)c->idxBuf;
    if (c->vtxBufSize != 4 * C2D_DEFAULT_MAX_OBJECTS || c->idxBufSize != 6 * C2D_DEFAULT_MAX_OBJECTS) return false;
    if (c->vtxBufPos > c->vtxBufSize || c->idxBufPos > c->idxBufSize) return false;
    if (v < c2dLo || v + c->vtxBufSize * sizeof(C2dVertex) > c2dHi) return false;
    if (i < c2dLo || i + c->idxBufSize * sizeof(u16) > c2dHi) return false;
    if (c->vtxBufPos) camFlush(v, (u32)(c->vtxBufPos * sizeof(C2dVertex)));
    if (c->idxBufPos) camFlush(i, (u32)(c->idxBufPos * sizeof(u16)));
    return true;
}


// Have to modify this for 2D as their buffers are seperate. 
void renderEndFrame(void)
{
    if (uiDrawn && !c2dBracketOk()) {
        C3D_FrameEnd(0);
    } else {
    // Only write draw buffers and CMD List
    if (uiDrawn && !c2dFlushUsed()) camFlush(c2dLo, (u32)(c2dHi - c2dLo));
    if (cmdStart) {
        u32 words = (u32)(gpuCmdBuf - cmdStart) + gpuCmdBufOffset;
        GSPGPU_FlushDataCache(cmdStart, words * 4);
    }
    C3D_FrameEnd(GX_CMDLIST_FLUSH);
    }
    endTick = svcGetSystemTick();
    staged = NULL;
    uiDrawn = false;
    cmdStart = NULL;
}

// There was a set of texture renders, its gone now

// Shrink camera frames on the GPU. 
// RGB565 -> tiled RGB8 -> linear
#define DS_TO_TILED (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(1) | GX_TRANSFER_RAW_COPY(0) | \
    GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB565) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) | \
    GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))
#define DS_SHRINK (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) | \
    GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB565) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) | \
    GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_XY))



void renderDownscale(const u16 *cam, int w, int h, int factor, u16 *tmp, u16 *half, u16 *out)
{
    // camStaging free after uploads
    const bool vram = camStaging != NULL, there = vram && staged == cam;
    if (vram) { tmp = camStaging; half = camStaging + (size_t)w * h; stageDirty = true; }
    staged = NULL;
    u32 full = GX_BUFFER_DIM(w, h), hd = GX_BUFFER_DIM(w / 2, h / 2);
    // Use upload if we just finished, if not then this is similar enough
    if (!there) C3D_SyncDisplayTransfer((u32 *)cam, full, (u32 *)tmp, full, vram ? TEXTURE_TRANSFER_FLAGS : DS_TO_TILED);
    if (factor != 4) {
        C3D_SyncDisplayTransfer((u32 *)tmp, full, (u32 *)out, full, DS_SHRINK);
        return;
    }
    C3D_SyncDisplayTransfer((u32 *)tmp, full, (u32 *)half, full, DS_SHRINK);
    C3D_SyncDisplayTransfer((u32 *)half, hd, (u32 *)tmp, hd, DS_TO_TILED);
    C3D_SyncDisplayTransfer((u32 *)tmp, hd, (u32 *)out, hd, DS_SHRINK);
}

bool renderShrinkInVram(void) { return camStaging != NULL; }

bool renderStereoOn(void) { return stereoOn; }

// Gallery picture
void renderGallery(int w, int h)
{
    if (monDirty) monitorDraw();
    restoreState();
    drawGallery(target, 0, w, h);
    if (stereoOn && osGet3DSliderState() > 0.0f) drawGallery(targetR, 1, w, h);
}

// I see you by the door
// So, just walk through
// Don't take too long
// Everything you said, youll find it there
// In our future

// For Ray
// Thanks for all the memories
