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
#include "vshader_shbin.h"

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

#define RGB565(r, g, b) (u16)(((r) << 11) | ((g) << 5) | (b))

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

//White pears but yellow and red in the eye
// Settings
typedef struct {
    int  cam, size, rate, wb;
    int  exposure; 
    bool wide, autoExp, noise;
} Settings;

//THrough a mirror, inverted is made right
// Menu items
enum { M_CAM, M_SIZE, M_WIDE, M_AE, M_EXP, M_WB, M_RATE, M_NOISE, M_COUNT };
static const char *MENU_LABELS[M_COUNT] = {
    "Camera", "Resolution", "Top screen", "Auto exposure",
    "Exposure", "White balance", "Frame rate", "Noise filter",
};

static bool canWide = true;
static int wrap(int v, int n) { return ((v % n) + n) % n; }

//Leave your insides by the door
// Camera memmory allocation
// Errors for outer cameras
static Handle errEvent[2];
static Handle camRecv = 0; // Frame recieved events
static int camRecvIdx = 0; // Buffer which pending frame is written to
static u16 *bufs[2]; // Number of buffers
static u32 unitBytes = 0;

//Push the fingers through the surface into the wet
static void applyImageSettings(const Settings *s)
{
    // 3DS is weird, but basically auto exposure enabled makes settings more so a bias, while disabling it just locks to whatever
    u32 sel = CAMS[s->cam].select;
    CAMU_SetAutoExposure(sel, s->autoExp);
    CAMU_SetExposure(sel, (s8)s->exposure);
    CAMU_SetWhiteBalance(sel, WBS[s->wb].wb);
    CAMU_SetAutoWhiteBalance(sel, s->wb == 0);
    CAMU_SetNoiseFilter(sel, s->noise);
}

static void cancelReceive(void)
{
    if (camRecv) { svcCloseHandle(camRecv); camRecv = 0; }
}

//You've always been the new you
static void armReceive(const Settings *s, int idx)
{
    const SizeOpt *z = &SIZES[s->size];
    CAMU_SetReceiving(&camRecv, bufs[idx], CAMS[s->cam].port, (u32)z->w * z->h * 2, (s16)unitBytes);
    camRecvIdx = idx;
}

//You want this to be true
// Call whenever any RES/FPS change occurs to reconfigure cameras
static void restartStream(const Settings *s)
{
    const CamOpt *c = &CAMS[s->cam];
    const SizeOpt *z = &SIZES[s->size];

    cancelReceive();
    CAMU_StopCapture(PORT_BOTH);
    CAMU_Activate(SELECT_NONE);
 
    CAMU_SetSize(c->select, z->size, CONTEXT_A);
    CAMU_SetOutputFormat(c->select, OUTPUT_RGB_565, CONTEXT_A);
    CAMU_SetFrameRate(c->select, RATES[s->rate].fr);
    CAMU_SetTrimming(c->port, false);
    CAMU_GetMaxBytes(&unitBytes, z->w, z->h);
    CAMU_SetTransferBytes(c->port, unitBytes, z->w, z->h);
 
    CAMU_Activate(c->select);
    applyImageSettings(s);
    CAMU_ClearBuffer(c->port);
    CAMU_StartCapture(c->port);
    armReceive(s, 0);
}

// Wait fuck we have a GPU. fahhhhh
static DVLB_s *vshDvlb;
static shaderProgram_s program;
static int uLocProjection;
static C3D_Mtx projection;
static C3D_RenderTarget *target = NULL;
static C3D_Tex tex[2]; //2x buffer
static int texIdx = 0; //currently read texture
static u16 *staging; //camera frame
static float screenW = 400.0f;
static float dispX, dispY, dispW, dispH;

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

    // Create and configure textures
    for (int i = 0; i < 2; i++)
    {
        C3D_TexInit(&tex[i], TEX_W, TEX_H, GPU_RGB565);
        C3D_TexSetFilter(&tex[i], GPU_LINEAR, GPU_LINEAR);  
        C3D_TexSetWrap(&tex[i], GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    }

    staging = linearAlloc(TEX_W * TEX_H * 2);
    memset(staging, 0, TEX_W * TEX_H * 2);
    GSPGPU_FlushDataCache(staging, TEX_W * TEX_H * 2);
 
    createTarget(wide);
}

static void gpuExit(void)
{
    linearFree(staging);
    C3D_TexDelete(&tex[0]);
    C3D_TexDelete(&tex[1]);
    C3D_RenderTargetDelete(target);
    shaderProgramFree(&program);
    DVLB_Free(vshDvlb);
    C3D_Fini();
}



