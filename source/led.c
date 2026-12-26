#include <3ds.h>
#include <string.h>
#include "led.h"

static bool ledOk = false;
static int shown = -1; 

// Cannot help you
// not to hurt
// anymore

static aptHookCookie hook;

static void ledSend(const MCU_InfoLedPattern *p)
{
    if (ledOk) MCUHWC_SetInfoLedPattern(p);
}

static void off(void)
{
    MCU_InfoLedPattern p;
    memset(&p, 0, sizeof p);
    p.animation.ticksPerFrame = 1;
    p.animation.numLastFrameRepeats = 0xFF;
    ledSend(&p);
}

// Smoothly fade LED
static void pulse(u8 r, u8 g, u8 b, u32 periodMs)
{
    MCU_InfoLedPattern p;
    memset(&p, 0, sizeof p);
    p.animation.ticksPerFrame = mcuTicksFromMs(periodMs / 32);
    p.animation.frameTransitionDelay = p.animation.ticksPerFrame;   
    p.animation.numLastFrameRepeats = 0;                           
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
    memset(&p, 0, sizeof p);
    p.animation.ticksPerFrame = mcuTicksFromMs(periodMs / 32);
    p.animation.numLastFrameRepeats = 0;
    for (int i = 0; i < 16; i++) { p.redPattern[i] = r; p.greenPattern[i] = g; p.bluePattern[i] = b; }
    ledSend(&p);
}

// In the sky of a million stars
// it flickers, flickers

// flash a given amount of times
static void flash(u8 r, u8 g, u8 b, int count, u32 flashMs)
{
    MCU_InfoLedPattern p;
    memset(&p, 0, sizeof p);
    p.animation.ticksPerFrame = mcuTicksFromMs(flashMs / 2);
    p.animation.numLastFrameRepeats = 0xFF;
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
        off();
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
    aptHook(&hook, ledAptHook, NULL);
    off();
    shown = LEDST_IDLE;
}

// Grab battery data from here since MCU is already open anyway
int ledBattery(void)
{
    u8 level = 0;
    if (!ledOk || R_FAILED(MCUHWC_GetBatteryLevel(&level))) return -1;
    return level > 100 ? 100 : level;
}


// Here I am
// Staring at my own palms
void ledExit(void)
{
    if (!ledOk) return;
    off();
    aptUnhook(&hook);
    mcuHwcExit();
    ledOk = false;
}

