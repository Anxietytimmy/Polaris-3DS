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
#include "camregs.h"
#include "video.h"

#define UI_WAIT_NS 16666667ULL
#define CAM_STALL_MS 1500
#define MAN_STALL_MS 4500   // frames take up to 1s with a manual shutter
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

// 800px, N3DS Config, and 3D capability
static bool canWide = true;
static bool monNew = false;   // N3DS, 4 cores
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
static u16 *bufs[2][PUMP_BUFS_FAST];  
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
// Toggoles for manual shutter/ISO. If enabled the camera will meter for a second before locking
#define MAN_METER_MS 1000
#define MAN_CHECK_MS 1000
#define MAN_SOON_MS 300     // first check after a change
#define LIGHT_MS 100        // look at the brightness in fast modes
#define LIGHT_UP 1.25f      // most to change at once
#define LIGHT_DOWN 0.6f
#define LIGHT_LOOKS 5       // Handle random sharp changes in brightness
static bool manLocked;
static u64 manAt;    
static int manWb;
static bool manNoise;
// Fast modes meter at 30, then lock to higher rates
static const FastOpt *fast;   
static bool fastOn;         
static int fastTries;
#define FAST_TRIES 3
#define FAST_LIGHT_MIN 7.5f
#define FAST_LIGHT_MAX 15.0f   // Default auto exposure bias
static u32 fastLines(const Settings *s) { return fastOn ? fast->frame[isDual(s)] - 14 : 0; }

static bool canFast(const Settings *s) { return (s->mode == MODE_SINGLE || s->mode == MODE_DUAL || s->mode == MODE_3D) && camRegsReady(); }
static const FastOpt *fastPick(const Settings *s) { return s->rate >= RATE_FAST && canFast(s) ? &FASTS[s->rate - RATE_FAST] : NULL; }
// Disable auto brightness if 58fps is used
static bool handSet(const Settings *s) { return !s->autoExp || (fastPick(s) && !s->fastLight); }
static bool manualOn(const Settings *s) { return handSet(s) && canFast(s) && (s->speed || s->iso); }
static void manualSet(const Settings *s)
{
    bool man = manualOn(s);
    camRegsSet(man ? SPEEDS[s->speed].us : 0, man ? ISOS[s->iso] : 0, SLOW_CLOCK(s->rate), fastLines(s));
}

// Average colour where both cameras see the same, or of the only one. 0 to 31
static bool frameColour(const Settings *s, float m[2][3])
{
    const int l = isDual(s) ? firstPort(s) : singlePort(s), w = (int)view.camW, h = (int)view.camH;
    const u16 *L = ready[l], *R = isDual(s) ? ready[l ^ 1] : NULL;
    if (!L || (isDual(s) && !R)) return false;
    camInvalidate(L, (u32)w * h * 2);
    if (R) camInvalidate(R, (u32)w * h * 2);
    u32 sum[2][3] = { { 0 } }, n = 0;
    // Handle 640x240, because we only meter half
    const int cut = fast && !fastOn && fast->top ? h / 4 : 0;
    for (int y = cut + h / 64; y < h - cut; y += h / 32)
        for (int x = w / 96; x < w; x += w / 48) {
            float fx = x, fy = y;
            if (R) applyXf(&view.rightXf, x, y, &fx, &fy);
            if (fx < 0 || fy < 0 || fx >= w || fy >= h) continue;
            const u16 px[2] = { L[(int)fy * w + (int)fx], R ? R[y * w + x] : 0 };
            for (int k = 0; k < 2; k++) { sum[k][0] += px[k] >> 11; sum[k][1] += px[k] >> 5 & 63; sum[k][2] += px[k] & 31; }
            n++;
        }
    for (int k = 0; k < 2; k++) for (int c = 0; c < 3; c++) m[k][c] = n ? (float)sum[k][c] / n / (c == 1 ? 2 : 1) : 0.0f;
    return n > 0;
}

// Left and right don't come out the same with the same settings, go by the picture
// If L/R don't angree with the same settings, go by image data and retry up to 6 times
#define MATCH_TRIES 6
static int matchLeft;
static float lightGoal;   
static float lightSum;
static int lightLooks;
static u64 manCheckAt;
static void matchCameras(const Settings *s, float m[2][3])
{
    float mul[3];
    bool done = true;
    for (int c = 0; c < 3; c++) {
        float r = m[0][c] < 1.5f || m[1][c] < 1.5f ? 1.0f : m[0][c] / m[1][c];
        if (r > 1.03f || r < 0.97f) done = false;
        mul[c] = fminf(fmaxf(powf(r, 1.6f), 0.8f), 1.25f);
    }
    matchLeft = done ? 0 : matchLeft - 1;
    if (!done) camRegsTrim(firstPort(s) ? SELECT_OUT1 : SELECT_OUT2, mul);
}

