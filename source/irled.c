#include <3ds.h>
#include "irled.h"

// So a few things here
// Firstly this is only a thing on N3DS/N3DSXL due to face tracking
// Essentially to compensate for low light coniditions, these models employ a IR LED alongside the camera
// As a consequence, the front camera is extremely sensitive to IR
// My best guess is that it just doesn't have a filter, as it is exclusive to N3DS and N3DSXL along with a wider FOV and bigger lenses for all cameras
// However, QTM handles the LED and normally doesn't let apps use it while the camera is active
// Except, we can get qtm into hardware check to get around that.
// The issue is that QTM stops caring about face tracking in that mode, but it doesn't run whenever a camera is active so this doesn't matter

// Normal for N2DSXL, as its effectively stubbed there
#define QTM_ERR_UNAVAILABLE 0xC8A18009   
// HW check running already
#define QTMC_ERR_STARTED 0xD82183F9 

#define BARRIER_2D 0x000u  
// Barrier at position 0
#define BARRIER_SS3D 0x0FCu
// Fixed barrier   
#define BARRIER_FIXED 0xF07u


static bool supported = false;
// Given setting
static bool wanted = false;    
// HW check active and forced
static bool active = false;    
static bool curStereo = false;
static int  shownStereo = -1;
static int refreshIn = 0;
static u32  pattern3D = BARRIER_FIXED;
static aptHookCookie hook;
static bool hooked = false;

// Barrier positions, 1 = opaque
static u32 ss3dPattern(int pos)
{
    pos %= 12;
    return ((BARRIER_SS3D >> pos) | (BARRIER_SS3D << (12 - pos))) & 0xFFFu;
}


// Get barrier position, and make sure no overrides are left over
static void prepare(void)
{
    pattern3D = BARRIER_FIXED;
    if (R_SUCCEEDED(qtmInit(QTM_SERVICE_SYSTEM))) {
        QtmStatus st = QTM_STATUS_SS3D_DISABLED;
        u8 pos = 13;
        if (R_SUCCEEDED(QTMS_GetQtmStatus(&st)) && st == QTM_STATUS_ENABLED &&
            R_SUCCEEDED(QTMS_GetCurrentBarrierPosition(&pos)) && pos < 12)
            pattern3D = ss3dPattern(pos);
        qtmClearIrLedOverrides();
        qtmExit();
    } else if (R_SUCCEEDED(qtmInit(QTM_SERVICE_USER))) {
        // If access is denied, keep fixed position
        qtmClearIrLedOverrides();
        qtmExit();
    }
}


static void applyBarrier(void)
{
    QTMC_SetBarrierPattern(curStereo ? pattern3D : BARRIER_2D);
    shownStereo = curStereo;
}

static void stop(void)
{
    if (!active) return;
    QTMC_SetIrLedStatusOverride(false);
    // Give QTM barrier + LED control back
    QTMC_StopHardwareCheck();          
    qtmcExit();
    active = false;
    shownStereo = -1;
    if (R_SUCCEEDED(qtmInit(QTM_SERVICE_USER))) {
        qtmClearIrLedOverrides();
        qtmExit();
    }
}

static bool start(void)
{
    if (active) return true;
    // Get only 1 QTM session open
    prepare();   
    if (R_FAILED(qtmcInit())) return false;
    Result r = QTMC_StartHardwareCheck();
    if (R_FAILED(r) && r != (Result)QTMC_ERR_STARTED) { qtmcExit(); return false; }
    active = true;
    applyBarrier();
    r = QTMC_SetIrLedStatusOverride(true);
    if (R_FAILED(r)) {
        stop();
        if (r == (Result)QTM_ERR_UNAVAILABLE) supported = false;
        return false;
    }
    return true;
}

// if home is pressed or sleep, restore QTM control
static void irAptHook(APT_HookType type, void *param)
{
    (void)param;
    if (type == APTHOOK_ONSUSPEND || type == APTHOOK_ONSLEEP) stop();
    else if ((type == APTHOOK_ONRESTORE || type == APTHOOK_ONWAKEUP) && wanted && supported) start();
}

void irledInit(bool allowed)
{
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    supported = allowed && n3ds && qtmCheckServicesRegistered();
    wanted = active = false;
    if (supported && !hooked) { aptHook(&hook, irAptHook, NULL); hooked = true; }
}

void irledExit(void)
{
    wanted = false;
    refreshIn = 0;
    stop();
    if (hooked) { aptUnhook(&hook); hooked = false; }
}

bool irledSupported(void) { return supported; }
bool irledOn(void) { return active; }

bool irledSet(bool on)
{
    wanted = on && supported;
    if (!wanted) { stop(); return !on; }
    if (!start()) wanted = false;
    return wanted;
}

// Reactivate the LED when a camera activates if toggled
// Also restart if HW check is dropped
static bool reassert(void)
{
    if (!active) return start();
    QTMC_SetIrLedStatusOverride(false);
    if (R_SUCCEEDED(QTMC_SetIrLedStatusOverride(true))) return true;
    stop();
    return start();
}

void irledRefresh(void)
{
    if (!wanted || !supported) return;
    reassert();
    refreshIn = 15;
}


void irledUpdate(bool stereo)
{
    curStereo = stereo;
    if (refreshIn > 0 && --refreshIn == 0 && wanted && supported) reassert();
    if (active && (int)stereo != shownStereo) applyBarrier();
}
