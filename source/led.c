#include <3ds.h>
#include <string.h>
#include "settings.h"
#include "led.h"

static bool ledOk = false;
static int shown = -1; 

// Cannot help you
// not to hurt
// anymore

static aptHookCookie hook;

// Of all things, the LED could stall as we wait for MCU to do anything
static Thread sender;
static LightLock nextLock, mcuLock;
static LightEvent sendWake;
static MCU_InfoLedPattern next;
static bool pending;
static volatile bool senderQuit;

static void senderFn(void *arg)
{
    (void)arg;
    while (!senderQuit) {
        LightEvent_Wait(&sendWake);
        LightLock_Lock(&mcuLock);
        LightLock_Lock(&nextLock);
        bool go = pending;
        MCU_InfoLedPattern p = next;
        pending = false;
        LightLock_Unlock(&nextLock);
        if (go) MCUHWC_SetInfoLedPattern(&p);
        LightLock_Unlock(&mcuLock);
    }
}

static void ledSend(const MCU_InfoLedPattern *p)
{
    if (!ledOk) return;
    if (!sender) { MCUHWC_SetInfoLedPattern(p); return; }
    LightLock_Lock(&nextLock);
    next = *p;
    pending = true;
    LightLock_Unlock(&nextLock);
    LightEvent_Signal(&sendWake);
}

// Pattern sets to ticks per frame, and frame repeats
static void ledBase(MCU_InfoLedPattern *p, u8 ticks, u8 repeats)
{
    memset(p, 0, sizeof *p);
    p->animation.ticksPerFrame = ticks;
    p->animation.numLastFrameRepeats = repeats;
}

static void off(void)
{
    MCU_InfoLedPattern p;
    ledBase(&p, 1, 0xFF);
    ledSend(&p);
}

// Force LED off if we are about to close
static void offNow(void)
{
    if (!ledOk) return;
    MCU_InfoLedPattern p;
    ledBase(&p, 1, 0xFF);
    LightLock_Lock(&nextLock);
    pending = false;
    LightLock_Unlock(&nextLock);
    LightLock_Lock(&mcuLock);
    MCUHWC_SetInfoLedPattern(&p);
    LightLock_Unlock(&mcuLock);
}

// Smoothly fade LED
static void pulse(u8 r, u8 g, u8 b, u32 periodMs)
{
    MCU_InfoLedPattern p;
    ledBase(&p, mcuTicksFromMs(periodMs / 32), 0);
    p.animation.frameTransitionDelay = p.animation.ticksPerFrame;   
    for (int i = 0; i < 32; i++) {
        int t = i < 16 ? i : 31 - i;                
        u32 lvl = 40 + (u32)t * 215 / 15;            
        p.redPattern[i]   = (u8)(r * lvl / 255);
        p.greenPattern[i] = (u8)(g * lvl / 255);
        p.bluePattern[i]  = (u8)(b * lvl / 255);
    }
    ledSend(&p);
}

// In the kitchen 
// One more chair 
// Than you need

// On/Off blink
static void blink(u8 r, u8 g, u8 b, u32 periodMs)
{
    MCU_InfoLedPattern p;
    ledBase(&p, mcuTicksFromMs(periodMs / 32), 0);
    for (int i = 0; i < 16; i++) { p.redPattern[i] = r; p.greenPattern[i] = g; p.bluePattern[i] = b; }
    ledSend(&p);
}

// In the sky of a million stars
// it flickers, flickers

// flash a given amount of times
static void flash(u8 r, u8 g, u8 b, int count, u32 flashMs)
{
    MCU_InfoLedPattern p;
    ledBase(&p, mcuTicksFromMs(flashMs / 2), 0xFF);
    for (int i = 0; i < count && i * 2 < 31; i++) { p.redPattern[i * 2] = r; p.greenPattern[i * 2] = g; p.bluePattern[i * 2] = b; }
    ledSend(&p);
}

// Short steps
// Deep breaths
void ledSetState(LedState st)
{
    if (st == LEDST_IDLE && shown == -2) { shown = LEDST_IDLE; return; }
    if ((int)st == shown) return;
    shown = st;
    switch (st) {
    case LEDST_IDLE:      off(); break;
    case LEDST_RECORDING: pulse(255, 0, 0, 1500); break;
    case LEDST_STACKING:  pulse(255, 110, 0, 1500); break;
    case LEDST_SAVING:    blink(0, 80, 255, 500); break;
    }
}

// Everything is alright
void ledEvent(LedEvent ev)
{
    if (ev == LEDEV_SAVED) flash(0, 255, 0, 1, 400);
    else                   flash(255, 0, 0, 3, 200);
    shown = -2;
}

// if suspends occur, stop LED
static void ledAptHook(APT_HookType type, void *param)
{
    (void)param;
    if (type == APTHOOK_ONSUSPEND || type == APTHOOK_ONSLEEP || type == APTHOOK_ONEXIT) {
        offNow();
        shown = LEDST_IDLE;
    }
}

// Chin up
// I can't
// Step into the spotlight
void ledInit(void)
{
    ledOk = R_SUCCEEDED(mcuHwcInit());
    if (!ledOk) return;
    LightLock_Init(&nextLock);
    LightLock_Init(&mcuLock);
    LightEvent_Init(&sendWake, RESET_ONESHOT);
    senderQuit = false;
    sender = threadCreate(senderFn, NULL, 4 * 1024, prioBelow(1), -2, false);
    aptHook(&hook, ledAptHook, NULL);
    off();
    shown = LEDST_IDLE;
}

// Grab battery data from here since MCU is already open anyway
int ledBattery(void)
{
    static int last = -1;
    u8 level = 0;
    if (!ledOk) return -1;
    // dont wait for LED
    if (LightLock_TryLock(&mcuLock)) return last;
    bool ok = R_SUCCEEDED(MCUHWC_GetBatteryLevel(&level));
    LightLock_Unlock(&mcuLock);
    last = !ok ? -1 : level > 100 ? 100 : level;
    return last;
}


// Here I am
// Staring at my own palms
void ledExit(void)
{
    if (!ledOk) return;
    if (sender) {
        senderQuit = true;
        LightEvent_Signal(&sendWake);
        threadEnd(&sender);
    }
    offNow();
    aptUnhook(&hook);
    mcuHwcExit();
    ledOk = false;
}