//We stand around you while you dream

//You can almost hear our words but you forget
// Comp layouts
static void computeLayout(const Settings *s)
{
    const SizeOpt *z = &SIZES[s->size];
    float px = s->wide ? 2.0f : 1.0f;
    float physW, physH;
    if (z->w * 240 >= z->h * 400) 
    { physW = 400.0f; physH = 400.0f * z->h / z->w; }
    else                          
    { physH = 240.0f; physW = 240.0f * z->w / z->h; }
 
    dispW = physW * px;
    dispH = physH;
    dispX = (400.0f * px - dispW) / 2.0f;
    dispY = (TOP_H - dispH) / 2.0f;

}

//This happens more and more now
// Copy cam frame into texture
static void uploadFrame(const u16 *cam, const Settings *s)
{
    const SizeOpt *z = &SIZES[s->size];
    GSPGPU_InvalidateDataCache(cam, (u32)z->w * z->h * 2); // Camera DMA 

    for (int y = 0; y < z->h; y++)
        memcpy(staging + y * TEX_W, cam + y * z->w, z->w *2);
    GSPGPU_FlushDataCache(staging, TEX_W * z->h * 2);

    texIdx ^= 1; // Texture not in use
    C3D_SyncDisplayTransfer((u32 *)staging, GX_BUFFER_DIM(TEX_W, TEX_H), (u32 *)tex[texIdx].data, GX_BUFFER_DIM(TEX_W, TEX_H), TEXTURE_TRANSFER_FLAGS);
}

//You gave us the permission in your regulations
static void vtx(float x, float y, float u, float v, u32 rgb)
{
    C3D_ImmSendAttrib(x, y, 0.5f, 1.0f);
    C3D_ImmSendAttrib(u, v, 0.0f, 0.0f);
    C3D_ImmSendAttrib(((rgb >> 16) & 0xFF) / 255.0f, ((rgb >> 8) & 0xFF) / 255.0f, (rgb & 0xFF) / 255.0f, 1.0f);

}

//We wait in the stains
static void quad(float x, float y, float w, float h, float u0, float v0, float u1, float v1, u32 rgb)
{
    C3D_ImmDrawBegin(GPU_TRIANGLE_STRIP);
    vtx(x, y, u0, v0, rgb);
    vtx(x, y + h, u0, v1, rgb);
    vtx(x + w, y, u1, v0, rgb);
    vtx(x + w, y + h, u1, v1, rgb);
    C3D_ImmDrawEnd();
}

static void useTexture(bool textured)
{
    C3D_TexEnv *env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, textured ? GPU_TEXTURE0 : GPU_PRIMARY_COLOR, 0, 0);
    C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
}


//The Word that describes this is redacted
static void renderFrame(const Settings *s)
{
    const SizeOpt *z = &SIZES[s->size];
 
    //get/clear render targets
    C3D_RenderTargetClear(target, C3D_CLEAR_ALL, 0x000000FF, 0);
    C3D_FrameDrawOn(target);
    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, uLocProjection, &projection);
 
    // Camera image
    float u1   = (float)z->w / TEX_W;
    float vTop = 1.0f - (float)z->h / TEX_H;
    float vBot = 1.0f;
    C3D_TexBind(0, &tex[texIdx]);
    useTexture(true);
    quad(dispX, dispY, dispW, dispH, 0.0f, vTop, u1, vBot, 0xFFFFFF);
 
    // Camera indicator
    useTexture(false);
    float px = s->wide ? 2.0f : 1.0f;
    for (int k = 0; k < NUM_CAMS; k++) {
        u32 c = (k == s->cam) ? CAMS[k].color : 0x283228;
        quad((6 + k * 15) * px, 6.0f, 12.0f * px, 12.0f, 0, 0, 0, 0, c);
    }
}
 



//Repeat the word
//The name of the sound
// Menu shit
static void valueText(const Settings *s, int item, char *out, size_t n)
{
    switch (item) 
    {
    case M_CAM:  snprintf(out, n, "%s", CAMS[s->cam].name); break;
    case M_SIZE:  snprintf(out, n, "%s", SIZES[s->size].name); break;
    case M_WIDE:  snprintf(out, n, "%s", s->wide ? "800px (wide)" : "400px");

    if (!canWide) snprintf(out, n, "400px (800px does not work on 2DS)"); break;

    case M_AE:  snprintf(out, n, "%s", s->autoExp ? "On" : "Off"); break;
    case M_EXP:  snprintf(out, n, "%+d", s->exposure); break;
    case M_WB:  snprintf(out, n, "%s", WBS[s->wb].name); break;
    case M_RATE:  snprintf(out, n, "%s", RATES[s->rate].name); break;
    case M_NOISE:  snprintf(out, n, "%s", s->noise ? "On" : "Off"); break;
    }
}

