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
#include "layout.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <math.h>
#include <sys/stat.h>
#include "vshader_shbin.h"
#include "workers.h"
#include "ui.h"
#include "livealign.h"
#include "ramstore.h"
#include "config.h"
#include "framerec.h"
#include "led.h"
#include "gifsave.h"
#include "thumbs.h"
#include "irled.h"
#include "hfr.h"
#include "hfralign.h"
#include "campump.h"
#include "camgate.h"

#define UI_WAIT_NS 16666667ULL
#define CAM_STALL_MS 1500
// Buffer errors in a row before a restart
#define CAM_ERRORS_RESTART 4
#define HFR_POLL_NS 1000000LL
#define REC_MSG_MS 250
// Time Auto exposure is on before disabling in HFR mode
#define HFR_AE_SETTLE_MS 1000
#define HFR_EXPOSURE -5

// log stages of live alignment
#define STEP(fmt, a, b) do { if (LIVE_DEBUG_LOG && liveDbgFrames > 0) liveAlignLog(fmt, a, b); } while (0)


//Fair warning
//This ones going to be weirder than usual
//Can't be helped

//You called me, so here I am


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

// Buffer for direct writes
static u16 *armed[2], *ready[2];
static bool armedRec[2], readyRec[2];   
static bool fresh[2];
// 3rd buffer only made in dual modes
static u16 *bufs[2][PUMP_BUFS];  
static u32 camOverflows;
static u32 unitBytes = 0;
static int skipFrames[2];
static u32 hfrPend[2], hfrSeq;
static u32 vbEnd[2];
static bool camEarly[2];
static u64 camEarlyTick[2];

static u32 portMask(int p) { return p == 0 ? PORT_CAM1 : PORT_CAM2; }
static int singlePort(const Settings *s) { return CAMS[s->cam].port == PORT_CAM1 ? 0 : 1; }
static u32 activeSelect(const Settings *s) { return s->mode == MODE_FB ? SELECT_IN1_OUT2 : isDual(s) ? SELECT_OUT1_OUT2 : CAMS[s->cam].select; }
static int firstPort(const Settings *s) { return s->mode == MODE_FB ? 1 : (s->swapLR ? 1 : 0); }
static u32 activePorts(const Settings *s) { return isDual(s) ? PORT_BOTH : CAMS[s->cam].port; }

static u64 hfrAeLockAt = 0;

//Push the fingers through the surface into the wet
static void applyImageSettings(const Settings *s)
{
    // 3DS is weird, but basically auto exposure enabled makes settings more so a bias, while disabling it just locks to whatever
    u32 sel = activeSelect(s);
    CAMU_SetAutoExposure(sel, s->autoExp);
    hfrAeLockAt = s->mode == MODE_HFR && s->autoExp ? osGetTime() + HFR_AE_SETTLE_MS : 0;
    CAMU_SetExposure(sel, (s8)s->exposure);
    CAMU_SetWhiteBalance(sel, WBS[s->wb].wb);
    CAMU_SetAutoWhiteBalance(sel, s->wb == 0);
    CAMU_SetNoiseFilter(sel, s->noise && s->mode !=MODE_HFR);
}

// Lock exposure
static void hfrAeUpdate(const Settings *s)
{
    if (!hfrAeLockAt || osGetTime() < hfrAeLockAt) return;
    hfrAeLockAt = 0;
    if (s->mode != MODE_HFR) return;
    u32 sel = activeSelect(s);
    CAMU_SetAutoExposure(sel, false);
    // Set to lowest exposure, otherwise we risk missing 33ms
    CAMU_SetExposure(sel, HFR_EXPOSURE);
}


// Buffer and stream restarts since the last good frame
static int camErrors;     
static int camRestarts;   

static void cancelReceive(void)
{
    pumpStop();
    for (int p = 0; p < 2; p++)
        if (camRecv[p]) {svcCloseHandle(camRecv[p]); camRecv[p] = 0; }
}

// Wait for transfers to finish
static void finishReceives(void)
{
    pumpStop();
    Handle h[2];
    int n = 0;
    for (int p = 0; p < 2; p++) if (camRecv[p]) h[n++] = camRecv[p];
    if (n) {
        s32 which;
        svcWaitSynchronizationN(&which, h, n, true, 250000000LL);   
    }
    cancelReceive();
}

// wait for camptures to complete from camera for about 100ms
static void waitCaptureIdle(void)
{
    for (int i = 0; i < 50; i++) {
        bool b1 = false, b2 = false;
        CAMU_IsBusy(&b1, PORT_CAM1);
        CAMU_IsBusy(&b2, PORT_CAM2);
        if (!b1 && !b2) break;
        svcSleepThread(2000000LL);
    }
}


//You've always been the new you
static void armInto(const Settings *s, int p, u16 *buf)
{
    const SizeOpt *z = &SIZES[s->size];
    camGateArm(p, true);
    CAMU_SetReceiving(&camRecv[p], buf, portMask(p), (u32)z->w * z->h * 2, (s16)unitBytes);
    camGateArm(p, false);
    armed[p] = buf;
    recPin(2 + p, buf);
}

// Ready ports for next frame. Throw into recording or whatever next buffer isn't currently being shown
static void armNext(const Settings *s, int p)
{
    u16 *t = NULL;
    if (armedRec[p]) {
        // If buffers were never filled, reuse buffers or free them if recording is done
        if (recDirect()) t = armed[p];
        else { recDiscard(armed[p]); armedRec[p] = false; }
    }
    if (!t) t = recTarget((u32)SIZES[s->size].w * SIZES[s->size].h * 2);
    if (t) { armedRec[p] = true; armInto(s, p, t); return; }
    armInto(s, p, ready[p] == bufs[p][0] ? bufs[p][1] : bufs[p][0]);
}

// Take finished frames, reset port
static void takeFrame(const Settings *s, int p)
{
    // Clear unrecorded memory
    if (readyRec[p]) recDiscard(ready[p]);   
    ready[p] = armed[p];
    readyRec[p] = armedRec[p];
    armedRec[p] = false;
    recPin(p, ready[p]);
    armNext(s, p);
}

//You want this to be true
// Drop errors which occur when cameras are stopped, then capture
static void startPorts(u32 ports)
{
    svcClearEvent(errEvent[0]);
    svcClearEvent(errEvent[1]);
    CAMU_ClearBuffer(ports);
    CAMU_StartCapture(ports);
}

// Used in modes where 2 cameras -> one frame
static bool pumpMode(const Settings *s) { return isDual(s) && s->mode != MODE_HFR; }

// Third buffer, given back in the other modes. Cameras have to be off
static void pumpBuffers(bool want)
{
    for (int p = 0; p < 2; p++) {
        u16 **b = &bufs[p][PUMP_BUFS - 1];
        if (want && !*b) {
            *b = linearAlloc(MAX_CAM_W * MAX_CAM_H * 2);
            if (*b) GSPGPU_InvalidateDataCache(*b, MAX_CAM_W * MAX_CAM_H * 2);
        } else if (!want && *b) {
            if (ready[p] == *b) { ready[p] = NULL; recPin(p, NULL); }
            if (armed[p] == *b) { armed[p] = NULL; recPin(2 + p, NULL); }
            recDiscard(*b);   // waits for the GPU
            *b = NULL;
        }
    }
}

// Hand the running receives over
static void pumpBegin(const Settings *s)
{
    if (!pumpMode(s)) return;
    PumpSetup su = { bufs, armed, ready, camRecv, errEvent, skipFrames, (u32)SIZES[s->size].w * SIZES[s->size].h * 2, (s16)unitBytes };
    pumpStart(&su);
}

// Call whenever any RES/FPS change occurs to reconfigure cameras
// If using both cameras, then capture both
// Inner and outer cams need to be specifically synced as well
static void syncCams(const Settings *s)
{
    if (s->mode == MODE_FB) CAMU_SynchronizeVsyncTiming(SELECT_IN1, SELECT_OUT2);
    else if (isDual(s) && s->mode != MODE_HFR) CAMU_SynchronizeVsyncTiming(SELECT_OUT1, SELECT_OUT2);
}

// If syncs fail, measure our offset and then resync
#define SYNC_APART_US 4000
#define SYNC_TRIES 4
#define SYNC_EVERY_MS 700
static int syncTries;
static void syncCheck(const Settings *s)
{
    static u64 last;
    u64 now = osGetTime();
    if (syncTries >= SYNC_TRIES || now - last < SYNC_EVERY_MS || pumpApart() < SYNC_APART_US) return;
    last = now;
    syncTries++;
    syncCams(s);
    pumpApartReset();
}

