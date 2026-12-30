#include <3ds.h>
#include "camgate.h"

volatile bool camGateOn = false;
static bool isNew = false;
static u64 lastTick[2];
static volatile int arming = 0;      // Currently building buffers
static volatile u32 due[2];          // time limit
#define GATE_BEFORE_US 300
#define GATE_AFTER (3 * CPU_TICKS_PER_MSEC)
#define GATE_STEP_NS 50000
#define GATE_STEPS 80

void camGateInit(void) { APT_CheckNew3DS(&isNew); }

void camGateReset(void)
{
    camGateOn = false;
    for (int p = 0; p < 2; p++) { lastTick[p] = 0; due[p] = 0; }
}

void camGateArm(int p, bool start)
{
    if (!start) { __atomic_sub_fetch(&arming, 1, __ATOMIC_ACQ_REL); return; }
    __atomic_add_fetch(&arming, 1, __ATOMIC_ACQ_REL);
    u64 now = svcGetSystemTick(), per = now - lastTick[p];
    // Skip gaps from restarts
    bool good = lastTick[p] && per < (u64)(250 * CPU_TICKS_PER_MSEC);
    lastTick[p] = now;
    due[p] = good ? (u32)(now + per) | 1u : 0;
    if (isNew) camGateOn = true;   // workers only stop on N3DS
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

bool camGateQuiet(u32 us) { return !shut((u32)(us * CPU_TICKS_PER_USEC)); }

void camGateSlow(void)
{
    if (threadGetCurrent()) camGateWait(GATE_BEFORE_US);   // NULL = main
}