static void applyImageSettings(const Settings *s)
{
    u32 sel = activeSelect(s);
    // Goes first, it moves the exposure target too. Only sent when needed so nothing changes with it off
    // Only set whenever its acually needed, first to move exposure targets manually.
    static u32 nightCams = 0;
    bool man = manualOn(s);
    const bool lock = man || fast;
    if (lock && manAt && manWb == s->wb) {
        if (manNoise != s->noise) CAMU_SetNoiseFilter(sel, s->noise);
        manNoise = s->noise;
        if (manLocked) { manualSet(s); manAt = osGetTime() + MAN_SOON_MS; }
        return;
    }
    if (manLocked) camRegsRelease();
    manLocked = false;
    manAt = lock ? osGetTime() + MAN_METER_MS : 0;
    manWb = s->wb;
    manNoise = s->noise;
    if (s->night && !man) { CAMU_SetPhotoMode(sel, PHOTO_MODE_NIGHTVIEW); nightCams |= sel; }
    else if (nightCams & sel) { CAMU_SetPhotoMode(nightCams & sel, PHOTO_MODE_NORMAL); nightCams &= ~sel; }
    CAMU_SetAutoExposure(sel, s->autoExp || lock);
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
    const SizeOpt *z = streamSize(s);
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
    if (!t) t = recTarget((u32)streamSize(s)->w * streamSize(s)->h * 2);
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
static bool vidPump;   // Single at 30fps only needs the camera thread for videos
static bool pumpMode(const Settings *s) { return (isDual(s) && s->mode != MODE_HFR) || fastOn || (vidPump && s->mode == MODE_SINGLE); }
static u32 pumpPorts(const Settings *s) { return isDual(s) ? 3 : 1u << singlePort(s); }

// Third buffer, given back in the other modes. Cameras have to be off
#define HALF_BUF (MAX_CAM_W * MAX_CAM_H)   // bytes
static void pumpBuffers(u32 ports)
{
    // Return to the start, to prevent overflow on the next size.
    for (int p = 0; p < 2; p++) for (int b = 0; b < PUMP_BUFS_FAST; b++)
        if (bufs[p][b] && ready[p] == bufs[p][b] + HALF_BUF / 2) ready[p] = bufs[p][b];
    for (int p = 0; p < 2; p++) for (int i = PUMP_BUFS - 1; i < PUMP_BUFS_FAST; i++) {
        u16 **b = &bufs[p][i];
        const bool want = ports & 1u << p && (i < PUMP_BUFS || fastOn);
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
    const u32 bytes = (u32)streamSize(s)->w * streamSize(s)->h * 2;
    PumpSetup su = { bufs, armed, ready, camRecv, errEvent, skipFrames, pumpPorts(s), bytes, (s16)unitBytes, fastOn && bytes <= HALF_BUF ? HALF_BUF : 0 };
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

// To avoid even more overflows, stagger Outer2 recieves since we have to wait for the first buffer
#define STAGGER_LINES 8
#define STAGGER_STEPS 6
#define STAGGER_CROWD 1     // of 16
#define STAGGER_FAR_US 3000
#define STAGGER_AGAIN_MS 2000   // settings and auto exposure can move them together again
static int staggerTries;
static void staggerCheck(const Settings *s)
{
    static u64 last;
    u64 now = osGetTime();
    if (now - last > STAGGER_AGAIN_MS) staggerTries = 0;
    if (!isDual(s) || SLOW_CLOCK(s->rate) || (fast ? !fastOn : monNew) || staggerTries >= STAGGER_STEPS || now - last < 200 || camRegsBusy() || camRegsNudging()) return;
    if (pumpCrowded() <= STAGGER_CROWD || pumpApart() >= STAGGER_FAR_US || !camRegsNudge(STAGGER_LINES)) return;
    last = now;
    staggerTries++;
    pumpApartReset();
}

static void computeLayout(const Settings *s);
static void startStream(const Settings *s);

// smaller size for video recording
static const SizeOpt *vidSize;  
static u64 vidReadyAt;
// Setup cameras before recording video
static bool vidSettled(const Settings *s)
{
    u64 now = osGetTime();
    if (!vidSize || now > vidReadyAt + 1500) return true;
    if (now < vidReadyAt || (manualOn(s) && !manLocked)) return false;
    return !camRegsReady() || (pumpCrowded() >= 0 && pumpCrowded() <= STAGGER_CROWD) || pumpApart() >= STAGGER_FAR_US;
}

static void restartStream(const Settings *s)
{
    fast = fastPick(s);
    fastOn = false;
    fastSize = fast ? &SIZES[0] : vidSize;
    computeLayout(s);
    const SizeOpt *z = streamSize(s);
    u32 sel = activeSelect(s), ports = activePorts(s);

    STEP("restart stream", 0, 0);
    liveAlignCancel();
    STEP("restart: live align cancelled", 0, 0);
    finishReceives();
    STEP("restart: receives finished", 0, 0);
    CAMU_StopCapture(PORT_BOTH);
    waitCaptureIdle();
    camRegsModeBack();
    CAMU_Activate(SELECT_NONE);
    STEP("restart: cameras stopped", 0, 0);
    workersForCams(true);
    camGatePause(isDual(s) && s->mode != MODE_HFR);

    CAMU_SetSize(sel, z->size, CONTEXT_A);
    CAMU_SetOutputFormat(sel, OUTPUT_RGB_565, CONTEXT_A);
    // Force 30fps in HFR
    CAMU_SetFrameRate(sel, s->mode == MODE_HFR ? FRAME_RATE_30 : RATES[s->rate].fr);
    CAMU_SetTrimming(ports, false);
 
    CAMU_Activate(sel);
    camRegsModeBack();
    manLocked = false;   // starting clears the registers
    manAt = 0;
    applyImageSettings(s);
    startStream(s);
}

// From stopped capture, for the size and mode the cameras are in now
// Handles fast modes depending on the current mode
static void startStream(const Settings *s)
{
    const SizeOpt *z = streamSize(s);
    u32 ports = activePorts(s);
    pumpBuffers(pumpMode(s) ? pumpPorts(s) : 0);
    camGateReset();
    CAMU_GetMaxBytes(&unitBytes, z->w, z->h);
    CAMU_SetTransferBytes(ports, unitBytes, z->w, z->h);
    // Last, in case the settings above move the timing again
    syncCams(s);
    syncTries = 0;
    staggerTries = 0;
    pumpApartReset();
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
        if (ports & portMask(p)) armNext(s, p);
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
enum { MSG_OTHER, MSG_HFR, MSG_LIVE, MSG_TEST };
static int msgOwner = MSG_OTHER;
static char msgOwned[sizeof alignMsg];
// Hold messages above live align and HFR lines
#define MSG_HOLD_MS 5000
#define MSG_HOLD_FAIL_MS 10000
static char msgHeld[sizeof alignMsg];
static u64 msgHeldAt;
// Stagger live align status updates to only 4 times a second
#define LIVE_MSG_MS 250
static u64 liveMsgMs = 0;
static void claimMsg(int owner) { msgOwner = owner; memcpy(msgOwned, alignMsg, sizeof alignMsg); msgHeld[0] = '\0'; }
// get time since last msg
static bool statusFree(bool busy)
{
    if (busy) { msgHeld[0] = '\0'; return false; }
    if (!alignMsg[0] || (msgOwner != MSG_OTHER && msgOwner != MSG_TEST && !strcmp(alignMsg, msgOwned))) return true;
    u64 now = osGetTime();
    if (strcmp(alignMsg, msgHeld)) { memcpy(msgHeld, alignMsg, sizeof alignMsg); msgHeldAt = now; }
    return now - msgHeldAt >= (strstr(alignMsg, "failed") ? MSG_HOLD_FAIL_MS : MSG_HOLD_MS);
}
static void dropStaleMsg(const Settings *s, bool liveOn)
{
    if (msgOwner != MSG_OTHER && strcmp(alignMsg, msgOwned)) msgOwner = MSG_OTHER;
    if ((msgOwner == MSG_HFR && s->mode != MODE_HFR) || (msgOwner == MSG_LIVE && !liveOn) || (msgOwner == MSG_TEST && s->mode != MODE_ALIGN)) {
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

// Reseting can loose camera settings, but we have to wait as doing it right away stalls frames
static void checkSoon(void)
{
    u64 t = osGetTime() + 100;
    if (manCheckAt > t) manCheckAt = t;
    if (manAt > t) manAt = t;
}

// Once exposure is locked, take over.
static bool manualTick(Settings *s)
{
    if (!manAt || osGetTime() < manAt) return false;
    u32 sel = activeSelect(s);
    const bool two = isDual(s);
    float m[2][3];
    const bool light = manLocked && fastOn && !handSet(s);
    manAt = osGetTime() + (light ? LIGHT_MS : pumpOn() ? MAN_CHECK_MS / 4 : MAN_CHECK_MS);
    if (manLocked) {
        if (camRegsBusy()) return false;
        if (osGetTime() >= manCheckAt || camRegsWrong()) {
            manCheckAt = osGetTime() + (two && fastOn ? MAN_CHECK_MS : MAN_CHECK_MS / 4);
            int found = camRegsCheck();
            if (found == CAM_LOST && fastOn) {
                // Camera resets also loose fast modes, lovely.
                if (++fastTries >= FAST_TRIES) goto noFast;
                restartStream(s);
                return true;
            }
            if (found != CAM_FINE) { lightSum = lightLooks = 0; return false; }
            if (fastOn) fastTries = 0;
        }
        // When recording video, lock brightness
        if (recActive() || videoOn()) { lightSum = lightLooks = 0; return false; }
        if ((!matchLeft && !light) || !frameColour(s, m)) return false;
        if (matchLeft > 0) {
            matchCameras(s, m);
            lightSum = lightLooks = 0;
            manAt = osGetTime() + MAN_SOON_MS;
            return false;
        }
        // Disable auto exposure in fast modes
        lightSum += m[0][1];
        lightLooks++;
        float off = lightGoal / fmaxf(lightSum / lightLooks, 0.5f);
        // Don't wait for all of them if it's far off
        if (lightLooks < (off > 1.6f || off < 0.6f ? 2 : LIGHT_LOOKS)) return false;
        lightSum = lightLooks = 0;
        // Small steps to reduce jitter
        if ((off > 1.15f || off < 0.87f) && camRegsLight(fminf(fmaxf(powf(off, 1.5f), LIGHT_DOWN), LIGHT_UP), fastLines(s))) manAt += LIGHT_MS;
        return false;
    }
    if (!camRegsMeter(sel, two ? (firstPort(s) ? SELECT_OUT2 : SELECT_OUT1) : sel)) return false;
    // Light goals, bright lamps or pure dark can cause issues, so jump in steps
    lightGoal = fminf(fmaxf(frameColour(s, m) ? m[0][1] : 0.0f, FAST_LIGHT_MIN), FAST_LIGHT_MAX * exp2f(s->exposure / 8.0f));
    CAMU_SetAutoExposure(sel, false);
    CAMU_SetAutoWhiteBalance(sel, false);
    manLocked = true;
    lightSum = lightLooks = 0;
    manCheckAt = osGetTime() + MAN_SOON_MS;
    matchLeft = two ? MATCH_TRIES : 0;
    // Use what the cameras picked for adjustments
    if (two && fast && handSet(s)) { matchLeft = 0; camRegsTrimMetered(); }
    if (fast) {
        liveAlignCancel();
        finishReceives();
        CAMU_StopCapture(PORT_BOTH);
        waitCaptureIdle();
        if (!camRegsMode(sel, fast, fast->frame[two])) {
            if (++fastTries >= FAST_TRIES) goto noFast;
            restartStream(s);
            return true;
        }
        fastOn = true;
        fastSize = &fast->size;
        computeLayout(s);
        manualSet(s);
        startStream(s);
    } else manualSet(s);
    manAt = osGetTime() + MAN_SOON_MS;
    return fast != NULL;
noFast:
    s->rate = 0;
    fastTries = 0;
    snprintf(alignMsg, sizeof alignMsg, " 58FPS failed to start, back to 30");
    restartStream(s);
    uiInvalidate();
    return true;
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
    if (gifMsg[0]  && len < sizeof info) len += snprintf(info + len, sizeof info - len, "%s\n", gifMsg);
    char vidMsg[64] = "";
    if (videoBusy()) videoStatusText(vidMsg, sizeof vidMsg);
    if (vidMsg[0] && len < sizeof info) snprintf(info + len, sizeof info - len, "%s\n", vidMsg + 1);
    uiSetGallery(info);
    // Saving progress
    char st[64];
    if (recSaveNext >= 0) snprintf(st, sizeof st, "Saving to SD %d / %d...", recSaveNext, recCount());
    else if (gifBusy()) snprintf(st, sizeof st, "%s", gifMsg);
    else if (vidMsg[0]) snprintf(st, sizeof st, "%s", vidMsg + 1);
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
    camRegsModeBack();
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
    case M_SIZE: snprintf(out, n, "%s", fastPick(s) ? fastPick(s)->size.name : SIZES[s->size].name); break;
    case M_WIDE: snprintf(out, n, "%s", s->mode == MODE_3D ? "400px (3D)" : s->wide ? "800px (wide)" : "400px");

    if (!canWide) snprintf(out, n, "400px (Unavailable on 2DS)");
    break;

    case M_FASTLIGHT: snprintf(out, n, "%s", s->fastLight ? "On" : "Off (manual)"); break;
    case M_AE: snprintf(out, n, "%s", s->mode == MODE_HFR ? (s->autoExp ? "Lock after 1s" : "Off (manual)") : ON_OFF(s->autoExp)); break;
    case M_EXP:
    if (s->mode == MODE_HFR && s->autoExp) snprintf(out, n, "%+d (HFR)", HFR_EXPOSURE); else snprintf(out, n, "%+d", s->exposure);  break;
    case M_WB: snprintf(out, n, "%s", WBS[s->wb].name); break;
    case M_RATE: snprintf(out, n, "%s", s->mode == MODE_HFR ? "30FPS (HFR)" : RATES[s->rate >= RATE_FAST && !fastPick(s) ? 0 : s->rate].name);
    if (fastPick(s) && isDual(s)) out[1] = '5';   // 55FPS with two cameras
    break;
    case M_NOISE: snprintf(out, n, "%s", s->mode == MODE_HFR ? "Off (HFR)" : ON_OFF(s->noise)); break;
    case M_DIST: snprintf(out, n, "%s", layoutAutoOn() ? "Auto (A)" : DISTS[s->dist].name); break;
    case M_FINEX: snprintf(out, n, "%+d px", s->fineX); break;
    case M_ALIGNTEST: snprintf(out, n, "%s", ON_OFF(s->mode == MODE_ALIGN)); break;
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
    case M_GIF60: snprintf(out, n, "%s", GIF60_NAMES[s->gif60 < NUM_GIF60 ? s->gif60 : 0]); break;
    case M_HFRALIGN: snprintf(out, n, "%s", ON_OFF(s->hfrAlign)); break;
    case M_LIVEGIF: snprintf(out, n, "%s", s->liveGif ? "On (to SD)" : "Off"); break;
    case M_RECPACK: snprintf(out, n, "%s", ON_OFF(s->recPack)); break;
    case M_MONITOR: snprintf(out, n, "%s", ON_OFF(s->monitor)); break;
    case M_RECORD:
        if (videoMode(s)) { snprintf(out, n, "AVI "); videoSizeText(s, out + 4, n - 4); }
        else snprintf(out, n, "%s", s->video ? "GIF (this mode)" : "GIF");
        break;
    case M_NIGHT: snprintf(out, n, "%s", ON_OFF(s->night)); break;
    case M_SPEED: snprintf(out, n, "%s", SPEEDS[s->speed].name); break;
    case M_ISO: if (s->iso) snprintf(out, n, "%d", ISOS[s->iso]); else snprintf(out, n, "Hold"); break;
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
    uiSetInfo(out);
}


//It resonates in your house


//After the song, time for applause
static void fitSpeed(Settings *s)
{
    // 58Fps doesn't have the same budgets as 30
    if (fastPick(s) && handSet(s) && s->speed > SPEED_FAST) s->speed = SPEED_FAST;
    if (fastPick(s) && handSet(s)) matchLeft = 0;
}

// Mode to go back to after the alignment test
static int testFrom = MODE_DUAL;
static bool testOver = false;   // waits for a recording to end

// True if streams need a restart
static bool changeSetting(Settings *s, int item, int dir)
{
    switch (item) {
    case M_MODE:  s->mode = wrap(s->mode + dir, NUM_MODES);
    if (s->mode == MODE_ALIGN) s->mode = wrap(s->mode + dir, NUM_MODES);   // in the Dual/3D settings
    if (s->mode == MODE_3D && !can3D) s->mode = wrap(s->mode + dir, NUM_MODES);
    renderSetStereo(s->mode == MODE_3D, s->wide);
    computeLayout(s);
    return true;
    case M_ALIGNTEST:
    if (s->mode == MODE_ALIGN) s->mode = testFrom;
    else {
        testFrom = s->mode;
        s->mode = MODE_ALIGN;
        snprintf(alignMsg, sizeof alignMsg, " Alignment test, B to leave");
        claimMsg(MSG_TEST);
    }
    renderSetStereo(s->mode == MODE_3D, s->wide);
    computeLayout(s);
    return true;
    case M_CAM:   s->cam  = wrap(s->cam + dir, NUM_CAMS);
    s->mode = MODE_SINGLE;   
    renderSetStereo(false, s->wide);
    computeLayout(s);
    return true;
    case M_SIZE:
    // 58FPS modes get different settings
    if (fastPick(s)) {
        s->rate = RATE_FAST + wrap(s->rate - RATE_FAST + dir, NUM_RATES - RATE_FAST);
        fastTries = 0;
        return true;
    }
    s->size = wrap(s->size + dir, NUM_SIZES);
    computeLayout(s);
    return true;
    case M_RATE:
    // Resolution toggle only shows the two avalible ones in 58fps
    s->rate = wrap((s->rate < RATE_FAST ? s->rate : canFast(s) ? RATE_FAST : 0) + dir, canFast(s) ? RATE_FAST + 1 : RATE_FAST);
    if (s->rate == RATE_FAST) s->rate = fastRateFor(s->size);
    fastTries = 0;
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
    case M_GIF60: s->gif60 = (u8)wrap(s->gif60 + dir, NUM_GIF60); return false;
    case M_HFRALIGN: s->hfrAlign = !s->hfrAlign; hfrAlignEnable(s->hfrAlign); return false;
    case M_LIVEGIF: s->liveGif = !s->liveGif; return false;
    case M_RECPACK: s->recPack = !s->recPack; return false;
    case M_MONITOR: s->monitor = !s->monitor; return false;
    case M_RECORD: s->video = !s->video; return false;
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
    case M_FASTLIGHT: s->fastLight = !s->fastLight; break;
    case M_EXP: s->exposure = clampi(s->exposure + dir, -5, 5); break;
    case M_WB: s->wb = wrap(s->wb + dir, NUM_WBS); break;
    case M_NOISE: s->noise = !s->noise; break;
    case M_NIGHT: s->night = !s->night; break;
    case M_SPEED: s->speed = (u8)wrap(s->speed + dir, fastPick(s) ? SPEED_FAST + 1 : NUM_SPEEDS); break;
    case M_ISO: s->iso = (u8)wrap(s->iso + dir, NUM_ISOS); break;
    }
    // These need the camera to meter again, which it can only do at 30fps
    if (fastPick(s) && (item == M_EXP || item == M_WB || item == M_NIGHT)) return true;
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
             "Overflows %lu (%lu late)  skipped %lu  reset %lu\n",
             fps, cpuMs, cpuBusy < 0 ? 0 : cpuBusy, cores, gpuBusy, gpuMs, cmdBuf * 100.0f,
             (6144UL * 1024 - vramFree) / 1024,
             (unsigned long)mi.uordblks / 1024, (unsigned long)__ctru_heap_size / 1024,
             linUsed / 1024, linSize / 1024, (unsigned long)camOverflows, (unsigned long)pumpLate(), (unsigned long)pumpDrops(), (unsigned long)camRegsResets());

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

// Once per drawn frame, status monitor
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

// If HOME or Sleep are used, finish recording
static void videoHook(APT_HookType type, void *arg)
{
    if (type == APTHOOK_ONSUSPEND || type == APTHOOK_ONSLEEP || type == APTHOOK_ONEXIT) videoFinish();
}

// Sync registers, then lock
static void videoPump(const Settings *s, bool on)
{
    if (vidPump == on) return;
    vidPump = on;
    if (s->mode != MODE_SINGLE || fastOn) return;  
    finishReceives();
    CAMU_StopCapture(PORT_BOTH);
    waitCaptureIdle();
    startStream(s);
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
                .jpgQuality = JPG_Q_DEFAULT, .fastLight = true };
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

    camRegsInit();
    computeLayout(&s);
    fitSpeed(&s);
    restartStream(&s);
 
    bool alignPending = false;
    bool photoPending = false;
    bool recPending = false;
    bool gallery = false;
    bool stacking = false;
    static aptHookCookie vidCookie;
    aptHook(&vidCookie, videoHook, NULL);
    refreshInfo(&s);

    // What I say
    // Theres such a rift between them
 
    int frames = 0;
    u64 lastFrameMs = osGetTime();
    bool wasSaving = false;
    bool wasGif = false, wasVid = false;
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
        // The alignment test ends with B or once its settings are closed
        if (s.mode == MODE_ALIGN && (ua.kind == UI_TEST_END || !uiInSettings())) testOver = true;

        // Notification LED
        // When this world is no more
        // The moon is all we'll see
        {
            bool saving = photoBusy() || recSaveNext >= 0 || gifBusy() || videoBusy();
            if (wasSaving && !saving) ledEvent((wasVid ? videoLastFailed() : wasGif ? gifLastFailed() : photoLastFailed()) ? LEDEV_FAILED : LEDEV_SAVED);
            wasSaving = saving;
            wasGif = gifBusy();
            wasVid = videoBusy();
            ledSetState(recActive() || videoOn() ? LEDST_RECORDING : stacking ? LEDST_STACKING : saving ? LEDST_SAVING : LEDST_IDLE);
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
        // Really only happens if we run out of storage or the file became too long
        const char *vidWhy = videoStopReason();
        if (vidWhy) {
            videoStop(vidWhy);
            if (s.shutter) CAMU_PlayShutterSound(SHUTTER_SOUND_TYPE_MOVIE_END);
        }
        if (videoDone()) {
            videoStatusText(alignMsg, sizeof alignMsg);
            if (gallery) vidPump = false;   // cameras are off
            else videoPump(&s, false);
            lastFrameMs = osGetTime();
            refreshGalleryText();
        }
        if (((kDown & KEY_B) && !uiPromptId() && ua.kind != UI_MENU_BACK && ua.kind != UI_TEST_END) || ua.kind == UI_GALLERY || toggleGallery) {
            toggleGallery = false;
            if (recActive()) {
                recStop("gallery");
                recStatusText(alignMsg, sizeof alignMsg);
                if (recCount() > 0 && !recLive()) recPrompt = true;
            }
            videoStop(NULL);
            vidSize = NULL;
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
                if (testOver) { testOver = false; if (s.mode == MODE_ALIGN) changeSetting(&s, M_ALIGNTEST, +1); }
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
            if (videoBusy() && osGetTime() - recMsgMs >= REC_MSG_MS) { recMsgMs = osGetTime(); refreshGalleryText(); }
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
        if (videoOn()) {
            if ((kDown & (KEY_L | KEY_R)) || ua.kind == UI_PHOTO || ua.kind == UI_GIF) {
                videoStop(NULL);
                if (s.shutter) CAMU_PlayShutterSound(SHUTTER_SOUND_TYPE_MOVIE_END);
                recMsgMs = 0;
            }
        } else if (recActive()) {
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
            if (testOver) { testOver = false; if (s.mode == MODE_ALIGN) restart |= changeSetting(&s, M_ALIGNTEST, +1); }
            fitSpeed(&s);
            if ((kDown & KEY_A) || ua.kind == UI_ALIGN) {
                if (isStereo(&s)) { alignPending = true; snprintf(alignMsg, sizeof alignMsg, " Auto align: measuring..."); }
                else snprintf(alignMsg, sizeof alignMsg, " Auto align requires Dual mode");
            }
            if (((kDown & KEY_L) || ua.kind == UI_GIF) && gifBusy()) {
                // If a gif is still saving, prevent a new one
                snprintf(alignMsg, sizeof alignMsg, " GIF still saving, try again after");
            } else if (((kDown & KEY_L) || ua.kind == UI_GIF) && videoBusy()) {
            } else if ((kDown & KEY_L) || ua.kind == UI_GIF) {
                recPending = true;
                // HFR: set the cameras up again first, recording starts once exposure is locked
                if (s.mode == MODE_HFR) {
                    applyImageSettings(&s);
                    snprintf(alignMsg, sizeof alignMsg, " HFR: setting up cameras...");
                    claimMsg(MSG_HFR);
                } else if (fast && !fastOn) snprintf(alignMsg, sizeof alignMsg, " 58FPS: setting up cameras...");
            } else if ((kDown & KEY_R) || ua.kind == UI_PHOTO) {
                if (!vidSize) photoPending = true;   // would come out small
            }
        }

        const SizeOpt *source = videoMode(&s) && (videoOn() || (recPending && !photoPending)) ? videoSource(&s) : NULL;
        if (source != vidSize) {
            vidSize = source;
            restart = true;
            if (source) snprintf(alignMsg, sizeof alignMsg, " Video: setting up cameras...");
        }
        if (restart) { restartStream(&s); vidReadyAt = osGetTime() + 1000; }
        if (pumpOn() && !recActive() && (!recPending || vidSize) && !videoOn()) { syncCheck(&s); staggerCheck(&s); }
        if (s.mode == MODE_HFR && !restart && hfrPhaseStep(!recActive() && !recPending) && !recActive()) applyImageSettings(&s);
        hfrAeUpdate(&s);
        uiSetRecording(recActive() || recPending || videoOn());
        if (kDown) { uiInvalidate(); refreshInfo(&s); }


        // wait for a frame or a buffer error on whichever ports are running
        Handle wait[4];
        int kind[4], port[4], n = 0;   // 0 if error, 1 otherwise
        if (pumpOn()) { wait[n] = pumpEvent(); kind[n] = 1; port[n] = isDual(&s) ? 0 : singlePort(&s); n++; }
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
            if (osGetTime() - lastFrameMs > (manLocked ? MAN_STALL_MS : CAM_STALL_MS)) {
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
        for (u32 n = pumpOverflows(); pumpSeen != n; pumpSeen++) { gifCamTrouble(); camOverflows++; if (manLocked) checkSoon(); }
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
            } else if (pumpMode(&s)) recoverBoth(&s);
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
                if (!isDual(&s) && k != p) continue;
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
        // Set after a frame when the cameras don't need anything
        if (manualTick(&s)) {
            lastFrameMs = osGetTime();
            // Back at 30fps, the rest wouldn't fit the recording
            // If recording wont fit, go back to 30.
            if (recActive() && !fast) { recStop("camera reset"); afterRecording(); }
            if (!fast) videoStop("camera reset");
            continue;
        }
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

        // BY the time this is shown the next frame is waiting, so to handle that this frame gets only recorded instead
        // on O3DS, skip frames on previews if we need to
        static bool skip = false;
        skip = !monNew && !skip && videoBehind();
        const bool behind = !stacking && !photoPending && (skip || pumpMore());

        // Align in real time on a seperate app core
        if (!behind) {
            bool liveOn = s.liveAlign && (s.mode == MODE_DUAL || s.mode == MODE_3D) && !stacking;
            int l = firstPort(&s);
            const u16 *L = liveOn ? ready[l] : NULL;
            const u16 *R = liveOn ? ready[l ^ 1] : NULL;
            char live[sizeof alignMsg] = "";
            if (liveAlignUpdate(&s, L, R, liveOn, live, sizeof live)) computeLayout(&s);
            if (liveOn && statusFree(recActive() || recPending || videoBusy() || stacking || (recLive() && gifBusy())) && live[0] && osGetTime() - liveMsgMs >= LIVE_MSG_MS) {
                liveMsgMs = osGetTime();
                memcpy(alignMsg, live, sizeof alignMsg);
                claimMsg(MSG_LIVE);
            }
            dropStaleMsg(&s, liveOn);
        }
        STEP("live update done", 0, 0);

        // Frame recording test (Video rec/playback later)
        if (recPending && videoMode(&s) && !(fast && !fastOn) && vidSize == videoSource(&s) && vidSettled(&s)) {
            // Frames go through the camera thread, get it going first
            static int settle = 0;
            if (!pumpOn()) {
                videoPump(&s, true);
                settle = 3;   // to know how far apart frames are
                if (!pumpOn()) {
                    videoPump(&s, false);
                    recPending = false;
                    snprintf(alignMsg, sizeof alignMsg, " Video: not enough memory, clear RAM");
                }
                lastFrameMs = osGetTime();
                continue;
            }
            if (settle > 0) { settle--; continue; }
            recPending = false;
            if (videoStart(&s, alignMsg, sizeof alignMsg)) { if (s.shutter) CAMU_PlayShutterSound(SHUTTER_SOUND_TYPE_MOVIE); }
            else if (!videoBusy()) videoPump(&s, false);
            lastFrameMs = osGetTime();
            recMsgMs = 0;
            continue;
        }
        if (recPending && !videoMode(&s) && !(s.mode == MODE_HFR && hfrAeLockAt) && !(fast && !fastOn)) {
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
        if (videoOn()) videoAdd(ready[isDual(&s) ? firstPort(&s) : p], isDual(&s) ? ready[firstPort(&s) ^ 1] : NULL, pumpTick());
        if (videoBusy() && osGetTime() - recMsgMs >= REC_MSG_MS) {
            recMsgMs = osGetTime();
            videoStatusText(alignMsg, sizeof alignMsg);
        }
        // Not while a fast mode is starting over, its frames have another size until then
        if (recActive() && !(fast && !fastOn)) {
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
                recAdd(ready[l], ready[l ^ 1], pumpOn() ? pumpTick() : 0);
            } else {
                recAdd(ready[p], NULL, pumpOn() ? pumpTick() : 0);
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
            if (STACKS[s.stack].frames > 0 && !fast && (s.mode == MODE_SINGLE || s.mode == MODE_DUAL)) {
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

        if (behind) continue;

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
        // Videos don't get the post settings, so don't show them either
        static Settings plain;
        const Settings *shown = &s;
        if (videoOn()) { plain = s; memset(&plain.post, 0, sizeof plain.post); shown = &plain; }
        renderCamTextures(shown);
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
        renderFrame(shown);
        STEP("drawn", 0, 0);
        hfrService(&s, hp);
        if (uiNeedsDraw()) { renderBeginUi(); uiDrawCamera(&s); hfrService(&s, hp); }
        renderEndFrame();
        vbEnd[0] = C3D_FrameCounter(0);
        vbEnd[1] = C3D_FrameCounter(1);
        hfrService(&s, hp);
        // Buffer for camera writes
        if (!pumpOn()) recRefill((u32)streamSize(&s)->w * streamSize(&s)->h * 2);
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

    videoFinish();
    // Save configs, then close everything
    if (s.mode == MODE_ALIGN) s.mode = testFrom;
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
    waitCaptureIdle();
    for (int k = 0; k < 8 && videoBusy(); k++) videoDone();
    camRegsModeBack();
    CAMU_Activate(SELECT_NONE);
    camRegsExit();
    svcCloseHandle(errEvent[0]);
    svcCloseHandle(errEvent[1]);
    camExit();
    for (int p = 0; p < 2; p++)
        for (int b = 0; b < PUMP_BUFS_FAST; b++)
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