static void restartStream(const Settings *s)
{

    const SizeOpt *z = &SIZES[s->size];
    u32 sel = activeSelect(s), ports = activePorts(s);

    STEP("restart stream", 0, 0);
    liveAlignCancel();
    STEP("restart: live align cancelled", 0, 0);
    finishReceives();
    STEP("restart: receives finished", 0, 0);
    CAMU_StopCapture(PORT_BOTH);
    waitCaptureIdle();
    CAMU_Activate(SELECT_NONE);
    STEP("restart: cameras stopped", 0, 0);
    pumpBuffers(pumpMode(s));
    workersForCams(true);
    camGateReset();

    CAMU_SetSize(sel, z->size, CONTEXT_A);
    CAMU_SetOutputFormat(sel, OUTPUT_RGB_565, CONTEXT_A);
    // Force 30fps in HFR
    CAMU_SetFrameRate(sel, s->mode == MODE_HFR ? FRAME_RATE_30 : RATES[s->rate].fr);
    CAMU_SetTrimming(ports, false);
    CAMU_GetMaxBytes(&unitBytes, z->w, z->h);
    CAMU_SetTransferBytes(ports, unitBytes, z->w, z->h);
 
    CAMU_Activate(sel);
    applyImageSettings(s);
    // Last, in case the settings above move the timing again
    syncCams(s);
    syncTries = 0;
    startPorts(ports);

    fresh[0] = fresh[1] = false;
    skipFrames[0] = skipFrames[1] = 1;
    for (int p = 0; p < 2; p++) {
        // Unused frames discarded for size changes
        if (armedRec[p]) { recDiscard(armed[p]); armedRec[p] = false; }
        if (isDual(s) || p == singlePort(s)) armNext(s, p);
        else { armed[p] = NULL; recPin(2 + p, NULL); }
    }
    irledRefresh();
    hfrPend[0] = hfrPend[1] = 0;
    camEarly[0] = camEarly[1] =  false;
    if (s->mode == MODE_HFR) hfrReset(svcGetSystemTick());
    pumpBegin(s);
    STEP("restart done", 0, 0);


}

// oi m8
// this kind of ran like ass on o3ds
// If an error occurs only buffer on one port instead of reconfiguring everything
static void recoverPort(const Settings *s, int p)
{
    if (camRecv[p]) { svcCloseHandle(camRecv[p]); camRecv[p] = 0; }
    fresh[p] = false;
    CAMU_ClearBuffer(portMask(p));
    // Before cameras restart, rearm, avoids throwing out frames 
    armNext(s, p); // dont overwrite currently drawn frame
    CAMU_StartCapture(portMask(p));
}


// Because dual locks cameras with vsync, restarting one port will lead to an eventual overflow
// Intsead, restart both at the same time
static void recoverBoth(const Settings *s)
{
    u32 ports = activePorts(s);
    pumpStop();
    CAMU_StopCapture(ports);
    cancelReceive();
    waitCaptureIdle();
    svcClearEvent(errEvent[0]);
    svcClearEvent(errEvent[1]);
    CAMU_ClearBuffer(ports);
    for (int p = 0; p < 2; p++) {
        fresh[p] = false;
        armNext(s, p);
    }
    CAMU_StartCapture(ports);
    pumpBegin(s);
}

// Take frames and close port, rearm if frame is dropped
static bool frameIn(const Settings *s, int p)
{
    svcCloseHandle(camRecv[p]);
    camRecv[p] = 0;
    if (skipFrames[p] > 0) {
        // after restarting throw the first frame
        skipFrames[p]--;
        armNext(s, p);
        return false;
    }
    takeFrame(s, p);
    return true;
}

// Drawing can take long enough to risk an overflow on O3DS
// Between drawing, rearm recieves as soon as its done, handle on main.
static void hfrService(const Settings *s, int skip)
{
    if (s->mode != MODE_HFR) return;
    for (int p = 0; p < 2; p++) {
        if (p == skip || camEarly[p] || !camRecv[p]) continue;
        if (svcWaitSynchronization(camRecv[p], 0) != 0) continue;
        u64 t = svcGetSystemTick();
        if (!frameIn(s, p)) continue;
        camEarly[p] = true;
        camEarlyTick[p] = t;
    }
}




//We stand around you while you dream



//You can almost hear our words but you forget


//This happens more and more now

//You gave us the permission in your regulations


//We wait in the stains

// Follow you into the dark
// Follow you into the dark dark dark dark


//The Word that describes this is redacted

static char alignMsg[48] = "";
// Track what wrote in status last, remove once they no longer apply to the current context
enum { MSG_OTHER, MSG_HFR, MSG_LIVE };
static int msgOwner = MSG_OTHER;
static char msgOwned[sizeof alignMsg];
// Hold messages above live align and HFR lines
#define MSG_HOLD_MS 5000
#define MSG_HOLD_FAIL_MS 10000
static char msgHeld[sizeof alignMsg];
static u64 msgHeldAt;
static void claimMsg(int owner) { msgOwner = owner; memcpy(msgOwned, alignMsg, sizeof alignMsg); msgHeld[0] = '\0'; }
// get time since last msg
static bool statusFree(bool busy)
{
    if (busy) { msgHeld[0] = '\0'; return false; }
    if (!alignMsg[0] || (msgOwner != MSG_OTHER && !strcmp(alignMsg, msgOwned))) return true;
    u64 now = osGetTime();
    if (strcmp(alignMsg, msgHeld)) { memcpy(msgHeld, alignMsg, sizeof alignMsg); msgHeldAt = now; }
    return now - msgHeldAt >= (strstr(alignMsg, "failed") ? MSG_HOLD_FAIL_MS : MSG_HOLD_MS);
}
static void dropStaleMsg(const Settings *s, bool liveOn)
{
    if (msgOwner != MSG_OTHER && strcmp(alignMsg, msgOwned)) msgOwner = MSG_OTHER;
    if ((msgOwner == MSG_HFR && s->mode != MODE_HFR) || (msgOwner == MSG_LIVE && !liveOn)) {
        alignMsg[0] = '\0';
        msgOwner = MSG_OTHER;
    }
}

static void computeLayout(const Settings *s)
{
    layoutCompute(s, renderIsWide());
}

static void doAutoAlign(Settings *s, const u16 *left, const u16 *right)
{
    liveAlignCancel();
    layoutAutoAlign(s, left, right, alignMsg, sizeof alignMsg);
}

// Gallery loads wait a frame, show loading...
enum { GAL_NONE, GAL_OPEN, GAL_SELECT, GAL_TAB };
static int galPending = GAL_NONE;
static int galPendArg = 0;

static int recSaveNext = -1;
static int recSaveFailed = 0;
static char recSaveMsg[48] = "";
static int gifKeyShown = -1;

static void refreshGalleryText(void)
{
    char info[400];
    galleryInfoText(info, sizeof info);
    size_t len = strlen(info);
    if (recSaveNext >= 0) len += snprintf(info + len, sizeof info - len, "Saving to SD %d / %d...\n", recSaveNext, recCount());
    else if (recSaveMsg[0]) len += snprintf(info + len, sizeof info - len, "%s\n", recSaveMsg);
    char gifMsg[64];
    gifStatusText(gifMsg, sizeof gifMsg);
    if (gifMsg[0]  && len < sizeof info) snprintf(info + len, sizeof info - len, "%s\n", gifMsg);
    uiSetGallery(info);
    // Saving progress
    char st[64];
    if (recSaveNext >= 0) snprintf(st, sizeof st, "Saving to SD %d / %d...", recSaveNext, recCount());
    else if (gifBusy()) snprintf(st, sizeof st, "%s", gifMsg);
    else galleryStatusLine(st, sizeof st);
    uiSetGalleryStatus(st);
}

// Selected picture
static int gallerySel(void) { return galPending == GAL_SELECT ? galPendArg : galleryIndex(); }

// Ask for picture i next frame
static void galleryPick(int i)
{
    int count = galleryCount();
    if (count <= 0 || i < 0 || i >= count || i == gallerySel()) return;
    if (galPending == GAL_OPEN || galPending == GAL_TAB) return;   
    galPending = GAL_SELECT;
    galPendArg = i;
    uiSetGalleryStatus("Loading...");
    uiInvalidate();
}

enum { PROMPT_NONE, PROMPT_SAVE, PROMPT_CLEAR };
static bool gifRunning = false;
static int clearGifNum = -1;

// Prompts after recording
static bool recPrompt = false;
static bool promptFromRec = false;
static bool toggleGallery = false;

static void openSavePrompt(void)
{
    char msg[64];
    snprintf(msg, sizeof msg, "Save the %d recorded frames", recCount());
    static const char *const opts[3] = { "As GIF", "Frames to SD", "Cancel" };
    uiPromptOpen(PROMPT_SAVE, msg, opts, 3, 0);
}

static void afterRecording(void)
{
    // Finish live gifs in the background
    if (recCount() <= 0 || recLive()) return;
    recPrompt = true;
    toggleGallery = true;
}