//It resonates in your house
// Draw the actual menu
static void drawMenu(const Settings *s, int sel)
{
    consoleClear();
    printf("\x1b[1;1H Polaris-3DS  -  \x1b[33m%s\x1b[0m\n\n", CAMS[s->cam].name);
    for (int i = 0; i < M_COUNT; i++) {
        char v[40];
        valueText(s, i, v, sizeof v);
        printf("%s %-14s %s\x1b[0m\n", i == sel ? "\x1b[36m>" : " ", MENU_LABELS[i], v);
    }
    printf("\n Up/Down: select   Left/Right: change\n");
    printf(" Y: next camera    X: 400/800px\n");
    printf(" START: quit\n\n");
}

//After the song, time for applause
// True if streams need a restart
static bool changeSetting(Settings *s, int item, int dir)
{
    switch (item) {
    case M_CAM:   s->cam  = wrap(s->cam + dir, NUM_CAMS);   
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
        createTarget(s->wide);
        computeLayout(s);
        return false;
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
 
    printf("\x1b[22;1H Display: %2d fps  CPU/frame: %5.2f ms \n", fps, cpuMs);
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

    Settings s = { .cam = 0, .size = 0, .rate = 0, .wb = 0, .exposure = 0, .wide = canWide, .autoExp = true, .noise = true };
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

    bufs[0] = linearAlloc(MAX_CAM_W * MAX_CAM_H * 2);
    bufs[1] = linearAlloc(MAX_CAM_W * MAX_CAM_H * 2);
    CAMU_GetBufferErrorInterruptEvent(&errEvent[0], PORT_CAM1);
    CAMU_GetBufferErrorInterruptEvent(&errEvent[1], PORT_CAM2);
 
    computeLayout(&s);
    restartStream(&s);
 
    int menuSel = 0;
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
 
        bool redraw = false, restart = false;
        if (kDown & KEY_DUP)    { menuSel = wrap(menuSel - 1, M_COUNT); redraw = true; }
        if (kDown & KEY_DDOWN)  { menuSel = wrap(menuSel + 1, M_COUNT); redraw = true; }
        if (kDown & KEY_DLEFT)  { restart |= changeSetting(&s, menuSel, -1); redraw = true; }
        if (kDown & KEY_DRIGHT) { restart |= changeSetting(&s, menuSel, +1); redraw = true; }
        if (kDown & KEY_Y)      { restart |= changeSetting(&s, M_CAM, +1);   redraw = true; }
        if (kDown & KEY_X)      { restart |= changeSetting(&s, M_WIDE, +1);  redraw = true; }
        if (restart) restartStream(&s);
        if (redraw)  drawMenu(&s, menuSel);


        // wait for a frame or a buffer error
        int portIdx = (CAMS[s.cam].port == PORT_CAM1) ? 0 : 1;
        Handle wait[2] = { errEvent[portIdx], camRecv };
        s32 which = -1;
        u64 w0 = svcGetSystemTick();
        Result r = svcWaitSynchronizationN(&which, wait, 2, false, 300000000ULL);
        idleTicks += svcGetSystemTick() - w0; 

        // timeouts only restart if nothing responds at all
        if (r != 0) {                      
            if (++timeouts > 3) {          
                restartStream(&s);
                timeouts = 0;
            }
            continue;
        }
        timeouts = 0;
 
        // buffer errors force a restart/recalibration
        if (which == 0) {                
            svcClearEvent(errEvent[portIdx]);
            restartStream(&s);
            continue;
        }
   
        // Frame ready
        svcCloseHandle(camRecv);
        camRecv = 0;
        int ready = camRecvIdx;
        armReceive(&s, ready ^ 1);
 
        u64 t0 = svcGetSystemTick();
        uploadFrame(bufs[ready], &s);
 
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

    cancelReceive();
    CAMU_StopCapture(PORT_BOTH);
    CAMU_Activate(SELECT_NONE);
    svcCloseHandle(errEvent[0]);
    svcCloseHandle(errEvent[1]);
    camExit();
    linearFree(bufs[0]);
    linearFree(bufs[1]);
    gpuExit();
    gfxExit();
    return 0;
}