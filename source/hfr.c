// Pure dementia
// So normally, both cameras are synced together, but this time we'll deliberately offset them by half a frame.
// The main goal is trying to get a pseudo 60fps mode, but in theory a faster refresh for low light is possible.
// Left unsynced, cameras get ready around 13.8ms, so while we can't capture faster thats plenty for overhead.

#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "hfr.h"

// One gap reading per window, ~1 s
#define HFR_SAMPLES 8
// Read the vsync record on every 4th camera 2 frame only, it costs 2 IPC calls
#define HFR_VSYNC_EVERY 4
// Ignore frames this long after a restart
#define HFR_SETTLE_MS 400
// Status line only changes when the gap moves by more than this
#define HFR_SHOW_STEP_MS 0.5
#define TICKS_MS ((double)CPU_TICKS_PER_MSEC)
#define NOMINAL_TICKS (TICKS_MS * 1000.0/ 30.0)

// Arrival time of the last camera frame
static u64 lastArr[2];
// Cam1 frame period from arrival
static double perT;
static float samples[HFR_SAMPLES];
static int nSamples, vsCount;
static bool sampleVsync;
static float arrPhase = -1.0f;
static s64 rawP, rawGap;
static u64 settleUntil;

static bool haveMean;
static float meanPhase, spread, shownPhase = -1.0f;
// Show "measuring" once after a restart
static bool announce;

static bool steady;
static u64 steadySince;
static float steadyMin, steadyMax;

// Display counts, per second
static int shownN, droppedN, shownRate = -1, droppedRate;
static u64 rateT0;
// Kept over restarts, a buffer error can cause one
static int bufErrors;

static float wrap01(float v) { v = fmodf(v, 1.0f); return v < 0.0f ? v + 1.0f : v; }
static float wrapHalf(float v) { v = wrap01(v + 0.5f); return v - 0.5f; }
static double periodMs(void) { return perT > 0.0 ? perT / TICKS_MS : 1000.0 / 30.0; }

// 16ms is best however a 25-75% allowance is good enough 
#define PH_OK 0.25f
#define PH_TRIES 6
static enum { PH_WAIT, PH_SLOW, PH_DONE } phState;
static int phTries;
static u64 phUntil;

static void phMeasure(u64 now)
{
    lastArr[0] = lastArr[1] = 0;
    nSamples = vsCount = 0;
    arrPhase = -1.0f;
    haveMean = false;
    settleUntil = now + (u64)(HFR_SETTLE_MS * TICKS_MS);
}

bool hfrPhaseStep(bool idle)
{
    if (phState == PH_DONE) return false;
    if (phState == PH_SLOW) {
        if (osGetTime() < phUntil) return false;
        CAMU_SetFrameRate(SELECT_OUT2, FRAME_RATE_30);
        phMeasure(svcGetSystemTick());
        phState = PH_WAIT;
        return true;
    }
    if (!idle || !haveMean) return false;
    if (fabsf(meanPhase - 0.5f) <= PH_OK || phTries >= PH_TRIES) { phState = PH_DONE; return false; }
    phTries++;
    // handle 20fps
    CAMU_SetFrameRate(SELECT_OUT2, FRAME_RATE_20);
    phUntil = osGetTime() + 50;
    phState = PH_SLOW;
    return false;
}

void hfrReset(u64 now)
{
    phTries = 0;
    phState = PH_WAIT;
    lastArr[0] = lastArr[1] = 0;
    perT = 0.0;
    nSamples = vsCount = 0;
    arrPhase = -1.0f;
    rawP = rawGap = 0;
    settleUntil = now + (u64)(HFR_SETTLE_MS * TICKS_MS);
    haveMean = false;
    shownPhase = -1.0f;
    announce = true;
    steady = false;
    shownN = droppedN = droppedRate = 0;
    shownRate = -1;
    rateT0 = now;
}

// Window mean, 1st sample so 0.98-0.02 avg to 0
// True when the status line should change
static bool finishWindow(u64 tick)
{
    float ref = samples[0], sum = 0.0f, mn = 0.0f, mx = 0.0f;
    for (int i = 0; i < nSamples; i++) {
        float d = wrapHalf(samples[i] - ref);
        sum += d;
        if (d < mn) mn = d;
        if (d > mx) mx = d;
    }
    float prev = meanPhase;
    bool hadMean = haveMean;
    meanPhase = wrap01(ref + sum / nSamples);
    spread = mx - mn;
    haveMean = true;
    nSamples = 0;

    // Steady while windows agree within ~0.7 ms
    if (hadMean && fabsf(wrapHalf(meanPhase - prev)) < 0.02f) {
        if (!steady) { steady = true; steadySince = tick; steadyMin = steadyMax = meanPhase; }
        if (meanPhase < steadyMin) steadyMin = meanPhase;
        if (meanPhase > steadyMax) steadyMax = meanPhase;
    } else {
        steady = false;
    }

    if (shownPhase < 0.0f || fabsf(wrapHalf(meanPhase - shownPhase)) * periodMs() > HFR_SHOW_STEP_MS) {
        shownPhase = meanPhase;
        return true;
    }
    return false;
}