static void startGifSave(const Settings *s)
{
    if (recSaveNext >= 0 || gifBusy() || recCount() == 0) return;
    if (gifStart(s)) gifRunning = true;
    refreshGalleryText();
}

static void startFramesSave(void)
{
    if (recSaveNext >= 0 || gifBusy() || recCount() == 0) return;
    recSaveNext = 0;
    recSaveFailed = 0;
    recSaveMsg[0] = '\0';
    refreshGalleryText();
}

// Drop recorded frames, then display saved contents
static void clearFrames(int gifNum)
{
    thumbsIdle();   
    recClear();
    snprintf(recSaveMsg, sizeof recSaveMsg, "Recorded frames deleted");
    galleryRescan(gifNum);
    if (uiGalleryTab() != GTAB_INFO) uiSetGalleryTab(galleryTab());
    refreshGalleryText();
}

// Saved frames, clear or keep
static void afterSave(const Settings *s, int gifNum, int failed)
{
    if (recCount() == 0 || s->gifClear == CLEAR_NEVER) return;
    if (s->gifClear == CLEAR_ALWAYS) {
        // If some frames failed, retry
        if (!failed) clearFrames(gifNum);  
        return;
    }
    char msg[120];
    snprintf(msg, sizeof msg, "%s\n\nClear the %d frames from RAM?",
             gifNum >= 0 ? "GIF saved." : failed ? "Frames saved, but some failed." : "Frames saved to the SD card.", recCount());
    static const char *const opts[2] = { "Clear", "Keep" };
    clearGifNum = gifNum;
    uiPromptOpen(PROMPT_CLEAR, msg, opts, 2, 1);   // Keep is default
}


static void enterGallery(void)
{
    // Wait in case a picture is still being saved
    waitPhotoThread();   
    finishReceives();
    CAMU_StopCapture(PORT_BOTH);
    waitCaptureIdle();
    CAMU_Activate(SELECT_NONE);
    workersForCams(false);
    camGateReset();
    galPending = GAL_OPEN;
    uiSetGallery("Loading...");
    uiSetGalleryStatus("Loading...");
}



//Repeat the word
//The name of the sound
// Menu shit
#define ON_OFF(b) ((b) ? "On" : "Off")
static void valueText(const Settings *s, int item, char *out, size_t n)
{
    switch (item) 
    {
    case M_MODE: snprintf(out, n, "%s%s", MODE_NAMES[s->mode], s->mode == MODE_3D && !can3D ? " (2DS)" : ""); break;
    case M_CAM: snprintf(out, n, "%s", s->mode == MODE_FB ? "Inner + Outer 2" : isDual(s) ? "Outer 1 + Outer 2" : CAMS[s->cam].name); break;
    case M_SIZE: snprintf(out, n, "%s", SIZES[s->size].name); break;
    case M_WIDE: snprintf(out, n, "%s", s->mode == MODE_3D ? "400px (3D)" : s->wide ? "800px (wide)" : "400px");

    if (!canWide) snprintf(out, n, "400px (Unavailable on 2DS)");
    break;

    case M_AE: snprintf(out, n, "%s", s->mode == MODE_HFR ? (s->autoExp ? "Lock after 1s" : "Off (manual)") : ON_OFF(s->autoExp)); break;
    case M_EXP:
    if (s->mode == MODE_HFR && s->autoExp) snprintf(out, n, "%+d (HFR)", HFR_EXPOSURE); else snprintf(out, n, "%+d", s->exposure);  break;
    case M_WB: snprintf(out, n, "%s", WBS[s->wb].name); break;
    case M_RATE: snprintf(out, n, "%s", s->mode == MODE_HFR ? "30FPS (HFR)" : RATES[s->rate].name); break;
    case M_NOISE: snprintf(out, n, "%s", s->mode == MODE_HFR ? "Off (HFR)" : ON_OFF(s->noise)); break;
    case M_DIST: snprintf(out, n, "%s", layoutAutoOn() ? "Auto (A)" : DISTS[s->dist].name); break;
    case M_FINEX: snprintf(out, n, "%+d px", s->fineX); break;
    case M_CAL: snprintf(out, n, "%s", layoutCalibration() ? CAL_NAMES[s->calMode] : "No data"); break;
    case M_SWAP: snprintf(out, n, "%s", s->swapLR ? "Outer 2" : "Outer 1"); break;
    case M_FMT: snprintf(out, n, "%s", s->png ? "PNG (slow)" : "JPG"); break;
    case M_JPGQ: snprintf(out, n, "%d", s->jpgQuality); break;
    case M_SHUTTER: snprintf(out, n, "%s", ON_OFF(s->shutter)); break;
    case M_SHOTALIGN: snprintf(out, n, "%s", s->alignOnShot ? "On (Dual mode)" : "Off"); break;
    case M_STACK: snprintf(out, n, "%s%s", STACKS[s->stack].name, !s->stack ? "" : s->mode == MODE_DUAL ? " (2 cams)" : s->mode == MODE_SINGLE ? "" : " (n/a)"); break;
    case M_LIVEALIGN: snprintf(out, n, "%s", !liveAlignAvailable() ? "No free core" : ON_OFF(s->liveAlign)); break;
    case M_SAVERAM: snprintf(out, n, "%s", s->saveRam == SAVE_RAM ? "RAM (test)" : "SD card"); break;
    case M_CLEARRAM: { size_t kb = (ramStoreBytes() + recBytes()) / 1024;
        if (!ramStoreCount() && !recCount()) snprintf(out, n, "Nothing stored");
        else snprintf(out, n, "%d pics %d frm %lu.%luMB", ramStoreCount(), recCount(), (unsigned long)(kb / 1024), (unsigned long)(kb % 1024 * 10 / 1024));
        break;
    }
    case M_PCOLOR: snprintf(out, n, "%s", COLORS[s->post.color].name); break;
    case M_PDENOISE: snprintf(out, n, "%s", LEVEL_NAMES[s->post.denoise]); break;
    case M_PSHARP: snprintf(out, n, "%s", LEVEL_NAMES[s->post.sharpen]); break;
    case M_PCONTRAST:
        if (s->post.contrast) snprintf(out, n, "%+d", s->post.contrast);
        else snprintf(out, n, "Normal");
        break;
    case M_PSAT:
        if (COLORS[s->post.color].mono) snprintf(out, n, "n/a (mono)");
        else if (s->post.sat) snprintf(out, n, "%+d", s->post.sat);
        else snprintf(out, n, "Normal");
        break;
    case M_PDITHER: snprintf(out, n, "%s", DITHER_NAMES[s->post.dither]); break;
    case M_RAW: snprintf(out, n, "%s", ON_OFF(s->raw)); break;
    case M_FBVIEW : snprintf(out, n, "%s", s->fbSide ? "Side by side" : "Insert"); break;
    case M_GIFSIZE: snprintf(out, n, "%s", s->gifHalf ? "Half" : "Full"); break;
    case M_GIFCLEAR: snprintf(out, n, "%s", CLEAR_NAMES[s->gifClear < NUM_CLEARS ? s->gifClear : 0]); break;
    case M_IRLED: snprintf(out, n, "%s", ON_OFF(s->irLed)); break;
    case M_HFRALIGN: snprintf(out, n, "%s", ON_OFF(s->hfrAlign)); break;
    case M_LIVEGIF: snprintf(out, n, "%s", s->liveGif ? "On (to SD)" : "Off"); break;
    case M_RECPACK: snprintf(out, n, "%s", ON_OFF(s->recPack)); break;
    case M_MONITOR: snprintf(out, n, "%s", ON_OFF(s->monitor)); break;
    case M_REMEMBER: snprintf(out, n, "%s", s->remember ? "On (saved on exit)" : "Off"); break;

    }
}

// Info tab
static char statsText[560] = "Stats appear after a second\n";
// GIF thread load
static char gifLoadText[48] = "";

