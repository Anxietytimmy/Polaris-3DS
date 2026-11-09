// Man homebrew kind of fucking stinks now but we ball
// Welcome to I have ADHD and can't care, have a 3DS camera app that I can't test
// I need money man, but the only odd one out is the 2DS which I need a camera for so...
// And a N3DS regular but fuck it we ball.

#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Cam maxes out at 640x480.
#define CAM_W 640
#define CAM_H 480
// Allocation for camera data
#define CAM_BYTES (CAM_W * CAM_H * 2)
// Display res
#define TOP_W 800
#define TOP_H 240

// Average pixels so 800px isn't fucked
static inline u16 avg565(u16 a, u16 b)
{
    return ((a & 0xF7DE) >> 1) + ((b & 0xF7DE) >> 1);
}

//Add bars and stretch properly
static void blitToTop(const u16 *cam)
{
    u16 fbW, fbH;

    u16 *fb = (u16 *)gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &fbW, &fbH);
    memset(fb, 0, TOP_W * TOP_H * 2);

    // Sets a 80px bar on each side so 640x240 when active.
    const int xOff = (TOP_W - CAM_W) / 2;
    for (int y = 0; y < TOP_H; y++) 
    {
        const u16 *row0 = cam + (y * 2) * CAM_W;
        const u16 *row1 = row0 + CAM_W;
        for (int x = 0; x < CAM_W; x++)
        {
            int sx = x + xOff;
            fb[sx * TOP_H + (TOP_H - 1 - y)] = avg565(row0[x], row1[x]);
        }
    }
}

static void restartCapture(u32 select)
{
    CAMU_StopCapture(PORT_CAM1);
    CAMU_Activate(select);
    CAMU_ClearBuffer(PORT_CAM1);
    CAMU_StartCapture(PORT_CAM1);
}

// Fucking hell main what the FUCK is a main
int main(void)
{
    // Init FB to store camera
    gfxInit(GSP_RGB565_OES, GSP_RGB565_OES, false);
    // Set 800px, 2DS users get told skill issue until later the next hour
    gfxSetWide(true);                
    consoleInit(GFX_BOTTOM, NULL);

    cfguInit();
    u8 model = 0;
    CFGU_GetSystemModel(&model);
    cfguExit();
    if (model == CFG_MODEL_2DS)
        printf("800px mode isn't supported\non 2DS.\n\n");
        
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

    // Configure cameras as equal with 640x480 at 30hz
    CAMU_SetSize(SELECT_ALL, SIZE_VGA, CONTEXT_A);
    CAMU_SetOutputFormat(SELECT_ALL, OUTPUT_RGB_565, CONTEXT_A);
    CAMU_SetFrameRate(SELECT_ALL, FRAME_RATE_30);
    CAMU_SetNoiseFilter(SELECT_ALL, true);
    CAMU_SetAutoExposure(SELECT_ALL, true);
    CAMU_SetAutoWhiteBalance(SELECT_ALL, true);
    CAMU_SetTrimming(PORT_CAM1, false);

    u32 unit = 0;
    CAMU_GetMaxBytes(&unit, CAM_W, CAM_H);
    CAMU_SetTransferBytes(PORT_CAM1, unit, CAM_W, CAM_H);
 
    // Allocate camera memory and configure properly
    u16 *buf = malloc(CAM_BYTES);
    u32 select = SELECT_OUT1;
    restartCapture(select);
 
    printf("800px Camera demo, for now anyway\n");
    printf("A: switch camera   START: quit\n");

    // CNTRL 
    // Fair warning, this one is going to be weirder than usual
    // Can't be helped.
    while (aptMainLoop()) {
        hidScanInput();
        u32 kDown = hidKeysDown();
        if (kDown & KEY_START) break;
        if (kDown & KEY_A) {
            select = (select == SELECT_OUT1) ? SELECT_IN1 : SELECT_OUT1;
            restartCapture(select);
        }

        // Wait 300ms max for a frame from cameras
        Handle recv = 0;
        CAMU_SetReceiving(&recv, buf, PORT_CAM1, CAM_BYTES, (s16)unit);
        Result r = svcWaitSynchronization(recv, 300000000ULL);
        svcCloseHandle(recv);
        // If cameras time out, reconfigure
        if (r != 0) {                
            restartCapture(select);
            continue;
        }
        blitToTop(buf);
        gfxFlushBuffers();
        gfxSwapBuffers();
        gspWaitForVBlank();
    }
 
    CAMU_StopCapture(PORT_CAM1);
    CAMU_Activate(SELECT_NONE);
    camExit();
    free(buf);
    gfxExit();
    return 0;
}