#include <3ds.h>
#include "camgate.h"

volatile bool camGateOn = false;
static bool isNew = false, pausing = false;
static u64 lastTick[2];
static volatile int arming = 0;      // Currently building buffers
static volatile u32 due[2];          // time limit
static u32 usual[2];                 // time between frames. Resets don't count
static int odd[2];
#define GATE_BEFORE_US 300
#define GATE_AFTER (3 * CPU_TICKS_PER_MSEC)
#define GATE_STEP_NS 50000
#define GATE_STEPS 80

void camGateInit(void) { APT_CheckNew3DS(&isNew); }

void camGatePause(bool on) { pausing = on; }

void camGateReset(void)
{
    camGateOn = false;
    for (int p = 0; p < 2; p++) { lastTick[p] = 0; due[p] = 0; usual[p] = 0; odd[p] = 0; }
}

void camGateHold(bool on) { __atomic_add_fetch(&arming, on ? 1 : -1, __ATOMIC_ACQ_REL); }
u32 camGatePeriod(int p) { return usual[p]; }

void camGateArm(int p, bool start)
{
    if (!start) { __atomic_sub_fetch(&arming, 1, __ATOMIC_ACQ_REL); return; }
    __atomic_add_fetch(&arming, 1, __ATOMIC_ACQ_REL);
    u64 now = svcGetSystemTick(), per = now - lastTick[p];
    // Skip gaps from restarts
    bool good = lastTick[p] && per < (u64)(250 * CPU_TICKS_PER_MSEC);
    lastTick[p] = now;
    if (!good) usual[p] = 0;
    else if (!usual[p] || (per * 4 < (u64)usual[p] * 5 && per * 4 > (u64)usual[p] * 3) || ++odd[p] > 3) { usual[p] = (u32)per; odd[p] = 0; }
    due[p] = usual[p] ? (u32)(now + usual[p]) | 1u : 0;
    if (isNew || pausing) camGateOn = true;
}

static bool shut(u32 before)
{
    if (__atomic_load_n(&arming, __ATOMIC_ACQUIRE) > 0) return true;
    u32 now = (u32)svcGetSystemTick();
    for (int p = 0; p < 2; p++) {
        u32 d = due[p];
        if (d && (s32)(now - d) > -(s32)before && (s32)(now - d) < (s32)GATE_AFTER) return true;
    }
    return false;
}

void camGateWait(u32 beforeUs)
{
    u32 before = (u32)(beforeUs * CPU_TICKS_PER_USEC);
    for (int k = 0; k < GATE_STEPS && shut(before); k++) svcSleepThread(GATE_STEP_NS);
}

bool camGateQuiet(u32 us)
{
    // Frames that should have been here are kinda unpredictable 
    u64 now = svcGetSystemTick();
    for (int p = 0; p < 2; p++)
        if (due[p] && (s32)((u32)now - due[p]) > 0 && now - lastTick[p] < (u64)(250 * CPU_TICKS_PER_MSEC)) return false;
    return !shut((u32)(us * CPU_TICKS_PER_USEC));
}

void camGateSlow(void)
{
    // If we are running slow, continue on C0
    if (threadGetCurrent() && (isNew || svcGetProcessorID() == 1)) camGateWait(GATE_BEFORE_US);
}