static void refreshInfo(const Settings *s)
{
    char out[640];
    size_t len = 0;
    #define ADD(...) do { if (len < sizeof out) len += snprintf(out + len, sizeof out - len, __VA_ARGS__); } while (0)
    int page = uiInfoPage();
    if (page == INFO_HFR) {
        // HFR timing page, only offered in HFR mode
        char h[400];
        hfrInfoText(h, sizeof h);
        ADD("%s", h);
    } else if (page == INFO_STATS) {
        ADD("%s", statsText);
        ADD("Base %.0fmm  f %.0fpx  shift %.0fpx  +%.1f%%\n", layoutBaseLineMm(), focalPx(), currentShift(s), s->mode == MODE_DUAL ? view.extPct : 0.0f);
    } else if (page == INFO_SAVING) {
        ADD("RAM photos %d  (%lu / %lu KB)\n", ramStoreCount(), (unsigned long)(ramStoreBytes() / 1024), (unsigned long)(RAM_MAX_BYTES / 1024));
        const char *timing = photoTimingText();
        char gifT[96];
        gifTimingText(gifT, sizeof gifT);
        ADD("%s", gifLoadText);
        char recMem[96];
        recMemText(recMem, sizeof recMem);
        ADD("%s", recMem);
        if (timing[0] || gifT[0]) ADD("%s%s", timing, gifT);
        else ADD("Timings displayed after saving\n");
        if (recCount() || recActive()) {
            char rs[48];
            recStatusText(rs, sizeof rs);
            ADD("%s  %lu KB\n", rs + 1, (unsigned long)(recBytes() / 1024));
        }
    } else {
        // display calibration data
        const CAMU_StereoCameraCalibrationData *c = layoutCalibration();
        if (!c) ADD("No calibration data on this console\n");
        else {
            ADD("validRotXY  %u\n", c->isValidRotationXY);
            ADD("scale  %.5f\n", c->scale);
            ADD("rotationZ  %.4f\n", c->rotationZ);
            ADD("translationX  %.3f\n", c->translationX);
            ADD("translationY  %.3f\n", c->translationY);
            ADD("rotationX  %.4f\n", c->rotationX);
            ADD("rotationY  %.4f\n", c->rotationY);
            ADD("angleOfViewR  %.3f\n", c->angleOfViewRight);
            ADD("angleOfViewL  %.3f\n", c->angleOfViewLeft);
            ADD("distToChart  %.3f\n", c->distanceToChart);
            ADD("distCameras  %.3f\n", c->distanceCameras);
            ADD("image size  %d x %d\n", c->imageWidth, c->imageHeight);
        }
    }
    #undef ADD
    uiSetInfo(out);
}


//It resonates in your house


//After the song, time for applause
// True if streams need a restart
static bool changeSetting(Settings *s, int item, int dir)
{
    switch (item) {
    case M_MODE:  s->mode = wrap(s->mode + dir, NUM_MODES);
    if (s->mode == MODE_3D && !can3D) s->mode = wrap(s->mode + dir, NUM_MODES);
    renderSetStereo(s->mode == MODE_3D, s->wide);
    computeLayout(s);
    return true;
    case M_CAM:   s->cam  = wrap(s->cam + dir, NUM_CAMS);
    s->mode = MODE_SINGLE;   
    renderSetStereo(false, s->wide);
    computeLayout(s);
    return true;
    case M_SIZE:  s->size = wrap(s->size + dir, NUM_SIZES);
    computeLayout(s);
    return true;
    case M_RATE:  s->rate = wrap(s->rate + dir, NUM_RATES);
    return true;
    case M_WIDE:
        if (!canWide || renderStereoOn()) return false;
        s->wide = !s->wide;
        renderSetStereo(false, s->wide);  // Make sure render targets fit the given mode
        computeLayout(s);
        return false;
    // Do not restart in dual mode

    case M_DIST:  if (layoutAutoOn()) layoutAutoOff();   // Settings a distance disables auto
                  else s->dist = wrap(s->dist + dir, NUM_DISTS);
                  computeLayout(s); return false;
    case M_FINEX: s->fineX = clampi(s->fineX + dir * 2, -100, 100);
                  computeLayout(s); return false;
    case M_CAL: s->calMode = wrap(s->calMode + dir, 3); computeLayout(s); return false;
    case M_SWAP: s->swapLR = !s->swapLR; return false;
    case M_FMT: s->png = !s->png; return false;
    case M_JPGQ: s->jpgQuality = (u8)clampi(s->jpgQuality + dir, JPG_Q_MIN, JPG_Q_MAX); return false;
    case M_SHUTTER: s->shutter = !s->shutter; return false;
    case M_SHOTALIGN: s->alignOnShot = !s->alignOnShot; return false;
    case M_STACK: s->stack = wrap(s->stack + dir, NUM_STACKS); return false;
    case M_LIVEALIGN: if (!liveAlignAvailable()) return false;
                  s->liveAlign = !s->liveAlign;
                  if (!s->liveAlign) liveAlignCancel();
                  return false;
    case M_SAVERAM: s->saveRam = (u8)wrap(s->saveRam + dir, 2); return false;
    case M_CLEARRAM:
        if (recActive()) recStop("cleared");
        // Stop reccording
        gifCancel();
        ramStoreClear();
        recClear();
        snprintf(alignMsg, sizeof alignMsg, " RAM cleared");
        return false;

    case M_PCOLOR: s->post.color = (u8)wrap(s->post.color + dir, NUM_COLORS); return false;
    case M_PDENOISE: s->post.denoise = (u8)wrap(s->post.denoise + dir, 4); return false;
    case M_PSHARP: s->post.sharpen = (u8)wrap(s->post.sharpen + dir, 4); return false;
    case M_PCONTRAST: s->post.contrast = (s8)clampi(s->post.contrast + dir, -3, 3); return false;
    case M_PSAT: s->post.sat = (s8)clampi(s->post.sat + dir, -3, 3); return false;
    case M_PDITHER: s->post.dither = (u8)wrap(s->post.dither + dir, NUM_DITHERS); return false;
    case M_RAW: s->raw = !s->raw; photoPrepareRaw(s->raw); return false;
    case M_FBVIEW : s->fbSide = !s->fbSide; return false;
    case M_GIFSIZE: s->gifHalf = !s->gifHalf; return false;
    case M_GIFCLEAR: s->gifClear = (u8)wrap(s->gifClear + dir, NUM_CLEARS); return false;
    case M_HFRALIGN: s->hfrAlign = !s->hfrAlign; hfrAlignEnable(s->hfrAlign); return false;
    case M_LIVEGIF: s->liveGif = !s->liveGif; return false;
    case M_RECPACK: s->recPack = !s->recPack; return false;
    case M_MONITOR: s->monitor = !s->monitor; return false;
    case M_REMEMBER: s->remember = !s->remember; return false;
    case M_IRLED:
        if (!irledSupported()) return false;
        s->irLed = !s->irLed;
        if (!irledSet(s->irLed)) {
            s->irLed = false;
            snprintf(alignMsg, sizeof alignMsg, " IR LED unavailable");
        }
        return false;


    case M_AE: s->autoExp = !s->autoExp; break;
    case M_EXP: s->exposure = clampi(s->exposure + dir, -5, 5); break;
    case M_WB: s->wb = wrap(s->wb + dir, NUM_WBS); break;
    case M_NOISE: s->noise = !s->noise; break;
    }
    applyImageSettings(s);
    return false;
}

extern u32 __ctru_heap_size, __ctru_linear_heap_size;


//We build you until nothing remains
//The egg cracks and the truth will emerge out of you

// Performance monitor
static void printStats(int fps, double cpuBusy, double cpuMs, double gpuBusy, double gpuMs, float cmdBuf, u64 elapsedTicks)
{
    char cores[40];
    workersStatsText(cores, sizeof cores, elapsedTicks);

    // Linear Heap
    unsigned long linSize = (unsigned long)__ctru_linear_heap_size;
    unsigned long linUsed = linSize - (unsigned long)linearSpaceFree();

    // Vram
    unsigned long vramFree = (unsigned long)vramSpaceFree(); 
    struct mallinfo mi = mallinfo();
 
    // Gif thread on C0, w = time waiting on other cores
    double gifPct = elapsedTicks ? 100.0 * gifTakeBusyTicks() / (double)elapsedTicks : 0.0;
    double waitPct = elapsedTicks ? 100.0 * gifTakeWaitTicks() / (double)elapsedTicks : 0.0;
    if (gifBusy()) snprintf(gifLoadText, sizeof gifLoadText, "GIF thread on c0 %3.0f%%  w %2.0f%%\n",
                            gifPct > 100.0 ? 100.0 : gifPct, waitPct > 99.0 ? 99.0 : waitPct);
    else gifLoadText[0] = '\0';
    snprintf(statsText, sizeof statsText,
             "Display %2d fps   CPU/frame %5.2f ms\n"
             "CPU c0 %3.0f%%%s\n"
             "GPU %5.1f%%  %5.2f ms  cmdbuf %3.0f%%\n"
             "VRAM %4lu / 6144 KB used\n"
             "Heap %5lu / %5lu KB used\n"
             "Linear %5lu / %5lu KB used\n"
             "Overflows %lu (%lu late)  skipped %lu\n",
             fps, cpuMs, cpuBusy < 0 ? 0 : cpuBusy, cores, gpuBusy, gpuMs, cmdBuf * 100.0f,
             (6144UL * 1024 - vramFree) / 1024,
             (unsigned long)mi.uordblks / 1024, (unsigned long)__ctru_heap_size / 1024,
             linUsed / 1024, linSize / 1024, (unsigned long)camOverflows, (unsigned long)pumpLate(), (unsigned long)pumpDrops());

}