bool hfrFrame(int port, u64 tick)
{
    bool show = announce;
    announce = false;
    if (port == 0) {
        if (lastArr[0]) {
            double d = (double)(tick - lastArr[0]);
            if (d > NOMINAL_TICKS * 0.6 && d < NOMINAL_TICKS * 1.6) perT = perT > 0.0 ? perT * 0.9 + d * 0.1 : d;
        }
        lastArr[0] = tick;
        return show;
    }

    // Camera 2: arrival based phase
    if (lastArr[0] && perT > 0.0) {
        double g = (double)(tick - lastArr[0]);
        arrPhase = g < perT * 1.5 ? wrap01((float)(g / perT)) : -1.0f;
    }
    lastArr[1] = tick;
    if (tick < settleUntil) return show;
    if (++vsCount < HFR_VSYNC_EVERY) return show;
    vsCount = 0;

    // Cam Vsync times
    float phase = -1.0f;
    s64 a[2] = { 0, 0 }, b[2] = { 0, 0 };
    if (R_SUCCEEDED(CAMU_GetLatestVsyncTiming(a, PORT_CAM1, 2)) && R_SUCCEEDED(CAMU_GetLatestVsyncTiming(b, PORT_CAM2, 2))) {
        s64 p = llabs(a[0] - a[1]);
        s64 la = a[0] > a[1] ? a[0] : a[1], lb = b[0] > b[1] ? b[0] : b[1];
        // Only trust it when the period holds still between frames
        bool plausible = p > 0 && la > 0 && lb > 0 && (rawP == 0 || llabs(p - rawP) * 10 < rawP);
        if (p > 0) rawP = p;
        if (plausible) {
            s64 g = (lb - la) % p;
            if (g < 0) g += p;
            rawGap = g;
            phase = (float)((double)g / (double)p);
        }
    }
    if (phase >= 0.0f) sampleVsync = true;
    else if (arrPhase >= 0.0f) { phase = arrPhase; sampleVsync = false; }
    else return show;

    samples[nSamples++] = phase;
    return (nSamples >= HFR_SAMPLES && finishWindow(tick)) || show;
}

static void rateTick(u64 now)
{
    if (now - rateT0 < (u64)(1000.0 * TICKS_MS)) return;
    double secs = (double)(now - rateT0) / (1000.0 * TICKS_MS);
    shownRate = (int)(shownN / secs + 0.5);
    droppedRate = (int)(droppedN / secs + 0.5);
    shownN = droppedN = 0;
    rateT0 = now;
}

void hfrShown(u64 now) { shownN++; rateTick(now); }
void hfrDropped(void) { droppedN++; }
void hfrBufferError(void) { bufErrors++; }

void hfrStatusText(char *out, size_t n)
{
    if (!haveMean) snprintf(out, n, " HFR: measuring camera timing...");
    else snprintf(out, n, " HFR: cameras %.1f ms apart (%d%% of a frame)", meanPhase * periodMs(), (int)(meanPhase * 100.0f + 0.5f));
}

void hfrInfoText(char *out, size_t n)
{
    size_t len = 0;
    double pm = periodMs();
    #define ADD(...) do { if (len < n) len += snprintf(out + len, n - len, __VA_ARGS__); } while (0)
    // One per line
    if (haveMean) {
        ADD("Gap %.1f ms of %.1f ms (%s)\n", meanPhase * pm, pm, sampleVsync ? "vsync" : "arrival");
        ADD("Spread %.1f ms\n", spread * pm);
    } else {
        ADD("Gap: measuring...\n");
    }
    if (arrPhase >= 0.0f) ADD("Arrival gap %.1f ms\n", arrPhase * pm);
    ADD("Vsync raw P %lld, gap %lld\n", (long long)rawP, (long long)rawGap);
    if (steady) ADD("Steady %lu s, %.1f .. %.1f ms\n", (unsigned long)((svcGetSystemTick() - steadySince) / (u64)CPU_TICKS_PER_MSEC / 1000),
                    steadyMin * pm, steadyMax * pm);
    if (shownRate >= 0) ADD("Shown %d/s, skipped %d/s\n", shownRate, droppedRate);
    ADD("Buffer errors in HFR: %d\n", bufErrors);
    #undef ADD
}
