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

// Cam maxes out at 640x480.
//Fair warning
//This ones going to be weirder than usual
//Can't be helped
#define MAX_CAM_W 640
#define MAX_CAM_H 480
#define TOP_H 240
#define TEX_W 1024
#define TEX_H 512

#define RGB565(r, g, b) (u16)(((r) << 11) | ((g) << 5) | (b))

//You called me, so here I am
// Render targets

// Option tables

// What camera is active. Either Outer L/R or innter cam
typedef struct{ const char *name; u32 select; u32 port; u16 color; } CamOpt;
static const CamOpt CAMS[] = 
{
    { "Outer 1", SELECT_OUT1, PORT_CAM1, RGB565(31, 10, 10) }, //Red Badge
    { "Outer 2", SELECT_OUT2, PORT_CAM2, RGB565(31, 40, 0) }, //Amber Badge
    { "Inner", SELECT_IN1, PORT_CAM1, RGB565(0, 40, 31) }, //Blue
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

//We stand around you while you dream
// Draw elements
// Scaling values
static u16 xLut[800];        // screen column to source x
static u32 yLut[TOP_H];      // screen row to offset (y x width)
static int dispW, dispH, xOff, yOff, screenW;
static int needClear = 0;  // FBs to clear

//You can almost hear our words but you forget
// Comp layouts
static void computeLayout(const Settings *s)
{
    const SizeOpt *z = &SIZES[s->size];
    // Scale factor for 800px
    int px = s->wide ? 2 : 1;
    screenW = 400 * px;

    // Fit into 400px without destroying aspect ratio.
    int physW, physH;
    if (z->w * 240 >= z->h * 400) 
    {
        physW = 400; physH = z->h * 400 / z->w;
    }
    else 
    {
        physH = 240; physW = z->w * 240 / z->h;
    }
    dispW = physW * px;
    dispH = physH;
    xOff = (screenW - dispW) / 2;
    yOff = (TOP_H - dispH) / 2;

    for (int i = 0; i < dispW; i++) xLut[i] = (u16)(i * z->w / dispW);
    for (int j = 0; j < dispH; j++) yLut[j] = (u32)(j * z->h / dispH) * z->w;
    needClear = 2;
}

//This happens more and more now
static u16 *topFramebuffer(void)
{
    u16 w, h;
    return (u16 *)gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &w, &h);
}


//You gave us the permission in your regulations
// Rotate FB
static void fillRect(u16 *fb, int x0, int y0, int w, int h, u16 c)
{
    for (int x = x0; x < x0 + w; x++) {
        u16 *col = fb + x * TOP_H + (TOP_H - 1);
        for (int y = y0; y < y0 + h; y++) col[-y] = c;
    }
}

//We wait in the stains
// Make little goofy colored squares as indicators
static void drawBadge(u16 *fb, const Settings *s)
{
    int px = s->wide ? 2 : 1;
    for (int k = 0; k < NUM_CAMS; k++) {
        u16 c = (k == s->cam) ? CAMS[k].color : RGB565(5, 10, 5);
        fillRect(fb, (6 + k * 15) * px, 6, 12 * px, 12, c);
    }
}


//The Word that describes this is redacted
// Draw frames
static void drawFrame(const u16 *src, const Settings *s)
{
    u16 *fb = topFramebuffer();
    if (needClear > 0) { memset(fb, 0, screenW * TOP_H * 2); needClear--; }
 
    for (int i = 0; i < dispW; i++) {
        u16 *col = fb + (xOff + i) * TOP_H + (TOP_H - 1 - yOff);
        const u16 *srcCol = src + xLut[i];
        for (int j = 0; j < dispH; j++) col[-j] = srcCol[yLut[j]];
    }
    drawBadge(fb, s);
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
    printf("\x1b[1;1H 3DS Camera  -  \x1b[33m%s\x1b[0m\n\n", CAMS[s->cam].name);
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
static void printStats(int fps, double cpuBusy, double drawMs)
{
    // Ram
    s64 appUsed = osGetMemRegionUsed(MEMREGION_APPLICATION);
    s64 appSize = osGetMemRegionSize(MEMREGION_APPLICATION);
    // Heap, FB usage
    unsigned long linFree  = (unsigned long)linearSpaceFree();
    // VRAM
    unsigned long vramFree = (unsigned long)vramSpaceFree();
    // In use display.
    struct mallinfo mi = mallinfo();
 
    printf("\x1b[22;1H Display: %2d fps   Draw: %5.2f ms   \n", fps, drawMs);
    printf(" CPU (app thread): %5.1f%%           \n", cpuBusy < 0 ? 0 : cpuBusy);
    printf(" GPU: idle (frames drawn by CPU)     \n");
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
    gfxInit(GSP_RGB565_OES, GSP_RGB565_OES, false);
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

    if (R_FAILED(camInit())) {
        printf("camInit failed. Press START.\n");
        while (aptMainLoop()) {
            hidScanInput();
            if (hidKeysDown() & KEY_START) break;
            gspWaitForVBlank();
        }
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
    u64 idleTicks = 0, drawTicks = 0;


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
 
        drawFrame(bufs[ready], &s);
        gfxFlushBuffers();
        gfxSwapBuffers();
        gspWaitForVBlank();

        //Fps counter
        frames++;
        u64 now = osGetTime();
        if (now - lastFps >= 1000) {
            u64 tick = svcGetSystemTick();
            double elapsed = (double)(tick - lastTick);
            int fps = (int)(frames * 1000 / (now - lastFps));
            double busy = 100.0 * (1.0 - (double)idleTicks / elapsed);
            double drawMs = frames ? (double)drawTicks / CPU_TICKS_PER_MSEC / frames : 0.0;
            printStats(fps, busy, drawMs);
            frames = 0;
            lastFps = now;
            lastTick = tick;
            idleTicks = drawTicks = 0;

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
    gfxExit();
    return 0;
}