// Status mon, 100ms refresh
#define MON_MS 100
static struct {
    u64 start, next;          // ticks, start 0 = not counting yet
    u64 idle, work;
    double gpuMs;
    int frames;
    u32 core[WORKERS_MAX + 1];
} mon;
static int monBattery = -1;   // 1s refresh, MCU is goofy
static bool monNew = false;   // N3DS, 4 cores

// Once per drawn frame
static void monitorFrame(bool on, u64 now, u64 idle, u64 work, double gpuMs)
{
    if (!on) { mon.start = 0; renderSetMonitor(NULL); return; }
    const u64 step = (u64)(MON_MS * CPU_TICKS_PER_MSEC);
    mon.idle += idle; mon.work += work; mon.gpuMs += gpuMs; mon.frames++;
    if (mon.start && now < mon.next) return;

    u64 ticks = now - mon.start;
    u32 core[WORKERS_MAX + 1] = { 0 };
    const int cores = monNew ? 4 : 2;
    for (int c = 1; c < cores; c++) core[c] = workersTicks(c);
    // Skip markers after long stalls
    if (mon.start && ticks < step * 10) {
        char out[320];
        size_t len = 0;
        #define ADD(...) do { if (len < sizeof out) len += snprintf(out + len, sizeof out - len, __VA_ARGS__); } while (0)
        ADD("CPU: (%3d%%", clampi((int)(100.5 - 100.0 * mon.idle / ticks), 0, 100));
        for (int c = 1; c < cores; c++) {
            s32 t = (s32)(core[c] - mon.core[c]);
            if (workersHasCore(c)) ADD(",%3d%%", clampi((int)(100.0 * t / ticks + 0.5), 0, 100));
            else ADD(", --%%");
        }
        ADD("), %5.2fms\n", (double)mon.work / CPU_TICKS_PER_MSEC / mon.frames);
        ADD("GPU: %3d%%, %5.2fms, cmdbuf %3d%%\n", clampi((int)(100.0 * mon.gpuMs * CPU_TICKS_PER_MSEC / ticks + 0.5), 0, 100),
            mon.gpuMs / mon.frames, (int)(C3D_GetCmdBufUsage() * 100.0f + 0.5f));
        struct mallinfo mi = mallinfo();
        ADD("VRAM: %lu/6144KB\n", (6144UL * 1024 - (unsigned long)vramSpaceFree()) / 1024);
        ADD("Heap: %lu/%luKB\n", (unsigned long)mi.uordblks / 1024, (unsigned long)__ctru_heap_size / 1024);
        ADD("Linear: %lu/%luKB\n", ((unsigned long)__ctru_linear_heap_size - (unsigned long)linearSpaceFree()) / 1024, (unsigned long)__ctru_linear_heap_size / 1024);
        if (monBattery >= 0) ADD("Battery: %d%%", monBattery);
        else ADD("Battery: --");
        #undef ADD
        renderSetMonitor(out);
    }
    // Stay on 100ms or start over if > 100ms
    mon.next = mon.start && now - mon.next < step ? mon.next + step : now + step;
    mon.start = now;
    memcpy(mon.core, core, sizeof core);
    mon.idle = mon.work = 0;
    mon.gpuMs = 0.0;
    mon.frames = 0;
}

// Last exits, avoids uncessarry calls
static void exitBase(void)
{
    workersExit();
    uiExit();
    renderExit();
    gfxExit();
}

//You are home
//You remind us of home
// main

int main(void)
{
    // Run with 804+L2 on N3DS
    osSetSpeedupEnable(true);
    gfxInit(GSP_BGR8_OES, GSP_RGB565_OES, false);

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
                .shutter = false, .alignOnShot = true, .stack = 0, .hfrAlign = true, .liveAlign = true,
                .jpgQuality = JPG_Q_DEFAULT };
    // Load configs from a file, took me long enough
    bool remembered = configLoad(&s, canWide);
    if (s.mode == MODE_3D && !can3D) s.mode = MODE_SINGLE;
    hfrAlignEnable(s.hfrAlign);

    renderInit(s.wide, canWide, can3D);
    workersInit();
    camGateInit();
    uiInit(valueText);
    ledInit();
    irledInit(model != CFG_MODEL_N2DSXL);
    photoInit();
    thumbsInit();
    monBattery = ledBattery();
    renderSetBattery(monBattery);
    APT_CheckNew3DS(&monNew);
    if (remembered) {
        // Setup from config
        if (s.mode == MODE_3D) renderSetStereo(true, s.wide);
        if (s.raw) photoPrepareRaw(true);
        if (s.irLed && (!irledSupported() || !irledSet(true))) s.irLed = false;
    }

    if (R_FAILED(camInit())) {
        consoleInit(GFX_BOTTOM, NULL);   // the UI isn't running yet: plain text
        printf("camInit failed. Press START.\n");
        while (aptMainLoop()) {
            hidScanInput();
            if (hidKeysDown() & KEY_START) break;
            gspWaitForVBlank();
        }
        ledExit();
        irledExit();
        thumbsExit();
        exitBase();
        return 0;
    }

    layoutLoadCalibration();
 
    for (int p = 0; p < 2; p++)
        for (int b = 0; b < 2; b++)
            bufs[p][b] = linearAlloc(MAX_CAM_W * MAX_CAM_H * 2);
    CAMU_GetBufferErrorInterruptEvent(&errEvent[0], PORT_CAM1);
    CAMU_GetBufferErrorInterruptEvent(&errEvent[1], PORT_CAM2);

    computeLayout(&s);
    restartStream(&s);
 
    bool alignPending = false;
    bool photoPending = false;
    bool recPending = false;
    bool gallery = false;
    bool stacking = false;
    refreshInfo(&s);

    // What I say
    // Theres such a rift between them
 
    int frames = 0;
    u64 lastFrameMs = osGetTime();
    bool wasSaving = false;
    bool wasGif = false;
    u64 lastFps = osGetTime();
    u64 lastTick = svcGetSystemTick();
    u64 idleTicks = 0, workTicks = 0;
    u64 monIdle = 0;   // idle since the last drawn frame
    u64 battMs = 0;    // last battery read in the gallery
    double gpuMsTotal = 0.0;
    u64 recMsgMs = 0;


    while (aptMainLoop()) {
        // I can't
        // Really seem to read you
        hidScanInput();
        u32 kDown = hidKeysDown();
        if (kDown & KEY_START) break;
        irledUpdate(renderStereoOn() && osGet3DSliderState() > 0.0f);


        UiAction ua = gallery ? uiGalleryInput(kDown) : uiCameraInput(&s, kDown);

        // Notification LED
        // When this world is no more
        // The moon is all we'll see
        {
            bool saving = photoBusy() || recSaveNext >= 0 || gifBusy();
            if (wasSaving && !saving) ledEvent((wasGif ? gifLastFailed() : photoLastFailed()) ? LEDEV_FAILED : LEDEV_SAVED);
            wasSaving = saving;
            wasGif = gifBusy();
            ledSetState(recActive() ? LEDST_RECORDING : stacking ? LEDST_STACKING : saving ? LEDST_SAVING : LEDST_IDLE);
        }
        // Once recording is done, drop and report results
        if (gifLiveFinished()) {
            if (recActive()) recStop(gifLastFailed() ? "GIF failed" : "stopped");
            recClear();
            char g[sizeof alignMsg - 1]; 
            gifStatusText(g, sizeof g);
            snprintf(alignMsg, sizeof alignMsg, " %s", g);
            if (gallery) galleryRescan(gifLastNumber());
            refreshGalleryText();
        }
        if (((kDown & KEY_B) && !uiPromptId() && ua.kind != UI_MENU_BACK) || ua.kind == UI_GALLERY || toggleGallery) {
            toggleGallery = false;
            if (recActive()) {
                recStop("gallery");
                recStatusText(alignMsg, sizeof alignMsg);
                if (recCount() > 0 && !recLive()) recPrompt = true;
            }
            recPending = false;
            if (stacking) {
                stackAbort();
                stacking = false;
                applyImageSettings(&s);
            }
            gallery = !gallery;
            if (gallery) {
                alignPending = false; photoPending = false;
                enterGallery();

            } else {
                if (recSaveNext >= 0) snprintf(recSaveMsg, sizeof recSaveMsg, "Saving stopped at %d / %d", recSaveNext, recCount());
                recSaveNext = -1;
                gifCancel();
                uiPromptClose();
                promptFromRec = false;
                galleryClose();
                // Restart cameras
                galPending = 0;
                renderSetStereo(s.mode == MODE_3D, s.wide);
                computeLayout(&s);
                restartStream(&s);   
            }
            uiInvalidate();
        }
        if (gallery) {
            //  If a prompt is open, give inputs priority
            if (uiPromptId()) {
                if (ua.kind == UI_PROMPT) {
                    int id = uiPromptId(), pick = ua.item;
                    uiPromptClose();
                    if (id == PROMPT_SAVE) {
                        if (pick == 0) startGifSave(&s);
                        else if (pick == 1) startFramesSave();
                        else if (promptFromRec) toggleGallery = true;
                        promptFromRec = false;
                    } else if (id == PROMPT_CLEAR && pick == 0) {
                        clearFrames(clearGifNum);
                    }
                }
            } else {
            {
                int count = galleryCount(), cur = gallerySel();
                int col = cur % THUMB_PAGE, lastFirst = count > 0 ? (count - 1) / THUMB_PAGE * THUMB_PAGE : 0;
                if (kDown & KEY_RIGHT) galleryPick(cur + 1 < count ? cur + 1 : 0);
                if (kDown & KEY_LEFT)  galleryPick(cur > 0 ? cur - 1 : count - 1);
                if (kDown & KEY_DOWN)  galleryPick(cur + THUMB_COLS < count ? cur + THUMB_COLS : count - 1);
                if (kDown & KEY_UP)    galleryPick(cur >= THUMB_COLS ? cur - THUMB_COLS : 0);
                if ((kDown & KEY_R) || ua.kind == UI_GAL_NEXT) {
                    int first = cur - col + THUMB_PAGE;
                    if (first >= count) first = 0;   // wrap to the first page
                    galleryPick(first + col < count ? first + col : count - 1);
                }
                if ((kDown & KEY_L) || ua.kind == UI_GAL_PREV) {
                    int first = cur - col - THUMB_PAGE;
                    if (first < 0) first = lastFirst;
                    galleryPick(first + col < count ? first + col : count - 1);
                }
                if (ua.kind == UI_GAL_PICK) galleryPick(cur - col + ua.item);
                if (ua.kind == UI_GAL_TAB) {
                    uiSetGalleryTab(ua.item);
                    if (ua.item != GTAB_INFO && ua.item != galleryTab() && galPending != GAL_OPEN) {
                        galPending = GAL_TAB;
                        galPendArg = ua.item;
                        uiSetGalleryStatus("Loading...");
                    }
                    uiInvalidate();
                }
            }
            if (ua.kind == UI_GAL_SAVE && recSaveNext < 0 && !gifBusy() && recCount() > 0)
            openSavePrompt(); 
            if (kDown & KEY_X) changeSetting(&s, M_WIDE, +1); 
            if ((kDown & KEY_A) && galleryOnRecording()) startGifSave(&s);
            if ((kDown & KEY_Y) && galleryOnRecording()) startFramesSave();
            }   // no prompt open
            if (gifRunning && !gifBusy()) {
                gifRunning = false;
                if (!gifLastFailed()) afterSave(&s, gifLastNumber(), 0);
            }


            // Update the GIF progress line when it changes
            if (gifProgressKey() != gifKeyShown) { gifKeyShown = gifProgressKey(); refreshGalleryText(); }  
            if (recSaveNext >= 0 && !photoBusy()) {
                if (recSaveNext > 0 && photoLastFailed()) recSaveFailed++;
                if (recSaveNext < recCount()) {
                    const RecSetup *su = recSetup();
                    Settings ss = s;
                    ss.mode = su->mode; ss.saveRam = SAVE_SD; ss.shutter = false;
                    if (su->mode == MODE_HFR) {
                        // Finish GIF frames here, handoff as RGB
                        int pw, ph;
                        u8 *rgb = hfrComposeRec(recSaveNext, &pw, &ph);
                        if (rgb) startPhotoRGB(&ss, rgb, NULL, pw, ph, 1.0f);
                        else recSaveFailed++;
                    } else {
                        // Copied so views end right after
                        RecView v;
                        if (recView(recSaveNext, &v)) {
                            startPhotoFrames(&ss, v.px, su->both ? v.px + (size_t)su->w * su->h : NULL, su->w, su->h, &su->xf, su->outX0, su->outW);
                            recViewEnd(&v);
                        } else recSaveFailed++;
                    }

                    recSaveNext++;
                } else {
                    snprintf(recSaveMsg, sizeof recSaveMsg, "Saved %d frames to SD%s", recCount() - recSaveFailed, recSaveFailed ? " (some failed)" : "");
                    recSaveNext = -1;
                    afterSave(&s, -1, recSaveFailed);
                }
                refreshGalleryText();
            }


            if (galleryTick()) refreshGalleryText();
            renderSetStereo(galleryIsStereo(), s.wide);
            u64 g0 = svcGetSystemTick();
            renderBeginFrame();
            u64 g1 = svcGetSystemTick();
            int gw = 0, gh = 0;
            galleryPictureSize(&gw, &gh);
            renderGallery(gw, gh);
            uiSetGallerySave(galleryTab() == 1 && galPending != GAL_TAB && recCount() > 0 ? (gifBusy() || recSaveNext >= 0 ? 2 : 1) : 0);
            // Thumbnails for the page selected
            {
                const char *keys[THUMB_PAGE];
                int count = galleryCount(), sel = gallerySel(), first = sel - sel % THUMB_PAGE, n = 0;
                if (galPending != GAL_OPEN && galPending != GAL_TAB)
                    for (; n < THUMB_PAGE && first + n < count; n++) keys[n] = galleryKey(first + n);
                if (thumbsPage(keys, n)) uiInvalidate();
                if (uiNeedsDraw()) {
                    renderBeginUi();
                    uiDrawGallery(keys, n, n ? sel - first : -1, first / THUMB_PAGE, (count + THUMB_PAGE - 1) / THUMB_PAGE);
                }
            }
            renderEndFrame();
            if (s.monitor && osGetTime() - battMs >= 1000) { battMs = osGetTime(); monBattery = ledBattery(); renderSetBattery(monBattery); }
            u64 g2 = svcGetSystemTick();
            monitorFrame(s.monitor, g2, monIdle + (g1 - g0), g2 - g1, C3D_GetDrawingTime());
            monIdle = 0;

            // Load after "Loading..." is on screen
            if (galPending) {
                if (galPending == GAL_OPEN) {
                    // Open to RAM tab if frames are saved in it
                    galleryOpen(recPrompt || (s.saveRam == SAVE_RAM && (ramStoreCount() > 0 || recCount() > 0)));
                    if (recPrompt) uiSetGalleryTab(GTAB_RAM);
                    else if (uiGalleryTab() != GTAB_INFO) uiSetGalleryTab(galleryTab());
                    if (recPrompt && recCount() > 0 && ! gifBusy()) { openSavePrompt(); promptFromRec = true; }
                    recPrompt = false;
                }
                else if (galPending == GAL_TAB) gallerySetTab(galPendArg);
                else gallerySelect(galPendArg);
                galPending = GAL_NONE;
                refreshGalleryText();
                uiInvalidate();
            }
            continue;
        }


        bool restart = false;
        if (kDown & KEY_SELECT) uiToggleCalibration();
        // Settings are locked while a low light shot is running
        if (recActive()) {
            // L/R again stops recording
            if ((kDown & (KEY_L | KEY_R)) || ua.kind == UI_PHOTO || ua.kind == UI_GIF) {
                recStop("stopped");
                if (s.shutter) CAMU_PlayShutterSound(SHUTTER_SOUND_TYPE_MOVIE_END);
                recStatusText(alignMsg, sizeof alignMsg);
                afterRecording();
                }
            } else if (!stacking) {
            if (ua.kind == UI_CHANGE) restart |= changeSetting(&s, ua.item, ua.dir);
            if (kDown & KEY_Y) restart |= changeSetting(&s, M_CAM, +1);
            if (kDown & KEY_X) restart |= changeSetting(&s, M_WIDE, +1);
            if ((kDown & KEY_A) || ua.kind == UI_ALIGN) {
                if (isStereo(&s)) { alignPending = true; snprintf(alignMsg, sizeof alignMsg, " Auto align: measuring..."); }
                else snprintf(alignMsg, sizeof alignMsg, " Auto align requires Dual mode");
            }
            if (((kDown & KEY_L) || ua.kind == UI_GIF) && gifBusy()) {
                // If a gif is still saving, prevent a new one
                snprintf(alignMsg, sizeof alignMsg, " GIF still saving, try again after");
            } else if ((kDown & KEY_L) || ua.kind == UI_GIF) {
                recPending = true;
                // HFR: set the cameras up again first, recording starts once exposure is locked
                if (s.mode == MODE_HFR) {
                    applyImageSettings(&s);
                    snprintf(alignMsg, sizeof alignMsg, " HFR: setting up cameras...");
                    claimMsg(MSG_HFR);
                }
            } else if ((kDown & KEY_R) || ua.kind == UI_PHOTO) {
                photoPending = true;
            }
        }

        if (restart) restartStream(&s);
        if (pumpOn() && !recActive() && !recPending) syncCheck(&s);
        if (s.mode == MODE_HFR && !restart && hfrPhaseStep(!recActive() && !recPending) && !recActive()) applyImageSettings(&s);
        hfrAeUpdate(&s);
        uiSetRecording(recActive() || recPending);
        if (kDown) { uiInvalidate(); refreshInfo(&s); }


        // wait for a frame or a buffer error on whichever ports are running
        Handle wait[4];
        int kind[4], port[4], n = 0;   // 0 if error, 1 otherwise
        if (pumpOn()) { wait[n] = pumpEvent(); kind[n] = 1; port[n] = 0; n++; }
        else if (isDual(&s)) {
            for (int p = 0; p < 2; p++) { wait[n] = camRecv[p]; kind[n] = 1; port[n] = p; n++; }
            for (int p = 0; p < 2; p++) { wait[n] = errEvent[p]; kind[n] = 0; port[n] = p; n++; }
        } else {
            int p = singlePort(&s);
            wait[n] = camRecv[p]; kind[n] = 1; port[n] = p; n++;
            wait[n] = errEvent[p]; kind[n] = 0; port[n] = p; n++;
        }
        s32 which = -1;
        int p = -1;
        u64 w0 = svcGetSystemTick();
        STEP("wait for cameras, %d handles", n, 0);
        // While waiting for vblank, poll here to prevent blocking draws to allow the other camera frame to be taken and reconfigured.
        bool hfrHold = s.mode == MODE_HFR && (hfrPend[0] || hfrPend[1]);
        bool vblankDue = false;
        Result r = 0;
        // Oldest frames first
        int early = camEarly[0] && (!camEarly[1] || camEarlyTick[0] <= camEarlyTick[1]) ? 0 : camEarly[1] ? 1 : -1;
        if (early >= 0) {
            for (int k = 0; k < n; k++) if (kind[k] == 1 && port[k] == early) which = k;
        } else for (int polls = 0;; polls++) {
            bool due = hfrHold && C3D_FrameCounter(0) != vbEnd[0] && C3D_FrameCounter(1) != vbEnd[1];
            r = svcWaitSynchronizationN(&which, wait, n, false, due ? 0 : hfrHold ? HFR_POLL_NS : UI_WAIT_NS);
            if (r == 0 && which >= 0 && which < n) break;   // camera events first
            if (due) { vblankDue = true; break; }
            // If no vblanks occur, turn
            if (!hfrHold || polls >= 40) break;
        }
        u64 woke = svcGetSystemTick();
        idleTicks += woke - w0;
        monIdle += woke - w0;
        u64 wake = early >= 0 ? camEarlyTick[early] : woke;
        STEP("wait done, r %d which %d", (int)r, (int)which);
        if (vblankDue) goto hfrShow;



        // If a camera event doesn't appear, keep the UI independent of it.
        // running out again
        // Running out again
        if (r != 0 || which < 0 || which >= n) {
            // Only restart if the cameras are stuck
            if (osGetTime() - lastFrameMs > CAM_STALL_MS) {
                if (stacking) { stackAbort(); stacking = false; applyImageSettings(&s); }
                restartStream(&s);
                lastFrameMs = osGetTime();
            }
            renderSetStatus(alignMsg[0] == ' ' ? alignMsg + 1 : alignMsg, photoStatusText());
            if (uiNeedsDraw()) {
                STEP("no frame: UI only draw", 0, 0);
                renderBeginFrame();
                renderBeginUi();
                uiDrawCamera(&s);
                renderEndFrame();
                STEP("no frame: UI only drawn", 0, 0);
            }
            continue;
        }

 
        // previously handled overflows
        static u32 pumpSeen = 0;
        for (u32 n = pumpOverflows(); pumpSeen != n; pumpSeen++) { gifCamTrouble(); camOverflows++; }
        if (pumpOn() && pumpError() >= 0) { kind[which] = 0; port[which] = pumpError(); }

        // buffer errors force a restart/recalibration
        if (kind[which] == 0) {                
            STEP("buffer error, port %d", port[which], 0);
            svcClearEvent(errEvent[port[which]]);
            gifCamTrouble();
            camOverflows++;
            if (s.mode == MODE_HFR) hfrBufferError();
            // Restart if enough errors are reached.
            if (++camErrors >= CAM_ERRORS_RESTART) {
                liveAlignLog("camera: %d buffer errors in a row, restart %d", camErrors, camRestarts + 1);
                if (camRestarts > 0) svcSleepThread((s64)(camRestarts < 10 ? camRestarts : 10) * 20000000LL);
                camRestarts++;
                camErrors = 0;
                restartStream(&s);
            // Restart only one camera in HFR
            } else if (isDual(&s) && s.mode != MODE_HFR) recoverBoth(&s);
            else recoverPort(&s, port[which]);

            continue;
        }
   
        // Once a frame gets here, load into another buffer
        p = port[which];
        STEP("frame from port %d", p, 0);
        if (pumpOn()) {
            u16 *was[2] = { ready[0], ready[1] };
            if (!pumpTake()) continue;
            for (int k = 0; k < 2; k++) {
                // Left over from recording in another mode
                if (readyRec[k]) { recDiscard(was[k]); readyRec[k] = false; }
                recPin(k, ready[k]);
                fresh[k] = true;
            }
        }
        lastFrameMs = osGetTime();
        if (camRestarts) liveAlignLog("camera: frames back after %d restarts", camRestarts, 0);
        camErrors = camRestarts = 0;
        if (pumpOn()) {
            // Both taken above
        } else if (camEarly[p]) {
            // Already taken by hfrService
            camEarly[p] = false;
        } else if (!frameIn(&s, p)) continue;
        fresh[p] = true;
        // Show frames which were loaded into recording buffers, but weren't written
        if (readyRec[p] && !recDirect()) { recDiscard(ready[p]); readyRec[p] = false; }


        if (s.mode == MODE_HFR) {
            // Show camera frames as close to 60 as possible
            if (hfrPend[p]) hfrDropped();  
            hfrPend[p] = ++hfrSeq;
            fresh[0] = fresh[1] = false;
            // Leave recording messages alone
            bool lineFree = statusFree(recActive() || recPending || (recLive() && gifBusy()));
            if (hfrFrame(p, wake) && lineFree) { hfrStatusText(alignMsg, sizeof alignMsg); claimMsg(MSG_HFR); }

        } else {

        // Wait for another frame in dual mode
            if (isDual(&s) ? !(fresh[0] && fresh[1]) : !fresh[p]) continue;
            fresh[0] = fresh[1] = false;
        }

        // auto align on new frames
        if (alignPending && isStereo(&s)) {
            int l = firstPort(&s);
            doAutoAlign(&s, ready[l], ready[l ^ 1]);
            alignPending = false;
            computeLayout(&s);
            uiInvalidate();
        }

        // Align in real time on a seperate app core
        {
            bool liveOn = s.liveAlign && (s.mode == MODE_DUAL || s.mode == MODE_3D) && !stacking;
            int l = firstPort(&s);
            const u16 *L = liveOn ? ready[l] : NULL;
            const u16 *R = liveOn ? ready[l ^ 1] : NULL;
            char live[sizeof alignMsg] = "";
            if (liveAlignUpdate(&s, L, R, liveOn, live, sizeof live)) computeLayout(&s);
            if (liveOn && statusFree(recActive() || recPending || stacking || (recLive() && gifBusy())) && live[0]) {
                memcpy(alignMsg, live, sizeof alignMsg);
                claimMsg(MSG_LIVE);
            }
            dropStaleMsg(&s, liveOn);
        }
        STEP("live update done", 0, 0);

        // Frame recording test (Video rec/playback later)
        if (recPending && !(s.mode == MODE_HFR && hfrAeLockAt)) {
            recPending = false;
            // HFR keeps one camera per frame
            RecSetup su = { (int)view.camW, (int)view.camH, isDual(&s) && s.mode != MODE_HFR, s.mode, view.rightXf, (int)view.canvasX0, (int)view.canvasX1, s.liveGif, s.recPack };
            recStart(&su);
            // Setup, only one camera as to not wait for no reason
            hfrService(&s, p);   
            // If recording fails, fall back to normal recording
            if (su.live && !gifLiveStart(&s)) recSetLive(false);
            hfrService(&s, p);
            recMsgMs = 0;
            if (s.shutter) CAMU_PlayShutterSound(SHUTTER_SOUND_TYPE_MOVIE);
            hfrService(&s, p);

        }
        if (recActive()) {
            // Leave directly written frames as is
            if (readyRec[p] && (s.mode == MODE_HFR || !isDual(&s))) {
                readyRec[p] = false;
                if (!recAdopt(ready[p], s.mode == MODE_HFR ? (p != firstPort(&s)) : 0, s.mode == MODE_HFR ? wake : 0))
                    recDiscard(ready[p]);
            }
            else if (s.mode == MODE_HFR) {
                recAddCam(ready[p], p != firstPort(&s), wake);
            }
            else if (isDual(&s)) {
                int l = firstPort(&s);
                recAdd(ready[l], ready[l ^ 1]);
            } else {
                recAdd(ready[p], NULL);
            }
            if (!recActive()) {
                // RAM full or frame limit
                if (s.shutter) CAMU_PlayShutterSound(SHUTTER_SOUND_TYPE_MOVIE_END);
                afterRecording();
            }

            // A few times a second
            u64 nowMs = osGetTime();
            if (!recActive() || nowMs - recMsgMs >= REC_MSG_MS) {
                recStatusText(alignMsg, sizeof alignMsg);
                // Live GIF backing off for the cameras
                int duty = gifLiveDuty();
                size_t l = strlen(alignMsg);
                if (duty < 100 && l < sizeof alignMsg) snprintf(alignMsg + l, sizeof alignMsg - l, "  GIF %d%%", duty);
                recMsgMs = nowMs;
            }

        } else if (recLive() && gifBusy()) {
            // Catch up after recording
            u64 nowMs = osGetTime();
            if (nowMs - recMsgMs >= REC_MSG_MS) {
                char g[sizeof alignMsg - 1];
                gifStatusText(g, sizeof g);
                snprintf(alignMsg, sizeof alignMsg, " %s", g);
                recMsgMs = nowMs;
            }
        }

        // Pending photos to save
        // I'll ask you
        // To fly away with me
        // Until the stars all fall down
        // They empty from the sky
        // but i don't mind
        if (photoPending) {
            photoPending = false;
            if (STACKS[s.stack].frames > 0 && (s.mode == MODE_SINGLE || s.mode == MODE_DUAL)) {
                // low light
                if (!stacking && !photoBusy()) {
                    if (stackBegin((int)view.camW, (int)view.camH, STACKS[s.stack].frames)) {
                        stacking = true;
                        // lock exposure and WB 
                        CAMU_SetAutoExposure(activeSelect(&s), false);
                        CAMU_SetAutoWhiteBalance(activeSelect(&s), false);
                        if (s.shutter) CAMU_PlayShutterSound(SHUTTER_SOUND_TYPE_MOVIE);
                    } else {
                        snprintf(alignMsg, sizeof alignMsg, " Low light: out of memory");
                    }
                }
            } else if (s.mode == MODE_HFR) {
                Settings ss = s;
                ss.mode = MODE_SINGLE;
                int l = firstPort(&s);
                startPhoto(&ss, ready[l], NULL, (int)view.camW, (int)view.camH, &view.rightXf, (int)view.canvasX0, (int)view.canvasX1);

            } else if (isDual(&s)) {
                int l = firstPort(&s);
                    if ((s.mode == MODE_DUAL || s.mode == MODE_3D) && s.alignOnShot && !photoBusy()) {
                        doAutoAlign(&s, ready[l], ready[l ^ 1]);
                        computeLayout(&s);
                    uiInvalidate();
                }
                startPhoto(&s, ready[l], ready[l ^ 1], (int)view.camW, (int)view.camH, &view.rightXf,(int)view.canvasX0, (int)view.canvasX1);
            } else {
                startPhoto(&s, ready[p], NULL, (int)view.camW, (int)view.camH, &view.rightXf, (int)view.canvasX0, (int)view.canvasX1);
            }
        }

        if (stacking) {
            bool done;
            if (isDual(&s)) {
                int l = firstPort(&s);
                done = stackAdd(ready[l]);
                if (!done) done = stackAdd(ready[l ^ 1]);
            } else {
                done = stackAdd(ready[p]);
            }
            if (done) {
                int added = stackCount(), skippedN = stackSkipped();
                int w, h;
                float gain = 1.0f;
                u16 *raw12 = NULL;
                bool wantRaw = s.raw && s.saveRam != SAVE_RAM;
                u8 *rgb = stackFinish(&w, &h, STACKS[s.stack].boost, &gain, wantRaw ? &raw12 : NULL);
                stacking = false;
                applyImageSettings(&s);   
                if (s.shutter) CAMU_PlayShutterSound(SHUTTER_SOUND_TYPE_MOVIE_END);
                if (rgb) startPhotoRGB(&s, rgb, raw12, w, h, gain);
                else free(raw12);
                snprintf(alignMsg, sizeof alignMsg, " Low light: %d stacked %d skip x%.1f", added, skippedN, gain);
            } else {
                snprintf(alignMsg, sizeof alignMsg, " Stacking %d/%d (skipped %d)...", stackCount(), STACKS[s.stack].frames, stackSkipped());
            }
        }

        // Status lines on the bottom screen (alignMsg starts with a space from the old text menu)
        hfrShow:
        renderSetStatus(alignMsg[0] == ' ' ? alignMsg + 1 : alignMsg, photoStatusText());

        // HFR: draw the oldest waiting frame, once a vblank has passed since the last one
        int hp = -1;
        if (s.mode == MODE_HFR) {
            if (C3D_FrameCounter(0) == vbEnd[0] || C3D_FrameCounter(1) == vbEnd[1]) continue;
            hp = !hfrPend[1] || (hfrPend[0] && hfrPend[0] < hfrPend[1]) ? 0 : 1;
            if (!hfrPend[hp]) continue;
            hfrPend[hp] = 0;
        }
 
        // If you're with me
        // Then everythings alright
        u64 f0 = svcGetSystemTick();
        STEP("frame begin", 0, 0);
        renderCamTextures(&s);
        if (hp >= 0) renderBeginFrameNow();
        else if (pumpOn()) renderBeginFrameReady();
        else renderBeginFrame();
        pumpRelease();
        recFlushCopies();
        hfrService(&s, hp);
        u64 f1 = svcGetSystemTick();
        STEP("frame begun", 0, 0);
        if (hp >= 0) {
            int warp = hp != firstPort(&s);
            renderSetHfrCam(warp);
            renderUploadFrame(ready[hp], warp);
            liveAlignFrame(0);   // finish what dual left behind
            liveAlignFrame(1);
        } else if (isDual(&s)) {
            int l = firstPort(&s);
            renderUploadFrame(ready[l], 0);
            liveAlignFrame(0);   // while the picture is still in VRAM
            STEP("uploaded left", 0, 0);
            renderUploadFrame(ready[l ^ 1], 1);
            liveAlignFrame(1);
        }   else {
            renderUploadFrame(ready[p], 0);
            liveAlignFrame(0);
            liveAlignFrame(1);
        }
        STEP("uploaded", 0, 0);
        STEP("live frame done", 0, 0);
        renderFrame(&s);
        STEP("drawn", 0, 0);
        hfrService(&s, hp);
        if (uiNeedsDraw()) { renderBeginUi(); uiDrawCamera(&s); hfrService(&s, hp); }
        renderEndFrame();
        vbEnd[0] = C3D_FrameCounter(0);
        vbEnd[1] = C3D_FrameCounter(1);
        hfrService(&s, hp);
        // Buffer for camera writes
        recRefill((u32)SIZES[s.size].w * SIZES[s.size].h * 2);
        if (hp >= 0) hfrShown(svcGetSystemTick());
        STEP("frame end", 0, 0);
        if (liveDbgFrames > 0) liveDbgFrames--;
        u64 t1 = svcGetSystemTick();
 
        idleTicks += f1 - f0;
        workTicks += t1 - f1;
        double gpuMs = C3D_GetDrawingTime();
        gpuMsTotal += gpuMs;
        monitorFrame(s.monitor, t1, monIdle + (f1 - f0), t1 - f1, gpuMs);
        monIdle = 0;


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
                       C3D_GetCmdBufUsage(), tick - lastTick);
            refreshInfo(&s);
            monBattery = ledBattery();
            renderSetBattery(monBattery);
            frames = 0;
            lastFps = now;
            lastTick = tick;
            idleTicks = workTicks = 0;
            gpuMsTotal = 0.0;

        }
    }

    // Save configs, then close everything
    configSave(&s);
    stackAbort();
    waitPhotoThread();
    liveAlignExit();
    gifCancel();
    galleryFree();
    thumbsExit();
    ramStoreClear();
    recClear();
    ledExit();
    irledExit();
    cancelReceive();
    CAMU_StopCapture(PORT_BOTH);
    CAMU_Activate(SELECT_NONE);
    svcCloseHandle(errEvent[0]);
    svcCloseHandle(errEvent[1]);
    camExit();
    for (int p = 0; p < 2; p++)
        for (int b = 0; b < PUMP_BUFS; b++)
            linearFree(bufs[p][b]);
    exitBase();
    return 0;
}


// If you're with me
// Then everythings
// alright

// Special thanks to Ray.
// For always beliving in me.
// - 11/29/26
